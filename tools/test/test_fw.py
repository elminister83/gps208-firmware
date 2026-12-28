"""Runs the built firmware in the interpreter against a simulated network,
PoE controller and UniFi controller. Nothing here touches the hardware.

    python tools/test/test_fw.py
"""
import base64
import functools
import gzip
import hashlib
import hmac
import json
import os
import pathlib
import sys
import urllib.parse
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

from fakeswitch import CPU, LINK, Switch
from m0 import RETURN, Fault, Machine, u16, u32, u64

ELF = pathlib.Path(__file__).resolve().parents[2] / "firmware" / "build" / "gps208.elf"
DEFAULT_KEY = bytes.fromhex("ba86f2bbe107c7c57eb5f2690775c712")
MAC = bytes.fromhex("5414a7000001")
failures = []


def check(name, ok, detail=""):
    print(("  ok    " if ok else "  FAIL  ") + name + ("" if ok else f"  {detail}"))
    if not ok:
        failures.append(name)


class Sim:
    def __init__(self):
        self.m = m = Machine(ELF)
        self.log = ""
        self.sent = {}
        self.closed = []
        self.connects = []
        self.poe_tx = ""
        self.port_writes = []
        self.rx_fifo = []
        m.io_read[self.uart3_reg("RFC")] = lambda: len(self.rx_fifo)
        m.io_read[self.uart3_reg("RBR")] = lambda: self.rx_fifo.pop(0)
        m.stub("UART1_SendString", self._log)
        m.stub("UART3_SendString", self._poe)
        m.stub("WCHNET_SocketSend", self._send)
        m.stub("WCHNET_SocketClose", lambda m, s, *a: self.closed.append(s) or 0)
        m.stub("WCHNET_SocketCreat", self._creat)
        m.stub("WCHNET_SocketConnect", lambda m, *a: 0)
        m.stub("cf_erase", self._erase)
        m.stub("cf_write", self._write)
        m.stub("sw_port_enable", lambda m, p, on, *a: self.port_writes.append((p, on)) or 0)
        m.stub("mDelaymS", lambda m, *a: None)
        m.stub("mDelayuS", lambda m, *a: None)
        m.stub("sys_reboot", self.reboot)
        m.call("config_load")
        # the factory layout follows the GPS208 case; the checks below were written
        # on a simpler one (ports 5..8 and uplink 2 on chip 1, uplink 1 on chip 0)
        cfg = m.addr("cfg")
        self.factory = (m.read(cfg + 32, 1)[0], m.read(cfg + 36, 10))
        m.write(cfg + 32, bytes([9]))
        m.write(cfg + 36, bytes.fromhex("00010203101112130414"))
        m.call("config_save")     # so that reloading the settings keeps it
        net = m.addr("net")
        m.write(net, MAC + bytes([192, 168, 1, 50, 255, 255, 255, 0, 192, 168, 1, 1, 1, 1, 1]))

    def uart3_reg(self, which):
        return {"RBR": 0x40003C08, "RFC": 0x40003C0A}[which]

    def log_add(self, s):
        self.log += s

    def _log(self, m, p, n, *a):
        self.log += m.read(p, n).decode("latin1")

    def _poe(self, m, p, n, *a):
        self.poe_tx += m.read(p, n).decode("latin1")

    def _send(self, m, sock, buf, plen, *a):
        n = m.load(plen, 4)
        take = min(n, 536)          # as little as one segment at a time
        self.sent.setdefault(sock, bytearray()).extend(m.read(buf, take))
        m.store(plen, 4, take)
        return 0

    def _creat(self, m, pid, info, *a):
        m.store(pid, 1, 3)
        self.sent[3] = bytearray()
        self.connects.append(3)
        return 0

    def _erase(self, m, addr, *a):
        m.flash[addr:addr + 512] = b"\xff" * 512
        return 0

    def _write(self, m, addr, p, n, *a):
        m.flash[addr:addr + n] = m.read(p, n)
        return 0

    def at(self, ms):
        self.m.write(self.m.addr("ms_now"), u32(ms))

    def poe_reply(self, text, ms):
        self.rx_fifo.extend(text.encode())
        self.m.call("UART3_IRQHandler")
        self.at(ms)
        self.m.call("poe_poll")
        self.at(ms + 40)
        self.m.call("poe_poll")

    def set_ports(self):
        base = self.m.addr("ports")
        for i in range(10):
            up = i in (0, 2, 8)
            rec = bytes([up, up, 1, 0]) + u16(1000 if up else 0) + b"\0\0"
            big = 98765432109876 + i
            rec += u64(big) + u64(big) + u64(4000000000 + i) + u64(4000000000 + i) + u32(123456) + u32(654321)
            self.m.write(base + 48 * i, rec)

    def reboot(self, m, *a):
        """a restart never comes back, and the compiler knows it: the call under test ends here"""
        self.log_add("<reboot>")
        m.r[14] = RETURN | 1

    def peer(self, ip, sock=1):
        """the address the next requests come from"""
        self.m.write(self.m.addr("SocketInf") + 60 * sock + 44, bytes(ip))

    def hello(self, sock=1):
        return json.loads(self.http(raw_request("GET", "/api/hello"), sock)[1])

    def owner(self):
        """first access done: a password is chosen"""
        self.http(request("/api/password", post=True, body="pass=" + PASS, auth="admin:admin"))

    # ---- web ----
    def http(self, request, sock=1):
        if isinstance(request, Req):
            request = request.build(self, sock)
        self.sent[sock] = bytearray()
        self.m.call("web_open", sock)
        p = 0x20008000          # scratch memory
        for k in range(0, len(request), 100):
            part = request[k:k + 100]
            self.m.write(p, part)
            self.m.call("web_input", sock, p, len(part))
        for _ in range(200):
            self.m.call("web_poll")
            if sock in self.closed:
                break
        self.closed.clear()
        head, _, body = bytes(self.sent[sock]).partition(b"\r\n\r\n")
        return head.decode("latin1"), body


PASS = "segreta1"               # what the owner chooses at the first access


# ---- what the page does, so that the password stays on this side ----
@functools.lru_cache(maxsize=None)
def derive(salt, user, password):
    key = hashlib.sha256(salt + f"{user}:{password}".encode()).digest()
    for _ in range(999):
        key = hashlib.sha256(key).digest()
    return key


def sign(key, nonce, count, method, path, body):
    mac = hmac.new(key, f"{nonce}\n{count}\n{method} {path}\n".encode() + body, "sha256").hexdigest()[:32]
    return f"GPS {nonce}.{count}.{mac}"


def raw_request(method, path, body=b"", header=None):
    lines = [f"{method} {path} HTTP/1.1", "Host: 192.168.1.50", "User-Agent: " + "x" * 300]
    if header:
        lines.append("Authorization: " + header)
    if method == "POST":
        lines.append(f"Content-Length: {len(body)}")
    return ("\r\n".join(lines) + "\r\n\r\n").encode() + body


class Req:
    def __init__(self, path, post, body, auth):
        self.path, self.auth = path, auth
        self.method = "POST" if post else "GET"
        self.body = body if isinstance(body, bytes) else body.encode()

    def build(self, s, sock=1):
        """signed as of now; the bytes, to be sent (or sent again)"""
        if not self.auth:
            return raw_request(self.method, self.path, self.body)
        user, password = self.auth.split(":", 1)
        g = s.hello(sock)
        key, count, body = derive(bytes.fromhex(g["s"]), user, password), g["c"] + 1, self.body
        if self.path == "/api/password" and body.startswith(b"pass="):
            salt = os.urandom(8)
            new = derive(salt, "admin", urllib.parse.unquote_plus(body[5:].decode()))
            pad = hmac.new(key, f"pw\n{g['n']}\n{count}\n".encode(), "sha256").digest()
            body = f"s={salt.hex()}&k={bytes(a ^ b for a, b in zip(new, pad)).hex()}".encode()
        if self.path.startswith("/api/fw?"):        # first the request that opens the door
            s.http(raw_request("POST", "/api/fwstart", header=sign(key, g["n"], count, "POST", "/api/fwstart", b"")), sock)
        return raw_request(self.method, self.path, body, sign(key, g["n"], count, self.method, self.path, body))


def request(path, post=False, body="", auth="admin:" + PASS):
    return Req(path, post, body, auth)


def test_poe(s):
    print("PoE")
    s.at(1000)
    s.poe_reply("0.0,0.0,0.0,0.0,3.2,0.0,15.4,0.0,53.7,ff", 4000)
    p = s.m.addr("poe")
    raw = s.m.read(p, 24)
    watts = [int.from_bytes(raw[i:i + 2], "little") for i in range(0, 16, 2)]
    check("reply parsed", watts == [0, 154, 0, 32, 0, 0, 0, 0] and raw[16] + raw[17] * 256 == 537 and raw[18] == 0xFF, raw.hex())
    check("asks with read", "read\r\n" in s.poe_tx, repr(s.poe_tx))
    # seen on the switch: a device in socket 3 is the sixth value of the reply
    s.poe_reply("0.0,0.0,0.0,0.0,0.0,1.7,0.0,0.0,53.7,ff", 4100)
    raw = s.m.read(p, 24)
    watts = [int.from_bytes(raw[i:i + 2], "little") for i in range(0, 16, 2)]
    check("sixth value is port 3", watts == [0, 0, 17, 0, 0, 0, 0, 0], raw.hex())
    s.poe_reply("0.0,0.0,0.0,0.0,3.2,0.0,15.4,0.0,53.7,ff", 4200)
    s.poe_tx = ""
    s.m.call("poe_set", 1, 0)
    check("port 1 off sends write:7f", s.poe_tx == "write:7f\r\n", repr(s.poe_tx))
    s.poe_tx = ""
    s.m.call("poe_set", 1, 1)
    check("port 1 on sends write:ff", s.poe_tx == "write:ff\r\n", repr(s.poe_tx))


def test_web(s):
    print("web")
    s.owner()
    head, _ = s.http(request("/api/status", auth=None))
    check("no password: 401", "401" in head and "WWW-Authenticate" not in head, head)
    head, _ = s.http(request("/api/status", auth="admin:wrong"))
    check("wrong password: 401", "401" in head, head)
    head, body = s.http(request("/", auth=None))
    sys.path.insert(0, str(ELF.parents[1]))
    import build                                            # packs the page the same way
    page = build.compact((ELF.parents[1] / "web" / "index.html").read_bytes().replace(b"\r\n", b"\n"))
    ok = "200" in head and "Content-Encoding: gzip" in head and gzip.decompress(body) == page
    check("page served whole, compressed", ok, f"{head!r} {len(body)}")
    s.set_ports()
    head, body = s.http(request("/api/status"))
    try:
        j = json.loads(body)
    except ValueError as e:
        check("status is JSON", False, f"{e}: {body[:200]!r} ... {body[-200:]!r}")
        return
    check("status is JSON with 10 ports", len(j["ports"]) == 10, body[:200])
    check("64 bit counters", j["ports"][0]["rx"] == 98765432109876, j["ports"][0])
    check("watts per port", j["ports"][1]["dw"] == 154 and j["dv"] == 537, j["ports"][1])
    s.poe_tx = ""
    head, body = s.http(request("/api/poe?p=2&a=off", post=True, auth=None))
    check("unsigned action: 401", "401" in head and not s.poe_tx, head)
    head, body = s.http(request("/api/poe?p=2&a=off", post=True))
    check("PoE off from web", body == b"ok" and s.poe_tx == "write:bf\r\n", f"{body} {s.poe_tx!r}")
    s.m.call("poe_set", 2, 1)
    head, body = s.http(request("/api/port?p=3&a=off", post=True))
    check("port off from web", body == b"ok" and s.port_writes[-1] == (3, 0), f"{body} {s.port_writes}")
    form = "dhcp=0&ip=10.1.2.3&mask=255.255.255.0&gw=10.1.2.1&unifi=1&ctrl=192.168.1.9&cport=8080&limit=120&uplink=9&keep=1&pass="
    head, body = s.http(request("/api/settings", post=True, body=form))
    check("settings saved", body.startswith(b"saved"), body)
    s.m.call("config_load")
    head, body = s.http(request("/api/status"))
    c = json.loads(body)["c"]
    check("settings read back from flash", c["ip"] == "10.1.2.3" and c["limit"] == 120 and c["ctrl"] == "192.168.1.9", c)
    def now():
        return json.loads(s.http(request("/api/status"))[1])

    check("status gives netmask and gateway in use", now()["mask"] == "255.255.255.0" and now()["gw"] == "192.168.1.1", now())
    s.http(request("/api/settings", post=True, body="host=Sala+rack%21"))
    check("switch name from the web, made a host name", now()["host"] == "Sala-rack-", now()["host"])
    s.http(request("/api/settings", post=True, body="limit=120"))
    s.m.call("config_load")
    check("the name is kept", now()["host"] == "Sala-rack-", now()["host"])
    s.http(request("/api/settings", post=True, body="host="))
    check("an empty name is the default", now()["host"] == "GPS208", now()["host"])
    head, body = s.http(request("/api/settings", post=True, body="ip=10.1.999.3"))
    check("bad address refused", b"invalid" in body, body)
    head, body = s.http(request("/api/name?p=1", post=True, body="name=Cam%22%3C+ingresso"))
    head, body = s.http(request("/api/status"))
    check("name stays valid JSON", json.loads(body)["ports"][0]["name"] == "Cam_< ingresso", body[:600])


def test_password(s):
    print("password")
    factory = "admin:admin"
    web = lambda path, **kw: s.http(request(path, **kw))
    head, body = web("/api/status", auth=factory)
    check("factory password: status says so", "200" in head and json.loads(body)["defpass"] == 1, head)
    check("factory password: nothing else to read", "403" in web("/api/cfg", auth=factory)[0])
    body = web("/api/poe?p=2&a=off", post=True, auth=factory)[1]
    check("factory password: no actions", b"change the password first" in body and not s.poe_tx, body)
    body = web("/api/fw?crc=0", post=True, body=b"x" * 300, auth=factory)[1]
    check("factory password: no firmware upload", body == b"login required", body)
    body = web("/api/password", post=True, body="s=00&k=12", auth=factory)[1]
    check("web refuses a mangled change", b"invalid" in body, body)

    out = console(s, "status")
    check("serial: nothing without the password", "port 10" not in out and "wrong password" in out, out)
    out = console(s, "admin")
    check("serial: factory password must be changed", "new password: " in out and "*****" in out, repr(out))
    out = console(s, "status")
    check("serial: no commands before choosing", "port 10" not in out, out)
    out = console(s, "diversa1")
    check("serial: the two must match", "do not match" in out and out.endswith("new password: "), repr(out))
    console(s, "abc")
    check("serial: short one refused", "error:" in console(s, "abc"), s.log)
    console(s, "Dalla&Seriale%1")
    out = console(s, "Dalla&Seriale%1")
    check("serial: chosen", "password changed" in out and out.endswith("> ") and "Seriale" not in out, repr(out))
    check("chosen on serial, old refused on web", "401" in web("/api/status", auth=factory)[0])
    head, body = web("/api/status", auth="admin:Dalla&Seriale%1")
    check("chosen on serial, good on web", "200" in head and json.loads(body)["defpass"] == 0, head)

    body = web("/api/password", post=True, body="pass=Dal%26web%251", auth="admin:Dalla&Seriale%1")[1]
    check("changed from web", body == b"password changed", body)
    console(s, "logout")
    check("web password: old one refused on serial", "wrong password" in console(s, "Dalla&Seriale%1"), s.log)
    check("web password: good on serial", console(s, "Dal&web%1").endswith("> "), repr(s.log))

    # changing it must not save what is only being tried
    console(s, "host Prova")
    console(s, "password unaltra1")
    s.m.call("config_load")
    head, body = web("/api/status", auth="admin:unaltra1")
    check("unsaved settings stay unsaved", json.loads(body)["host"] == "GPS208", body[:200])
    check("password survives a reload", "200" in head)

    s.at(700_000)
    out = console(s, "status")
    check("serial: logged out after 10 idle minutes", "logged out" in out and "port 10" not in out, out)
    check("recover refused after the first minute", "first minute" in console(s, "recover"), s.log)
    s.at(5000)          # as after the millisecond counter wraps
    check("recover refused when the counter wraps", "first minute" in console(s, "recover"), s.log)

    console(s, "unaltra1")
    out = console(s, "defaults")
    check("serial defaults: factory password, change it at once", out.endswith("new password: "), out)
    check("serial defaults: web too", "200" in web("/api/status", auth=factory)[0])
    console(s, PASS)
    console(s, PASS)
    body = web("/api/defaults", post=True)[1]
    check("web defaults: factory password again", "200" in web("/api/status", auth=factory)[0], body)

    fresh = Sim()
    fresh.owner()
    fresh.at(20_000)
    check("recover in the first minute", "restored" in console(fresh, "recover"), fresh.log)
    check("recovered: factory password on web",
          json.loads(fresh.http(request("/api/status", auth=factory))[1])["defpass"] == 1)


def test_features(s):
    print("switch features")
    s.owner()
    sw = Switch(s)
    chips = sw.chips
    s.at(1000)

    def post(path, body=""):
        return s.http(request(path, post=True, body=body))[1].decode()

    def cfg():
        head, body = s.http(request("/api/cfg"))
        try:
            return json.loads(body)
        except ValueError as e:
            check("cfg is JSON", False, f"{e}: {body!r}")
            raise

    c = cfg()
    check("cfg document", c["on"] == 0 and c["vlan"] == [{"id": 1, "m": 1023, "u": 1023, "n": "default"}], c)
    check("internal ports found", c["int"] == [{"link": LINK, "cpu": CPU}, {"link": LINK, "cpu": -1}], c["int"])
    check("nothing written without settings", not chips[0].writes and not chips[1].writes, chips[0].writes[:5])

    # ports 1,2 in VLAN 10, uplink (port 9, chip 0 port 4) carries it tagged
    vlan = "on=1&v=1:3fc:3fc,10:103:3&p=10,10,1,1,1,1,1,1,1,1"
    r = post("/api/vlan", vlan)
    check("VLAN applied", r.startswith("applied"), r)
    mbr, untag = chips[0].vlan[10]
    want = 1 << 0 | 1 << 1 | 1 << 4 | 1 << LINK
    check("chip 0 VLAN 10 members", mbr == want and untag == 3, (hex(mbr), hex(untag)))
    mbr, untag = chips[0].vlan[1]
    check("management stays in VLAN 1", mbr >> CPU & 1 and untag >> CPU & 1 and mbr >> LINK & 1 and not untag >> LINK & 1, (hex(mbr), hex(untag)))
    check("chip 1 VLAN 10 only on the link", chips[1].vlan[10] == (1 << LINK, 0), chips[1].vlan[10])
    check("PVID of ports 1 and 2", chips[0].reg[0x0700] == 0x0101 and chips[0].reg[0x0701] == 0, (chips[0].reg[0x0700], chips[0].reg[0x0701]))
    check("filtering on", chips[0].reg[0x07A8] & 1 and chips[1].reg[0x07A8] & 1)
    check("other actions wait", "confirm" in post("/api/poe?p=1&a=off"))
    head, body = s.http(request("/api/status"))
    check("countdown reported", 55 <= json.loads(body)["pend"] <= 60, body[:200])

    # nobody confirms: it goes back
    s.at(70000)
    s.m.call("web_poll")
    check("unconfirmed VLANs are undone", cfg()["on"] == 0 and not chips[0].reg[0x07A8] & 1 and chips[0].vlan[10] == (0, 0), chips[0].vlan)
    check("flat VLAN left behind", chips[0].vlan[1] == (0x7FF, 0x7FF), chips[0].vlan[1])

    post("/api/vlan", vlan)
    check("confirm saves", post("/api/confirm") == "ok")
    check("name a VLAN", post("/api/vname?id=10", "name=Telecamere") == "ok")
    s.at(200000)
    s.m.call("web_poll")
    s.m.call("config_load")
    c = cfg()
    check("VLANs kept", c["on"] == 1 and c["vlan"][1] == {"id": 10, "m": 0x103, "u": 3, "n": "Telecamere"} and c["pvid"][0] == 10, c)
    check("VLAN 1 cannot be emptied", "have a port" in post("/api/vlan", "on=1&v=1:0:0&p=1,1,1,1,1,1,1,1,1,1"))
    check("PVID outside membership refused", "PVID" in post("/api/vlan", "on=1&v=1:3fe:3fe&p=1,1,1,1,1,1,1,1,1,1"))
    eight = "on=1&v=1:3ff:3ff," + ",".join(f"{4000 + i}:3ff:0" for i in range(7)) + "&p=1,1,1,1,1,1,1,1,1,1"
    check(f"8 VLANs fit in a request ({len(eight)} bytes)", post("/api/vlan", eight).startswith("applied"))
    check("revert button", post("/api/revert") == "ok")
    s.m.call("web_poll")
    check("revert restores the saved set", cfg()["vlan"][1]["id"] == 10 and chips[0].vlan[4000] == (0, 0), cfg()["vlan"])

    # mirroring: monitor port 3, sources ports 1 and 2 (same chip), 5 (other chip) ignored
    check("mirror", post("/api/mirror", "dst=3&src=19&dir=3") == "ok")
    check("mirror registers", chips[0].reg[0x121C] == (0 | 2 << 4 | 1 << 9 | 1 << 10) and chips[0].reg[0x12FB] == 3 and chips[1].reg[0x12FB] == 0,
          (hex(chips[0].reg[0x121C]), chips[0].reg[0x12FB]))
    check("isolation", post("/api/iso", "m=2,0,0,0,0,0,0,0,0,0") == "ok" and chips[0].reg[0x08A2] == 0x7FD and chips[0].reg[0x08A3] == 0x7FF,
          chips[0].reg.get(0x08A2))
    check("rate limit", post("/api/rate", "in=100,0,0,0,0,0,0,0,0,0&out=0,50,0,0,0,0,0,0,0,0") == "ok")
    check("rate registers", chips[0].reg[0x000F] == 12500 and chips[0].reg[0x038E] == 6250 and chips[0].reg[0x002F] == 0xFFFF,
          (chips[0].reg.get(0x000F), chips[0].reg.get(0x038E)))
    check("storm control", post("/api/storm", "v=10,0,0") == "ok" and chips[0].reg[0x0A40] == 0x1F and chips[0].reg[0x0A41] == 0 and chips[0].reg[0x1400] == 1250,
          (chips[0].reg.get(0x0A40), chips[0].reg.get(0x1400)))
    check("EEE", post("/api/eee", "m=1") == "ok" and chips[0].ocp[0, 0xA5D0] == 6 and not chips[0].ocp.get((1, 0xA5D0)), chips[0].ocp.get((0, 0xA5D0)))
    check("speed 100 full", post("/api/speed?p=2&v=2") == "ok" and chips[0].ocp[1, 0xA408] == 0x0D01 and chips[0].ocp[1, 0xA412] == 0,
          (hex(chips[0].ocp[1, 0xA408]), hex(chips[0].ocp[1, 0xA412])))
    check("uplink speed protected", "uplink" in post("/api/speed?p=9&v=4"))
    check("uplink cannot be switched off", "uplink" in post("/api/port?p=9&a=off"))

    chips[0].lut = [(bytes([0, 17, 34, 51, 68, 85]), 10, 0), (bytes([2, 0, 0, 0, 0, 1]), 1, CPU), (bytes([2, 0, 0, 0, 0, 2]), 1, LINK)]
    chips[1].lut = [(bytes([2, 0, 0, 0, 0, 3]), 1, 0)]
    head, body = s.http(request("/api/mac"))
    m = json.loads(body)
    check("MAC table: front ports and management, not the link", m == [
        {"m": "00:11:22:33:44:55", "v": 10, "p": 1, "a": 3}, {"m": "02:00:00:00:00:01", "v": 1, "p": 0, "a": 3},
        {"m": "02:00:00:00:00:03", "v": 1, "p": 5, "a": 3}], m)

    # after a restart of the processor the saved set-up is written again
    for chip in chips:
        chip.reg = {k: v for k, v in chip.reg.items() if 0x1352 <= k <= 0x135C}
        chip.vlan.clear()
    s.m.call("config_load")
    s.m.call("sw_init")
    check("settings applied at start", chips[0].reg.get(0x07A8, 0) & 1 and chips[0].vlan[10][1] == 3 and chips[0].reg[0x000F] == 12500, chips[0].vlan)

    check("factory reset", "factory" in post("/api/defaults") and not chips[0].reg[0x07A8] & 1 and chips[0].reg[0x000F] == 0xFFFF)


APP_BASE, APP_MAX, STAGE, RECORD = 0x400, 0x1EA00, 0x400 + 0x1EA00, 0x3D800


class PowerLost(Exception):
    pass


class Started(Exception):
    pass


class Chip:
    """the flash controller and the restart, as the recovery program sees them"""

    def __init__(self, s):
        self.s, self.m = s, s.m
        self.reg = {0x40001804: 0, 0x40001800: 0, 0x40001809: 0x80}
        for a in self.reg:
            self.m.io_write[a] = lambda v, a=a: self.reg.__setitem__(a, v)
        self.m.io_write[0x40001808] = self.command
        self.m.io_write[0x40001046] = self.reset
        self.cut, self.commands = None, 0

    def command(self, v):
        assert self.reg[0x40001809] == 0x88, "flash written while locked"
        a = self.reg[0x40001804]
        assert APP_BASE <= a < STAGE or a == RECORD, f"recovery program writes {a:#x}"
        size = 512 if v == 0xA6 else 4
        if self.commands == self.cut:       # the supply fails here: half done, rubbish
            self.m.flash[a:a + size] = bytes((a + 37 * i) & 0xFF for i in range(size))
            raise PowerLost
        self.commands += 1
        if v == 0xA6:
            self.m.flash[a:a + 512] = b"\xff" * 512
        else:
            old = int.from_bytes(self.m.flash[a:a + 4], "little")
            self.m.flash[a:a + 4] = (old & self.reg[0x40001800]).to_bytes(4, "little")

    def reset(self, v):
        if v & 1:
            raise PowerLost

    def power_on(self, cut=None):
        """runs the recovery program; returns started, lost (power) or stuck"""
        m, step = self.m, self.m.step
        self.cut, self.commands = cut, 0

        def inside():
            assert m.r[15] < APP_BASE, f"recovery program runs code at {m.r[15]:#x}"
            step()

        def start(*a):
            raise Started

        entry = m.addr("Reset_Handler")
        m.step, m.stubs[entry] = inside, start
        try:
            m.call("Boot_Reset", limit=60_000_000)
        except Started:
            return "started"
        except PowerLost:
            return "lost"
        except Fault:
            return "stuck"
        finally:
            m.step = step
            del m.stubs[entry]


def test_update(s):
    print("firmware update")
    s.owner()
    import zlib
    image = (ELF.parent / "gps208.bin").read_bytes()
    app = len(image)
    check(f"image leaves room ({app} of {APP_MAX} bytes)", app <= APP_MAX)
    check("the file is the program without the recovery block",
          bytes(s.m.flash[APP_BASE:APP_BASE + app]) == image and s.m.addr("vectors") == APP_BASE)
    boot = bytes(s.m.flash[:APP_BASE])
    s.at(1000)
    installed = []
    s.m.stub("fw_apply", lambda m, n, *a: installed.append(n))

    def upload(data, crc=None):
        crc = zlib.crc32(data) if crc is None else crc
        r = s.http(request(f"/api/fw?crc={crc:x}", post=True, body=data))[1].decode()
        return r

    check("damaged transfer refused", "damaged" in upload(image, 1))
    check("wrong file refused", "not a GPS208 firmware" in upload(bytes(range(256)) * 16))
    check("file with the recovery block refused", "not a GPS208 firmware" in upload((boot + image)[:APP_MAX]))
    check("too large refused", "file size" in upload(b"x" * (APP_MAX + 1)))
    head, body = s.http(request("/api/fw?crc=0", post=True, body=image, auth="admin:no"))
    check("needs the password", body in (b"", b"login required"), (head, body))
    check("unsigned upload refused", s.http(request("/api/fw?crc=0", post=True, body=image, auth=None))[1] == b"login required")

    g = s.hello()
    key = derive(bytes.fromhex(g["s"]), "admin", PASS)
    path, n = f"/api/fw?crc={zlib.crc32(image):x}", g["c"] + 1
    header = sign(key, g["n"], n, "POST", path, image)
    direct = s.http(raw_request("POST", path, image, header))[1]
    check("upload without the opening request refused", direct == b"login required", direct)
    start = raw_request("POST", "/api/fwstart", header=sign(key, g["n"], n, "POST", "/api/fwstart", b""))
    check("opening request", s.http(start)[1] == b"ok")
    other = s.http(raw_request("POST", path, image, sign(key, g["n"], n, "POST", path, image[:-4] + b"evil")))[1]
    s.at(1500)
    s.m.call("web_poll")
    check("a file that was not the signed one is never installed", b"signature" in other and not installed, other)
    check("the opening request cannot be sent twice", "409" in s.http(start)[0])
    r = upload(image)
    check("good image accepted", r == "ok", r)
    check("staged copy matches", bytes(s.m.flash[STAGE:STAGE + app]) == image)
    for ms in (2000, 2100, 3000):
        s.at(ms)
        s.m.call("web_poll")
    check("installs once the reply is out", installed[:1] == [app], installed)

    del s.m.stubs[s.m.addr("fw_apply")]
    chip = Chip(s)
    erased = lambda: bytes(s.m.flash[RECORD:RECORD + 16]) == b"\xff" * 16
    check("nothing to install: starts the program, writes nothing",
          chip.power_on() == "started" and not chip.commands, chip.commands)

    s.log = ""
    s.m.call("fw_apply", app)
    check("installation recorded, then restart", "<reboot>" in s.log and not erased(), s.log)
    s.m.flash[APP_BASE:APP_BASE + app] = bytes(app)        # some other program
    result = chip.power_on()
    check(f"recovery program installs the image and starts it ({chip.commands} flash commands)",
          result == "started" and bytes(s.m.flash[APP_BASE:APP_BASE + app]) == image and erased(), result)
    check("recovery block untouched", bytes(s.m.flash[:APP_BASE]) == boot)

    # power failures, on a short image so that many places can be tried
    small = image[:0x98] + bytes((i * 7 + i // 256) & 0xFF for i in range(0x98, 3000))

    def pending():
        s.m.flash[STAGE:STAGE + 4096] = small + b"\xff" * (4096 - len(small))
        s.m.flash[APP_BASE:APP_BASE + 4096] = bytes(4096)
        s.m.call("fw_apply", len(small))

    def done():
        """installed, and the next start has nothing left to do"""
        return (bytes(s.m.flash[APP_BASE:APP_BASE + len(small)]) == small
                and chip.power_on() == "started" and not chip.commands)

    pending()
    chip.power_on()
    total = chip.commands
    points = sorted({0, 1, 2, 128, 129, 130, 258, total // 2, total - 3, total - 2, total - 1}
                    | {(i * 211 + 5) % total for i in range(12)})
    bad = []
    for cut in points:
        pending()
        first, second = chip.power_on(cut), chip.power_on()
        if (first, second) != ("lost", "started") or not done():
            bad.append((cut, first, second))
    check(f"power failure at {len(points)} of the {total} steps: installed at the next start", not bad, bad[:5])

    pending()
    results = [chip.power_on(cut) for cut in (0, 1, 400, 500, total - 1)]
    check("several failures in a row", results[:4] == ["lost"] * 4 and chip.power_on() == "started" and done(),
          results)

    pending()
    s.m.flash[STAGE + 2000] ^= 1
    before = bytes(s.m.flash[:STAGE])
    check("damaged upload never copied",
          chip.power_on() != "lost" and not chip.commands and bytes(s.m.flash[:STAGE]) == before, chip.commands)

    s.m.flash[APP_BASE:APP_BASE + app] = image
    s.m.flash[RECORD:RECORD + 512] = b"\xff" * 512
    reached = []
    for n in range(2, 36):
        want = int.from_bytes(s.m.flash[APP_BASE + 4 * n:APP_BASE + 4 * n + 4], "little") & ~1
        if not want:
            continue
        hit, old = [], s.m.stubs.get(want)
        s.m.stubs[want] = lambda *a: hit.append(n)
        s.m.ipsr = n
        s.m.call("Boot_Forward", limit=20)
        s.m.ipsr = 0
        if old:
            s.m.stubs[want] = old
        else:
            del s.m.stubs[want]
        reached.append((n, hit == [n]))
    check(f"interrupts reach the program's handlers ({len(reached)} vectors)",
          len(reached) > 20 and all(ok for _, ok in reached), [n for n, ok in reached if not ok])


def console(s, line):
    """type a line on the serial console, return what it prints"""
    s.log = ""
    rx = list((line + "\r").encode())
    s.m.io_read[0x40003400 + 0x0A] = lambda: min(len(rx), 8)
    s.m.io_read[0x40003400 + 0x08] = lambda: rx.pop(0)
    while rx:
        s.m.call("UART1_IRQHandler")
        s.m.call("console_poll")
    return s.log


def login(s, password=PASS):
    """first access from the serial console"""
    for line in ("admin", password, password):
        console(s, line)


def test_serial(s):
    print("serial console")
    Switch(s)
    s.at(1000)
    login(s)
    run = lambda line: console(s, line)

    def web(path):
        return json.loads(s.http(request(path, auth="admin:segretissima"))[1])

    check("echo, answer, prompt", run("uplink 10") == "uplink 10\r\nok\r\n> ", repr(s.log))
    check("help lists the commands", all(w in run("help") for w in ("status", "dhcp", "host", "password", "reboot")), s.log)
    check("unknown command", "error: unknown" in run("frobnicate 1"), s.log)
    out = run("password segretissima")
    check("password not echoed", "segretissima" not in out and "password *" in out and "password changed" in out, repr(out))
    check("short password refused", "error:" in run("password abc"), s.log)

    gone = ["show config", "vlan", "mac", "port 1 off", "poe 1 off", "name 1 x", "map 1 0 0", "mirror off", "r 0 1300", "unifi on"]
    still = [w for w in gone if "error: unknown" not in run(w)]
    check("settings are no longer on the cable", not still, still)

    for line in ("host Rack 1", "ip 10.1.2.3", "mask 255.255.0.0", "gw 10.1.0.1", "dhcp on", "uplink 9"):
        out = run(line)
        if line == "host Rack 1":
            check("a name is one word", "error:" in out, out)
            out = run("host Rack-1")
        check(f"accepted: {line.split()[0]}", "ok" in out and "error:" not in out, out)
    check("refused: a bad address", "bad address" in run("ip 10.1.2.999"), s.log)
    check("the page's features still work here", "ok" in run("jumbo on"), s.log)
    check("vlan off: the way back in", "ok" in run("vlan off") and "error:" not in s.log, s.log)
    check("saved", "saved" in run("save"), s.log)
    s.m.call("config_load")
    got = web("/api/status")
    check("kept after a reload", got["host"] == "Rack-1" and got["c"]["uplink"] == 9 and got["c"]["ip"] == "10.1.2.3", got["c"])


def command(s, text):
    """one console command through the web"""
    return s.http(request("/api/cmd", post=True, body=text))[1].decode()


def lacp_frame(front_tags, partner_no, state):
    """a partner's LACPDU as the switch chip hands it to the processor"""
    f = bytes([1, 0x80, 0xC2, 0, 0, 2]) + bytes([2, 9, 9, 9, 9, 9])
    for port in front_tags:
        f += bytes([0x88, 0x99, 0x04, 0x00, 0x00, 0x00, 0x00, port])
    actor = bytes([0x80, 0, 2, 9, 9, 9, 9, 9, 0, 1, 0x80, 0, 0, partner_no])
    f += bytes([0x88, 0x09, 1, 1, 1, 20]) + actor + bytes([state, 0, 0, 0])
    f += bytes([2, 20]) + bytes(18) + bytes([3, 16])
    return f + bytes(124 - len(f))


def acl_fields(chip, index):
    """value and mask the chip would compare, from the TCAM halves"""
    care, data = chip.acl_rule[index], chip.acl_rule[0x40 | index]
    return [(data[i], care[i] | data[i]) for i in range(9)]


def test_more(s):
    print("loop, cable, jumbo, flow, QoS, aggregation, IGMP, ACL")
    s.owner()
    sw = Switch(s)
    a, b = sw.chips
    s.set_ports()
    for i in (1, 4, 5):                     # the ports the groups use are plugged in
        s.m.write(s.m.addr("ports") + 48 * i, bytes([1, 1]))
    s.at(1000)
    cmd = lambda t: command(s, t)

    head, body = s.http(request("/api/cmd", post=True, body="jumbo on", auth=None))
    check("commands from the web need the password", "401" in head and not a.writes, head)
    for bad in ("password nuova123", "reboot", "defaults"):
        check(f"web does not run '{bad.split()[0]}'", "ok" != cmd(bad) and "200" in s.http(request("/api/status"))[0])

    cmd("jumbo on")
    check("jumbo on: 9216 on both chips", a.reg[0x088C] & 0x3FFF == 9216 and b.reg[0x088C] & 0x3FFF == 9216, (a.reg.get(0x088C), b.reg.get(0x088C)))
    cmd("jumbo off")
    check("jumbo off: 1536", a.reg[0x088C] & 0x3FFF == 1536, a.reg.get(0x088C))

    for chip in (a, b):
        for p in range(5):
            chip.ocp[p, 0xA408] = 0x0DE1
    cmd("flow 1,5 off")
    check("flow control off is advertised per port", not a.ocp[0, 0xA408] & 0x0C00 and not b.ocp[0, 0xA408] & 0x0C00 and a.ocp[1, 0xA408] & 0x0C00,
          (hex(a.ocp[0, 0xA408]), hex(a.ocp[1, 0xA408])))

    cmd("qos strict dscp")
    check("QoS: four queues", a.reg[0x0900] == 0x4444 and b.reg[0x0901] == 0x4444, (a.reg.get(0x0900), b.reg.get(0x0901)))
    cmd("prio 2 5")
    check("priority of port 2", a.reg[0x0877] == 0x0050, hex(a.reg.get(0x0877, 0)))
    check("strict: no queue is weighted", a.reg[0x0302] == 0, a.reg.get(0x0302))
    cmd("qos weighted dot1p")
    check("weighted: weights 1 2 4 8", a.reg[0x0302] == 0x8787 and [a.reg[0x030C + i] for i in (0, 1, 2, 7)] == [1, 2, 4, 8], a.reg.get(0x0302))
    cmd("qos off")
    check("QoS off: one queue again", a.reg[0x0900] == 0x1111, a.reg.get(0x0900))

    cmd("igmp on")
    check("IGMP snooping on, queriers up the uplink and the link", a.reg[0x1C00] & 9 == 9 and a.reg[0x1C04] == 1 << 4 | 1 << LINK and b.reg[0x1C04] == 1 << LINK,
          (a.reg.get(0x1C00), a.reg.get(0x1C04), b.reg.get(0x1C04)))
    cmd("igmp off")
    check("IGMP snooping off", not a.reg[0x1C00] & 1 and not a.reg[0x0A30] & 0x18, a.reg.get(0x1C00))

    # --- loop detection
    for chip in (a, b):
        for p in range(5):
            chip.ocp[p, 0xA400] = 0x1140
    cmd("loop block")
    check("loop detection on both chips", a.reg[0x18E0] & 1 and b.reg[0x18E0] & 1 and a.reg[0x18E4] == 0x1F and a.reg[0x18E8 + 2] != b.reg[0x18E8 + 2],
          (a.reg.get(0x18E0), a.reg.get(0x18E4)))
    a.reg[0x18F1] = 1 << 1 | 1 << 4            # port 2 and the uplink
    s.at(3000)
    s.m.call("features_poll")
    check("looped port is switched off", a.ocp[1, 0xA400] & 0x0800, hex(a.ocp[1, 0xA400]))
    check("the uplink never is", not a.ocp[4, 0xA400] & 0x0800, hex(a.ocp[4, 0xA400]))
    check("state is told", "# loop on 2,9 blocked 2" in s.http(request("/api/feat"))[1].decode())
    a.reg[0x18F1] = 0
    s.at(400_000)
    s.m.call("features_poll")
    check("tried again after 5 minutes", not a.ocp[1, 0xA400] & 0x0800, hex(a.ocp[1, 0xA400]))
    cmd("loop off")
    check("loop detection off", not a.reg[0x18E0] & 1 and not a.reg[0x18E4], a.reg.get(0x18E0))

    # --- cable test
    for k, (code, raw) in enumerate(((0x60, 984), (0x48, 400), (0x50, 24), (0x42, 80))):
        a.cable[1, 0x802A + 4 * k] = code
        a.cable[1, 0x802C + 4 * k] = raw
    s.at(500_000)
    check("cable test starts", cmd("cable 2").startswith("testing"))
    check("not on the uplink", "error" in cmd("cable 9"))
    s.log = ""
    s.at(501_000)
    s.m.call("features_poll")
    want = "cable 2 done A:ok:12.3m B:open:5.0m C:short:0.3m D:mismatch:1.0m"
    check("cable test result", want in s.log, s.log)
    check("result kept for the page", want in s.http(request("/api/feat"))[1].decode())

    # --- static aggregation
    check("group across chips refused", "error" in cmd("lag 1,5 static"))
    check("uplinks cannot be grouped", "error" in cmd("lag 9,10 static"))
    cmd("lag 1,2 static")
    check("static group of ports 1,2", a.reg[0x08D0] & 0x0F == 3, a.reg.get(0x08D0))
    cmd("lag off")
    check("group removed", not a.reg[0x08D0] & 0x0F, a.reg.get(0x08D0))

    # --- LACP
    desc, buf = 0x20008400, 0x20008500
    s.m.write(desc, u32(0) + u32(0) + u32(buf) + u32(desc))
    s.m.write(s.m.addr("DMATxDescToSet"), u32(desc))
    sent = []
    s.m.stub("ETH_TxPktChainMode", lambda m, n, p, *x: sent.append(bytes(m.read(p, n))) or 1)

    def run(ms, frames=()):
        for f in frames:
            s.m.write(0x20008000, f)
            s.m.call("l2_rx", 0x20008000, len(f))
        s.at(ms)
        s.m.call("lacp_poll")
        for k in range(1, 4):
            s.at(ms + 250 * k)
            s.m.call("lacp_poll")

    cmd("lag 1,2 lacp")
    check("LACP frames are trapped to the processor", a.reg[0x0802] & 0x0180 == 0x0080 and a.reg[0x121A] & 1 and a.reg[0x1219] == 1 << CPU and b.reg[0x1219] == 1 << LINK,
          (a.reg.get(0x0802), a.reg.get(0x121A), a.reg.get(0x1219), b.reg.get(0x1219)))
    run(600_000)
    check("no partner yet: one port forwards, the other waits", a.reg[0x0A00] & 0x0F == 0x07 and not a.reg.get(0x08D0, 0) & 0x0F,
          (hex(a.reg[0x0A00]), a.reg.get(0x08D0)))
    f = sent[0] if sent else b""
    check("we speak first: tagged LACPDU for port 1", f[:6] == bytes([1, 0x80, 0xC2, 0, 0, 2]) and f[6:12] == MAC and f[12:14] == b"\x88\x99"
          and f[18:20] == bytes([0, 1]) and f[20:24] == bytes([0x88, 0x09, 1, 1]) and len(f) == 20 + 2 + 110, f.hex())
    synced = 0x3D                               # active, aggregate, sync, collecting, distributing
    run(601_000, [lacp_frame([0], 1, synced), lacp_frame([1], 2, synced)])
    check("both agree: aggregated", a.reg[0x08D0] & 0x0F == 3 and a.reg[0x0A00] & 0x0F == 0x0F, (a.reg.get(0x08D0), hex(a.reg[0x0A00])))
    run(603_000)
    ours = [f for f in sent if f[18:20] == bytes([0, 2])]
    check("our state says in sync and distributing", ours and ours[-1][40] & 0x38 == 0x38, ours[-1].hex() if ours else sent)
    run(800_000)
    check("partner silent: back to one port", not a.reg[0x08D0] & 0x0F and a.reg[0x0A00] & 0x0F == 0x07, (a.reg.get(0x08D0), hex(a.reg[0x0A00])))

    sent.clear()
    cmd("lag off 1")
    cmd("lag 5,6 lacp")
    run(900_000, [lacp_frame([LINK, 0], 1, synced), lacp_frame([LINK, 1], 2, synced)])
    check("group on the other chip, through the link", b.reg.get(0x08D0, 0) & 0x0F == 3, b.reg.get(0x08D0))
    f = [x for x in sent if x[26:28] == bytes([0, 1])]
    check("its frames carry two tags", f and f[0][12:14] == b"\x88\x99" and f[0][18:20] == bytes([0, 1 << LINK]) and f[0][20:22] == b"\x88\x99",
          f[0].hex() if f else sent)
    cmd("lag off")
    check("LACP off: no trap, everything forwards", not a.reg[0x121A] & 1 and not a.reg[0x0802] & 0x0180 and b.reg[0x0A00] == 0xFFFF,
          (a.reg.get(0x121A), a.reg.get(0x0802), b.reg.get(0x0A00)))

    # --- ACL
    check("cannot drop all from the uplink", "error" in cmd("acl 1 drop ports 9"))
    check("MAC and IP conditions do not mix", "error" in cmd("acl 1 drop ports 1 smac 00:11:22:33:44:55 dport 80"))
    cmd("acl 1 drop ports 1 sip 10.0.0.0/8 proto tcp dport 80")
    check("ACL on for the ports of chip 0 only", a.reg[0x06D5] == 0x1F and not b.reg.get(0x06D5), (a.reg.get(0x06D5), b.reg.get(0x06D5)))
    f = acl_fields(a, 2)
    check("rule: 10.0.0.0/8, TCP, port 80, IPv4", f[1] == (0, 0) and f[2] == (0x0A00, 0xFF00) and f[5] == (6, 0xFF) and f[6] == (80, 0xFFFF) and f[7] == (0x0800, 0xFFFF),
          [(hex(v), hex(m)) for v, m in f])
    check("rule: port 1 only", a.acl_rule[2][0] & 7 and (a.acl_rule[2][0] >> 8) == 0xFE and not a.acl_rule[0x42][0] >> 8, (hex(a.acl_rule[2][0]), hex(a.acl_rule[0x42][0])))
    check("rule: drop", a.acl_act[2] == [0, 1 << 14, 0, 0], a.acl_act[2])
    mine = acl_fields(a, 0)
    check("management is always let through", mine[1][0] == MAC[4] << 8 | MAC[5] and mine[3][0] == MAC[0] << 8 | MAC[1] and a.acl_act[0] == [0, 0, 0, 0], mine)
    cmd("acl 2 prio 6 ports 5 vlan 20")
    check("priority rule on chip 1", b.reg[0x06D5] and b.acl_act[2] == [0, 0, 6, 0] and acl_fields(b, 2)[8] == (20, 0x0FFF), b.acl_act.get(2))
    lines = s.http(request("/api/feat"))[1].decode()
    check("rules listed", "acl 1 drop ports 1 " in lines and "acl 2 prio 6 ports 5 vlan 20" in lines, lines)

    # --- kept in flash
    cmd("lag 3,4 static")
    cmd("loop report")
    cmd("jumbo on")
    check("save", cmd("save").startswith("saved"))
    before = s.http(request("/api/feat"))[1].decode().split("# ")[0]
    s.m.call("config_load")
    after = s.http(request("/api/feat"))[1].decode().split("# ")[0]
    check("features read back from flash", before == after and "lag 3-4 static" in after and "acl 2 prio 6" in after, after)
    for chip in (a, b):
        chip.reg = {k: v for k, v in chip.reg.items() if 0x1352 <= k <= 0x135C}
        chip.acl_rule.clear()
    s.m.call("sw_init")
    check("applied again at start", a.reg[0x08D0] & 0x0F == 0x0C and a.reg[0x18E0] & 1 and b.reg[0x088C] & 0x3FFF == 9216 and 2 in a.acl_rule,
          (a.reg.get(0x08D0), a.reg.get(0x18E0), b.reg.get(0x088C)))
    cmd("acl 1 off")
    cmd("acl 2 off")
    check("no rules left: ACL off", not a.reg[0x06D5] and not b.reg[0x06D5] and not a.acl_rule, (a.reg.get(0x06D5), a.acl_rule))
    out = command(s, "modules")
    check("modules with versions", "loop   1.0  on" in out and "acl    1.0  off" in out, out)

    # --- settings survive a power cut while saving, and a shorter old record
    cmd("uplink 8")
    cmd("save")
    cmd("uplink 7")
    cmd("save")
    slots = [0x3E000, 0x3E400]
    seqs = [int.from_bytes(s.m.flash[x + 6:x + 8], "little") for x in slots]
    newest = slots[seqs.index(max(seqs))]
    s.m.flash[newest + 20] ^= 0xFF
    s.m.call("config_load")
    uplink = json.loads(s.http(request("/api/status"))[1])["c"]["uplink"]
    check("damaged newest copy: the one before is used", uplink == 8, (uplink, seqs))

    # --- the address on the label, kept by the factory in the data flash
    out = 0x20008000
    s.m.stub("WCHNET_GetMacAddr", lambda m, p, *x: m.write(p, b"CHIPID"))
    for text, want, name in ((b"5414A7000001", bytes.fromhex("5414a7000001"), "label address used"),
                             (b"\xff" * 12, b"CHIPID", "blank data flash: the processor's own"),
                             (b"0114A7000001", b"CHIPID", "a group address is not taken")):
        s.m.flash[0x3E820:0x3E82C] = text
        s.m.call("mac_load", out)
        check(name, s.m.read(out, 6) == want, s.m.read(out, 6).hex())


def test_access(s):
    print("signed requests, stored key, pauses")
    s.owner()
    s.at(1000)
    status = lambda r: s.http(r)[0].split(" ")[1]
    ok = request("/api/status")

    g = s.hello()
    check("hello gives only salt, nonce and counter", sorted(g) == ["c", "n", "s", "wait"] and len(g["n"]) == 16, g)
    # one more byte each time: the padding of SHA-256 meets every case
    odd = [n for n in range(64) if " 200 " not in s.http(request("/api/flush", post=True, body="x" * n))[0]]
    check("signatures agree for every length of message", not odd, odd)
    flash = bytes(s.m.flash)
    record = flash[0x3DA00:0x3DA00 + 48]
    key = derive(bytes.fromhex(g["s"]), "admin", PASS)
    check("password not in flash, only its key", PASS.encode() not in flash and record[:4] == b"PAS2" and record[12:44] == key, record.hex())
    check("new salt, not the factory one", bytes.fromhex(g["s"]) != b"GPS208V6", g["s"])

    wire = ok.build(s)
    check("signed request answered", status(wire) == "200")
    check("the password is not on the wire", PASS.encode() not in wire and base64.b64encode(PASS.encode()) not in wire)
    check("the same bytes again: refused", status(wire) == "409")
    check("a changed request: refused", status(ok.build(s).replace(b"/api/status", b"/api/cfg")) == "401")
    act = request("/api/name?p=2", post=True, body="name=uno").build(s)
    check("a changed body: refused", status(act.replace(b"name=uno", b"name=due")) == "401")
    check("the original goes through", status(act) == "200")

    old = ok.build(s)
    s.m.write(s.m.addr("nonce"), b"\0")            # as after a restart of the processor
    s.m.write(s.m.addr("last_count"), u32(0))
    check("recorded before a restart: refused", [status(old) for _ in range(8)] == ["409"] * 8)
    check("and not counted as guessing", status(ok) == "200")

    # changing the password: neither the new one nor its key is visible
    wire = request("/api/password", post=True, body="pass=Nuova!pass9").build(s)
    check("password changed", s.http(wire)[1] == b"password changed")
    new = derive(bytes.fromhex(s.hello()["s"]), "admin", "Nuova!pass9")
    check("neither new password nor key on the wire", b"Nuova" not in wire and new.hex().encode() not in wire)
    check("old password refused, new one good", status(ok) == "401" and status(request("/api/status", auth="admin:Nuova!pass9")) == "200")
    good = request("/api/status", auth="admin:Nuova!pass9")
    bad = request("/api/status", auth="admin:sbagliata")

    pc, thief = (192, 168, 1, 10), (192, 168, 1, 66)
    s.peer(pc)
    seen = good.build(s)                            # someone records a good request
    status(seen)
    s.peer(thief)
    mixed = [(status(bad), status(seen)) for _ in range(5)]
    check("replaying it does not reset the count of wrong ones",
          [m[0] for m in mixed] == ["401"] * 5 and mixed[-1][1] == "429", mixed)
    s.peer((192, 168, 1, 67))
    thief = (192, 168, 1, 67)
    check("five wrong passwords", [status(bad) for _ in range(5)] == ["401"] * 5)
    check("then a pause, even for the right one", status(good) == "429" and s.hello()["wait"] == 30, s.hello())
    s.peer(pc)
    check("others are not locked out", status(good) == "200")
    s.peer(thief)
    s.at(32000)
    check("pause over", s.hello()["wait"] == 0)
    check("one more wrong one: twice as long", status(bad) == "401" and s.hello()["wait"] == 60, s.hello())

    s.at(200_000)
    s.peer(pc)
    status(good)
    codes = []
    for k in range(30):                             # many addresses, one guess each
        s.peer((10, 0, 0, k))
        codes.append(status(bad))
    s.peer((10, 0, 0, 99))
    check("guesses from many addresses stop everybody new", codes == ["401"] * 30 and status(good) == "429", codes)
    s.peer(pc)
    check("but not whoever was last let in", status(good) == "200")
    s.peer((10, 0, 0, 99))
    s.at(262_000)
    check("after a minute all may try again", status(good) == "200")

    for _ in range(5):
        console(s, "sbagliata")
    check("serial: five wrong, then a minute's wait", "too many" in console(s, "Nuova!pass9"), s.log)
    s.at(330_000)
    check("serial: good after the wait", console(s, "Nuova!pass9").endswith("> "), s.log)


def test_mgmt(s):
    print("management VLAN")
    s.owner()
    sw = Switch(s)
    a, b = sw.chips
    s.at(1000)
    asked = []
    s.m.stub("WCHNET_DHCPStop", lambda m, *x: asked.append("stop") or 0)
    s.m.stub("WCHNET_DHCPStart", lambda m, *x: asked.append("start") or 0)
    s.m.write(s.m.addr("leasing"), b"\x01")          # as when the address comes from DHCP

    def post(path, body=""):
        return s.http(request(path, post=True, body=body))[1].decode()

    def cfg():
        return json.loads(s.http(request("/api/cfg"))[1])

    def cpu_vlans():
        return sorted(v for v, (mbr, _) in a.vlan.items() if mbr >> CPU & 1)

    def cpu_pvid():
        return a.reg.get(0x0700 + CPU // 2, 0) >> (8 * (CPU & 1)) & 0x1F

    # ports 7,8 and the uplink carry VLAN 10
    table = "v=1:3ff:3ff,10:1c0:c0&p=1,1,1,1,1,1,10,10,1,1"
    check("VLAN 1 by default", cfg()["mv"] == 1)
    for bad in ("&m=20", "&m=0"):
        r = post("/api/vlan", "on=1&" + table + bad)
        check(f"management VLAN that is not there refused ({bad})", "management VLAN" in r, r)
    r = post("/api/vlan", "on=1&" + table + "&m=10")
    check("moved: three minutes to confirm", "3 minutes" in r, r)
    mbr, untag = a.vlan[10]
    check("processor in VLAN 10 only, untagged", cpu_vlans() == [10] and untag >> CPU & 1, (cpu_vlans(), hex(untag)))
    check("its frames enter VLAN 10", cpu_pvid() == 1, cpu_pvid())
    check("asks DHCP again there", asked == ["stop", "start"], asked)
    check("countdown", 175 <= json.loads(s.http(request("/api/status"))[1])["pend"] <= 180)

    s.at(182_000)
    s.m.call("web_poll")
    check("not confirmed: back to VLAN 1", cfg()["mv"] == 1 and cfg()["on"] == 0 and not a.reg[0x07A8] & 1, cfg())
    check("and asks DHCP again", asked == ["stop", "start"] * 2, asked)

    post("/api/vlan", "on=1&" + table + "&m=10")
    check("confirmed", post("/api/confirm") == "ok")
    s.m.call("config_load")
    check("kept", cfg()["mv"] == 10)
    for chip in (a, b):
        chip.reg = {k: v for k, v in chip.reg.items() if 0x1352 <= k <= 0x135C}
        chip.vlan.clear()
    s.m.call("sw_init")
    check("in VLAN 10 again after a restart", cpu_vlans() == [10] and cpu_pvid() == 1, cpu_vlans())

    r = post("/api/vlan", "on=1&v=1:0:0,10:3ff:3ff&p=10,10,10,10,10,10,10,10,10,10&m=10")
    check("VLAN 1 may be empty when management is elsewhere", r.startswith("applied: confirm within 60"), r)
    post("/api/revert")
    s.m.call("web_poll")
    check("VLAN of the management cannot be removed", "management VLAN" in post("/api/vlan", "on=1&v=1:3ff:3ff&p=1,1,1,1,1,1,1,1,1,1"))

    post("/api/vlan", "on=1&" + table + "&m=1")
    check("moved back from the page", cpu_vlans() == [1] and cpu_pvid() == 0, (cpu_vlans(), cpu_pvid()))
    post("/api/confirm")
    post("/api/vlan", "on=1&" + table + "&m=10")
    post("/api/confirm")
    check("vlan off on the console: management everywhere again",
          command(s, "vlan off").startswith("ok") and cpu_vlans() == [1] and not a.reg[0x07A8] & 1, (cpu_vlans(), a.reg[0x07A8]))

    # a trial that finds no DHCP server restarts without forcing the fixed address
    kept = []
    s.m.io_write[0x40001047] = lambda v: kept.append(v)
    for name in ("WCHNET_MainTask", "WCHNET_QueryGlobalInt"):
        s.m.stub(name, lambda m, *x: 0)
    s.m.write(s.m.addr("cfg") + 8, b"\x01")          # dhcp on
    s.m.write(s.m.addr("net") + 18, b"\0")           # no address
    for pending, want, name in ((1, [], "on trial: just restart, which undoes it"), (0, [0x5A], "otherwise: fixed address")):
        kept.clear()
        s.log = ""
        s.m.write(s.m.addr("confirm_by"), u32(10_000_000 if pending else 0))
        s.at(400_000)
        s.m.write(s.m.addr("dhcp_since"), u32(300_000))
        s.m.call("net_poll")
        check(name, kept == want and "<reboot>" in s.log, (kept, s.log))


def test_address_conflict():
    s = Sim()
    s.m.stub("WCHNET_MainTask", lambda m, *x: 0)
    s.m.stub("WCHNET_QueryGlobalInt", lambda m, *x: 1)
    s.m.stub("WCHNET_GetGlobalInt", lambda m, *x: 2)          # IP conflict only
    up = s.m.addr("net") + 18                                 # after mac, ip, mask, gw
    for value, expected, name in ((0, False, "not reported while there is no address"), (1, True, "reported with an address")):
        s.log = ""
        s.m.write(up, bytes([value]))
        s.m.call("net_poll")
        check("address conflict " + name, ("address conflict" in s.log) == expected, s.log)


def test_factory_layout():
    uplink, layout = Sim().factory
    check("factory port map: numbered as on the case", layout == bytes.fromhex("12111004030201001413"), layout.hex())
    check("factory uplink is the one next to port 1", uplink == 10 and layout[uplink - 1] == 0x13, uplink)
    s = Sim()
    names = [s.m.cstr(s.m.addr("cfg") + 62 + 20 * i) for i in (7, 8, 9)]     # after user[16]
    check("uplink names follow the case", names == ["Port 8", "Uplink 1", "Uplink 2"], names)


def test_old_settings():
    """settings saved before the switch had a name must still load"""
    s = Sim()
    cfg = s.m.addr("cfg")
    now = s.m.read(cfg, int.from_bytes(s.m.read(cfg + 4, 2), "little"))
    at = now.index(b"GPS208\0")
    size = (at + 3) & ~3
    old = bytearray(now[:at] + bytes(size - at))
    old[4:6] = u16(size)
    old[32] = 5                                              # an uplink of our own
    s.m.flash[0x3E000:0x3E800] = b"\xff" * 0x800
    s.m.flash[0x3E000:0x3E000 + size + 4] = bytes(old) + u32(zlib.crc32(bytes(old)))
    s.m.call("config_load")
    check("settings of an older version: kept", s.m.read(cfg + 32, 1)[0] == 5, s.m.read(cfg + 32, 1))
    check("and the name is the default", s.m.cstr(cfg + at) == "GPS208", s.m.cstr(cfg + at))


def test_renumbering():
    """settings saved with the ports numbered from the other end follow their sockets"""
    s = Sim()
    cfg = s.m.addr("cfg")
    now = s.m.read(cfg, int.from_bytes(s.m.read(cfg + 4, 2), "little"))
    size = (now.index(b"GPS208\0") + 3) & ~3              # a copy of 0.7.0
    old = bytearray(now[:size])
    old[4:6] = u16(size)
    old[32] = 9                                            # uplink: Uplink 2
    old[34:36] = u16(1 << 0)                               # port 1 off
    old[36:46] = bytes.fromhex("00010203041011121314")
    for i in range(10):
        name = b"Cancello" if i == 1 else (f"Port {i + 1}" if i < 8 else f"Uplink {10 - i}").encode()
        old[62 + 20 * i:82 + 20 * i] = name.ljust(20, b"\0")
    vlan = 262                                             # user[16], name[10][20]
    old[vlan + 2:vlan + 6] = u16(0x103) + u16(0x003)       # VLAN 1: ports 1, 2 and Uplink 2
    s.m.flash[0x3E000:0x3E800] = b"\xff" * 0x800
    s.m.flash[0x3E000:0x3E000 + size + 4] = bytes(old) + u32(zlib.crc32(bytes(old)))
    s.m.call("config_load")

    def now_is():
        d = s.m.read(cfg, 280)
        names = [d[62 + 20 * i:82 + 20 * i].split(b"\0")[0].decode() for i in range(10)]
        return d[36:46].hex(), d[32], int.from_bytes(d[34:36], "little"), names, d[vlan + 2:vlan + 6]

    mapped, uplink, off, names, members = now_is()
    check("old layout: map turned round", mapped == "12111004030201001413", mapped)
    check("the uplink is the same socket", uplink == 10, uplink)
    check("port 1 off is now port 8 off", off == 1 << 7, hex(off))
    check("a given name follows its socket", names[6] == "Cancello", names)
    check("default names follow the numbers", [names[0], names[7], names[8], names[9]] == ["Port 1", "Port 8", "Uplink 1", "Uplink 2"], names)
    check("VLAN members follow their sockets", members == u16(1 << 7 | 1 << 6 | 1 << 9) + u16(1 << 7 | 1 << 6), members.hex())
    s.m.call("config_save")
    s.m.call("config_load")
    check("turned only once", now_is()[:4] == (mapped, uplink, off, names), now_is()[:4])


def test_late_switch():
    """a switch chip that is still starting at boot is found later"""
    s = Sim()
    sw = Switch(s)
    ready, found = [False], set()

    def probe(m, c, *a):
        if ready[0]:
            found.add(c)
            return 0x6367
        return 0xFFFFFFFF

    s.m.stub("smi_probe", probe)
    s.m.stub("smi_present", lambda m, c, *a: int(c in found))
    s.at(1000)
    s.m.call("sw_init")
    check("late switch chips: reported missing at boot", s.log.count("no answer") == 2 and not found, s.log)
    ready[0] = True
    s.at(4000)
    s.m.call("sw_poll")
    check("late switch chips: found afterwards", found == {0, 1} and s.log.count("chip id 6367") == 2, s.log)


def test_boot(s):
    print("boot and console")
    try:
        s.m.call("Boot_Reset", limit=3_000_000)
    except Fault as e:
        check("reaches the main loop without faults", "runaway" in str(e), e)
    check("banner and password prompt", "GPS208 firmware" in s.log and s.log.endswith("password: "), s.log)
    check("network library accepts the configuration", "init error" not in s.log, s.log)
    check("silent switch chips are reported", s.log.count("no answer") == 2, s.log)

    login(s)
    check("console: status", "port 10" in console(s, "status"), s.log)
    check("console: help", "defaults" in console(s, "help"), s.log)
    check("console: fixed address", "ok" in console(s, "ip 10.0.0.5") and "saved" in console(s, "save"), s.log)
    s.m.call("config_load")
    cfg = s.m.read(s.m.addr("cfg"), 16)
    check("console: address kept in flash", bytes([10, 0, 0, 5]) in cfg, cfg.hex())


# ---- a UniFi controller, as far as the inform protocol goes ----
def cbc(key, iv, data, enc):
    c = Cipher(algorithms.AES(key), modes.CBC(iv))
    o = c.encryptor() if enc else c.decryptor()
    return o.update(data) + o.finalize()


def open_inform(raw, key):
    head, _, frame = raw.partition(b"\r\n\r\n")
    length = int([l for l in head.split(b"\r\n") if l.lower().startswith(b"content-length:")][0].split(b":")[1])
    assert len(frame) == length, (len(frame), length)
    flags = frame[15]
    iv, payload = frame[16:32], frame[40:]
    assert frame[:4] == b"TNBU" and frame[8:14] == MAC and int.from_bytes(frame[36:40], "big") == len(payload)
    if flags & 8:
        plain = AESGCM(key).decrypt(iv, payload, frame[:40])
    else:
        plain = cbc(key, iv, payload, False)
        plain = plain[:-plain[-1]]
    return head, flags, json.loads(plain)


def reply(obj, key, gcm):
    data = json.dumps(obj).encode()
    iv = bytes(range(16))
    if not gcm:
        pad = 16 - len(data) % 16
        data += bytes([pad]) * pad
    size = len(data) + (16 if gcm else 0)
    frame = b"TNBU" + u32(0) + MAC + bytes([0, 9 if gcm else 1]) + iv + (1).to_bytes(4, "big") + size.to_bytes(4, "big")
    body = AESGCM(key).encrypt(iv, data, frame) if gcm else cbc(key, iv, data, True)
    frame += body
    return b"HTTP/1.1 200 OK\r\nContent-Type: application/x-binary\r\nContent-Length: %d\r\n\r\n" % len(frame) + frame


class Controller:
    def __init__(self, s):
        self.s, self.ms = s, 20000

    def inform(self):
        """advance time until the device sends a whole inform, return the request"""
        s = self.s
        s.connects.clear()
        for _ in range(400):
            self.ms += 1000
            s.at(self.ms)
            s.m.call("unifi_poll")
            if s.connects:
                break
        assert s.connects, "no connection attempt:\n" + s.log[-600:]
        s.m.call("unifi_tcp_event", 3, 8)       # connected
        for _ in range(100):
            s.m.call("unifi_poll")
        return bytes(s.sent[3])

    def answer(self, data):
        p = 0x20008000
        for k in range(0, len(data), 536):
            part = data[k:k + 536]
            self.s.m.write(p, part)
            self.s.m.call("unifi_tcp_data", p, len(part), limit=400_000_000)


def test_unifi(s):
    print("UniFi")
    s.owner()
    sw = Switch(s)
    s.set_ports()
    s.at(20000)
    s.poe_reply("0.0,0.0,0.0,0.0,3.2,0.0,15.4,0.0,53.7,ff", 20000)
    c = Controller(s)
    raw = c.inform()
    head, flags, doc = open_inform(raw, DEFAULT_KEY)
    check("first inform: default key, CBC", flags == 1 and b"POST /inform" in head, head)
    check("announces US8P150 with 10 ports", doc["model"] == "US8P150" and len(doc["port_table"]) == 10, doc.get("model"))
    got = [(p["port_idx"], p["name"], p["port_poe"]) for p in doc["port_table"]]
    check("ports numbered for UniFi as on the case",
          got == [(i + 1, f"Port {i + 1}", True) for i in range(8)] + [(9, "Uplink 1", False), (10, "Uplink 2", False)], got)
    p2 = doc["port_table"][1]
    check("PoE fields", p2["poe_power"] == "15.40" and p2["poe_voltage"] == "53.70" and p2["poe_current"] == "286.77", p2)
    check("unadopted", doc["default"] is True and doc["cfgversion"] == "?", doc["cfgversion"])
    print(f"        inform is {len(raw)} bytes")

    key = bytes.fromhex("00112233445566778899aabbccddeeff")
    mgmt = f"authkey={key.hex()}\nuse_aes_gcm=true\ncfgversion=aaaa\n"
    c.answer(reply({"_type": "setparam", "mgmt_cfg": mgmt, "server_time_in_utc": "1800000000000"}, DEFAULT_KEY, False))
    head, flags, doc = open_inform(c.inform(), key)
    check("adopted: new key, GCM", flags == 9 and doc["default"] is False, (flags, doc["default"]))

    cfg = "switch.port.3.status=disabled\nswitch.port.4.poe=off\nswitch.port.5.name=Telecamera\nswitch.port.1.pvid=1\n"
    s.port_writes.clear()
    s.poe_tx = ""
    base = s.m.addr("ports")
    s.m.write(base + 48 * 2 + 2, b"\x01")
    c.answer(reply({"_type": "setparam", "mgmt_cfg": "cfgversion=bbbb\n", "system_cfg": cfg}, key, True))
    check("disables port 3", (3, 0) in s.port_writes, s.port_writes)
    mask = s.m.load(s.m.addr("poe") + 18, 1)
    sent = s.poe_tx.split()
    check("turns PoE off on ports 3 and 4", sent and int(sent[-1][6:], 16) == 0xCF, s.poe_tx)
    head, flags, doc = open_inform(c.inform(), key)
    check("reports the new cfgversion", doc["cfgversion"] == "bbbb", doc["cfgversion"])
    check("reports the port name", doc["port_table"][4]["name"] == "Telecamera", doc["port_table"][4]["name"])
    name = json.loads(s.http(request("/api/status"))[1])["ports"][4]["name"]
    check("the name shows on the switch page too", name == "Telecamera", name)

    s.poe_tx = ""
    c.answer(reply({"_type": "cmd", "cmd": "power-cycle", "port": 2}, key, True))
    check("power-cycle command", s.poe_tx.startswith("write:"), s.poe_tx)

    # off asked for while that cycle is still running: it must not come back on
    s.poe_reply("0.0,0.0,0.0,0.0,3.2,0.0,0.0,0.0,53.7,bf", c.ms)    # port 2 is off for now
    c.inform()
    c.answer(reply({"_type": "setparam", "mgmt_cfg": "cfgversion=b2b2\n", "system_cfg": "switch.port.2.poe=shutdown\n"}, key, True))
    s.at(c.ms + 10000)
    s.m.call("poe_poll")
    last = int([w for w in s.poe_tx.split() if w.startswith("write:")][-1][6:], 16)
    check("off during a power cycle stays off", not last & 0x40, s.poe_tx)

    a, b = sw.chips
    check("offers LACP and loop protection", doc["switch_caps"] == {"feature_caps": 0x102000, "max_aggregate_sessions": 2, "vlan_caps": 7}, doc.get("switch_caps"))
    c.inform()
    cfg = "switch.jumboframes=enabled\n" + "".join(f"switch.port.{i}.opmode=aggregate\nswitch.port.{i}.lag=1\n" for i in (1, 2))
    cfg += "switch.port.3.opmode=switch\nswitch.port.3.flowctrl=disabled\nswitch.port.3.keepalive=enabled\n"
    cfg += "".join(f"switch.port.{i}.opmode=aggregate\nswitch.port.{i}.lag=2\n" for i in (9, 10))
    a.ocp[2, 0xA408] = 0x0DE1
    s.log = ""
    c.answer(reply({"_type": "setparam", "mgmt_cfg": "cfgversion=cccc\n", "system_cfg": cfg}, key, True))
    check("jumbo frames from the controller", a.reg[0x088C] & 0x3FFF == 9216, a.reg.get(0x088C))
    check("flow control from the controller", not a.ocp[2, 0xA408] & 0x0C00, hex(a.ocp[2, 0xA408]))
    check("loop protection from the controller", a.reg[0x18E0] & 1, a.reg.get(0x18E0))
    check("LACP group from the controller", a.reg[0x121A] & 1 and a.reg[0x0802] & 0x0180 == 0x0080, (a.reg.get(0x121A), a.reg.get(0x0802)))
    check("a group of uplinks is said to be impossible", "NOT applied" in s.log, s.log[-300:])
    head, flags, doc = open_inform(c.inform(), key)
    modes = [p["op_mode"] for p in doc["port_table"]]
    check("reports the group it made, not the other", modes == ["aggregate"] * 2 + ["switch"] * 8, modes)
    cfg = "".join(f"switch.port.{i}.opmode=switch\n" for i in range(1, 11)) + "switch.jumboframes=disabled\n"
    c.answer(reply({"_type": "setparam", "mgmt_cfg": "cfgversion=dddd\n", "system_cfg": cfg}, key, True))
    check("group removed by the controller", not a.reg[0x121A] & 1 and a.reg[0x088C] & 0x3FFF == 1536, (a.reg.get(0x121A), a.reg.get(0x088C)))
    head, flags, doc = open_inform(c.inform(), key)
    check("and no longer reported", all(p["op_mode"] == "switch" for p in doc["port_table"]))

    def vlans(*lines):
        c.answer(reply({"_type": "setparam", "mgmt_cfg": "cfgversion=v%d\n" % c.ms, "system_cfg": "".join(x + "\n" for x in lines)}, key, True))
        c.inform()
        return json.loads(s.http(request("/api/cfg"))[1])

    # port 4 on VLAN 10, which the uplink (port 9) carries tagged
    net = ["switch.vlan.1.id=1", "switch.vlan.1.mode=untagged", "switch.vlan.1.port.4.mode=exclude",
           "switch.vlan.2.id=10", "switch.vlan.2.mode=exclude", "switch.vlan.2.port.4.mode=untagged",
           "switch.vlan.2.port.9.mode=tagged", "switch.port.4.pvid=10"]
    c.inform()
    got = vlans(*net)
    ten = [v for v in got["vlan"] if v["id"] == 10]
    check("VLANs from the controller", got["on"] == 1 and got["pvid"][3] == 10 and ten and ten[0]["m"] == 0x108 and ten[0]["u"] == 0x08, got)
    check("and written to the chips", a.reg[0x07A8] & 1 and 10 in a.vlan, list(a.vlan))
    s.log = ""
    got = vlans(*net, "switch.port.9.pvid=10")
    check("a change that cuts off management is refused", got["pvid"][8] == 1 and "cut off" in s.log, (got["pvid"], s.log[-200:]))
    got = vlans("switch.vlan.1.id=1", "switch.vlan.1.mode=untagged")
    check("a single network turns VLANs off", got["on"] == 0 and not a.reg[0x07A8] & 1, got)

    # fixed speed and address
    def status():
        return json.loads(s.http(request("/api/status"))[1])

    vlans("switch.port.5.autoneg=disabled", "switch.port.5.speed=100", "switch.port.5.duplex=enabled",
          "switch.port.9.autoneg=disabled", "switch.port.9.speed=100")
    got = [p["spd"] for p in status()["ports"]]
    check("fixed speed from the controller, not on the uplink", got[4] == 2 and got[8] == 0, got)
    vlans("switch.port.5.name=Port 5")
    check("automatic again", status()["ports"][4]["spd"] == 0)

    def address(*lines):
        s.log = ""
        vlans(*lines)
        for ms in (c.ms + 1000, c.ms + 5000):
            s.at(ms)
            s.m.call("unifi_poll")
        return status()["c"]

    fixed = ("netconf.1.ip=192.168.1.60", "netconf.1.netmask=255.255.255.0", "route.1.gateway=192.168.1.1", "dhcpc.status=enabled")
    got = address(*fixed)
    check("fixed address from the controller", got["dhcp"] == 0 and got["ip"] == "192.168.1.60" and got["gw"] == "192.168.1.1", got)
    check("and the management chip restarts to take it", "<reboot>" in s.log, s.log[-300:])
    address(*fixed)
    check("the same address again does not restart", "<reboot>" not in s.log, s.log[-300:])
    got = address("netconf.1.ip=192.168.1.70", "netconf.1.netmask=255.255.255.0", "route.1.gateway=10.0.0.1")
    check("an address that makes no sense is refused", got["ip"] == "192.168.1.60" and "NOT applied" in s.log, (got, s.log[-300:]))
    got = address("netconf.1.ip=0.0.0.0", "dhcpc.1.status=enabled")
    check("back to DHCP", got["dhcp"] == 1 and "<reboot>" in s.log, (got, s.log[-300:]))

    address("resolv.host.1.name=Sala Rack", "netconf.1.ip=0.0.0.0", "dhcpc.1.status=enabled")
    check("the controller's name becomes the switch's", status()["host"] == "Sala-Rack", status()["host"])
    seen = open_inform(c.inform(), key)[2]
    check("and is what the switch calls itself to UniFi", seen["hostname"] == "Sala-Rack", seen.get("hostname"))
    c.answer(reply({"_type": "noop", "interval": 1}, key, True))

    c.inform()
    bad = bytearray(reply({"_type": "setparam", "system_cfg": "switch.port.1.status=disabled\n"}, key, True))
    bad[-1] ^= 1
    s.port_writes.clear()
    c.answer(bytes(bad))
    check("tampered reply ignored", not s.port_writes, s.port_writes)

    # the longest inform: huge counters, long names, every PoE port powered
    for i in range(10):
        rec = bytes([1, 1, 1, 0]) + u16(1000) + b"\0\0" + u64(2**63 + i) * 4 + u32(2**32 - 1) * 2
        s.m.write(base + 48 * i, rec)
    s.poe_reply("30.0,30.0,30.0,30.0,30.0,30.0,30.0,30.0,54.0,ff", c.ms)
    cfg = "".join(f"switch.port.{i}.name=Nome-molto-lungo-{i:02}\n" for i in range(1, 11))
    cfg += "".join(f"switch.port.{i}.opmode=aggregate\nswitch.port.{i}.lag={(i + 3) // 4}\n" for i in range(1, 9))
    c.answer(reply({"_type": "setparam", "mgmt_cfg": "cfgversion=" + "f" * 32 + "\n", "system_cfg": cfg}, key, True))
    c.ms = 4_000_000_000
    s.log = ""
    try:
        raw = c.inform()
        head, flags, doc = open_inform(raw, key)
        check(f"longest inform fits ({len(raw)} of 6144 bytes)", len(doc["port_table"]) == 10, raw[:100])
    except AssertionError as e:
        check("longest inform fits", False, s.log[-300:])

    # a reboot keeps the adoption
    s.m.call("unifi_start")
    head, flags, doc = open_inform(c.inform(), key)
    check("still adopted after restart", doc["default"] is False and flags == 9, (doc["default"], flags))

    login(s)
    console(s, "defaults")
    s.m.call("unifi_start")
    head, flags, doc = open_inform(c.inform(), DEFAULT_KEY)
    check("factory settings also forget the controller", doc["default"] is True and flags == 1, (doc["default"], flags))


if __name__ == "__main__":
    for t in (test_boot, test_poe, test_web, test_password, test_access, test_mgmt, test_features, test_more, test_serial, test_update, test_unifi):
        sim = Sim()
        if t is test_web:
            sim.at(1000)
            sim.poe_reply("0.0,0.0,0.0,0.0,3.2,0.0,15.4,0.0,53.7,ff", 4000)
        try:
            t(sim)
        except Exception as e:  # show where it stopped, then go on
            check(t.__name__ + " ran to the end", False, f"{type(e).__name__}: {e}\n{sim.log[-500:]}")
        print(f"        deepest stack use {0x20008000 - sim.m.min_sp} bytes, {sim.m.steps} instructions")
    test_address_conflict()
    test_factory_layout()
    test_old_settings()
    test_renumbering()
    test_late_switch()
    print("FAILED: " + ", ".join(failures) if failures else "all checks passed")
    sys.exit(1 if failures else 0)
