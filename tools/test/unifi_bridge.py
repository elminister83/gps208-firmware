"""Connects the firmware, running in the interpreter, to a real UniFi controller.
The switch chips and the PoE controller are simulated, so nothing here touches
hardware: the controller sees a US8P150 with MAC 54:14:a7:00:00:01.

    python tools/test/unifi_bridge.py <controller> [inform port]

The simulated flash (with the adoption key) is kept in local/, so the device
stays adopted between runs. Delete local/unifi-bridge.flash to start again.
"""
import json
import pathlib
import re
import socket
import sys
import time
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from fakeswitch import Switch
from test_fw import DEFAULT_KEY, Sim, cbc, command
from m0 import u16, u32, u64

SAVED = pathlib.Path(__file__).resolve().parents[2] / "local" / "unifi-bridge.flash"
UP = {0: 1000, 1: 100, 2: 1000, 4: 1000, 8: 1000}       # front port: speed
DHCP_GIVES = bytes([192, 168, 1, 50, 255, 255, 255, 0, 192, 168, 1, 1])
WATTS = [6.2, 0.0, 12.8, 0.0, 3.9, 0.0, 0.0, 0.0]


SECRET = re.compile(r"(?i)key|pass|secret|community|^users\.|sshd\.auth|token|cert")


def reboot(sim):
    """the restart of the management chip, as far as the address goes"""
    cfg = sim.m.addr("cfg")
    fixed = not sim.m.load(cfg + 8, 1)
    sim.m.write(sim.m.addr("net") + 6, sim.m.read(cfg + 10, 12) if fixed else DHCP_GIVES)


def say(text):
    print(time.strftime("%H:%M:%S ") + text, flush=True)


def main():
    host = sys.argv[1]
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8080
    address = socket.gethostbyname(host)

    sim = Sim()
    del sim.m.stubs[sim.m.addr("sw_port_enable")]       # let the real code run
    switch = Switch(sim)
    for i, speed in UP.items():
        chip, swport = {0: (0, 0), 1: (0, 1), 2: (0, 2), 4: (1, 0), 8: (0, 4)}[i]
        switch.chips[chip].set_port(swport, speed)
    for i in range(10):
        sim.m.store(sim.m.addr("ports") + 48 * i + 2, 1, 1)

    if SAVED.exists():
        # only what the firmware saved: the program is the one just built
        sim.m.flash[0x3D800:] = SAVED.read_bytes()[0x3D800:]
        sim.m.call("config_load")
        reboot(sim)
        say("simulated flash read back")
    else:
        sim.owner()
        for line in (f"unifi {address}", f"unifi port {port}", "unifi on", "save"):
            say(f"console: {line} -> {command(sim, line).strip()}")
    say(f"controller {host} = {address}:{port}")

    start = time.time()
    total = [[0] * 4 for _ in range(10)]
    last, seen_log, state, writes = start, len(sim.log), None, 0
    while True:
        now = time.time()
        dt, last = now - last, now
        ms = int((now - start) * 1000) + 60000
        sim.at(ms)

        # the PoE controller: a port switched off draws nothing
        written = re.findall(r"write:([0-9A-Fa-f]{1,2})", sim.poe_tx)
        if len(written) != writes:
            say("PoE controller told: " + " ".join(written[writes:]))
            writes = len(written)
        mask = int(written[-1], 16) if written else 0xFF       # bit 7 is port 1
        base = sim.m.addr("ports")
        enabled = []
        for i in range(10):
            en = sim.m.load(base + 48 * i + 2, 1)
            enabled.append(en)
            up = i in UP and bool(en)
            if up:
                for k, rate in enumerate((2_000_000, 600_000, 1800, 700)):
                    total[i][k] += int(rate * dt * (1 + i % 3))
            rec = bytes([up, up, en, 0]) + u16(UP[i] if up else 0) + u16(ms & 0xFFFF)
            rec += b"".join(u64(v) for v in total[i]) + u32(0) + u32(0)
            sim.m.write(base + 48 * i, rec)
        watts = [w if mask >> (7 - i) & 1 and enabled[i] else 0.0 for i, w in enumerate(WATTS)]
        sim.rx_fifo.clear()
        sim.poe_reply(",".join(f"{w:.1f}" for w in reversed(watts)) + f",53.7,{mask:02x}", ms)

        now_state = ("".join("1" if e else "0" for e in enabled), f"{mask:02X}")
        if now_state != state:
            say(f"ports enabled {now_state[0]}  PoE mask {now_state[1]}")
            state = now_state

        sim.m.call("features_poll")
        sim.connects.clear()
        sim.m.call("unifi_poll")
        if sim.connects:
            exchange(sim, address, port)
            SAVED.parent.mkdir(exist_ok=True)
            SAVED.write_bytes(bytes(sim.m.flash))

        for line in sim.log[seen_log:].splitlines():
            if line.strip() and line.strip() != "<reboot>":
                say("switch: " + line.strip())
            elif line.strip():
                say("switch: restart asked for")
                reboot(sim)
        seen_log = len(sim.log)
        time.sleep(0.5)


def exchange(sim, address, port):
    """one inform: what the firmware sends goes to the controller, and back"""
    sim.m.call("unifi_tcp_event", 3, 8)                 # connected
    size = -1
    while size != len(sim.sent[3]):
        size = len(sim.sent[3])
        sim.m.call("unifi_poll")
    request = bytes(sim.sent[3])

    reply, closed = b"", False
    try:
        with socket.create_connection((address, port), timeout=10) as s:
            s.sendall(request)
            while not complete(reply):
                part = s.recv(65536)
                if not part:
                    closed = True
                    break
                reply += part
    except OSError as e:
        say(f"inform: {e}")
        sim.m.call("unifi_tcp_event", 3, 0x40)          # timed out
        return
    say(f"inform {len(request)} bytes -> {reply.split(bytes([13]))[0].decode('latin1')}, {len(reply)} bytes")
    describe(sim, reply)
    for k in range(0, len(reply), 536):
        part = reply[k:k + 536]
        sim.m.write(0x20008000, part)
        sim.m.call("unifi_tcp_data", 0x20008000, len(part), limit=400_000_000)
    if closed:
        sim.m.call("unifi_tcp_event", 3, 0x10)          # disconnected


def describe(sim, reply):
    """what the controller asked for: type, command and port lines, never keys"""
    frame = reply.partition(b"\r\n\r\n")[2]
    if frame[:4] != b"TNBU":
        return
    flags = int.from_bytes(frame[14:16], "big")
    key = sim.m.read(sim.m.addr("uf_state") + 16, 16)
    try:
        if flags & 8:
            data = AESGCM(key).decrypt(frame[16:32], frame[40:], frame[:40])
        else:
            data = cbc(key if any(key) else DEFAULT_KEY, frame[16:32], frame[40:], False)
            data = data[:-data[-1]]
        doc = json.loads(zlib.decompress(data) if flags & 2 else data)
    except Exception as e:                              # only the log is lost
        say(f"reply not readable here: {type(e).__name__}, flags {flags}")
        return
    if doc.get("_type") == "noop":
        return
    say("reply: " + " ".join(f"{k}={doc[k]}" for k in ("_type", "cmd", "port", "port_idx") if k in doc))
    for name in ("system_cfg", "mgmt_cfg"):
        if name in doc:
            changes(name, doc[name])


def changes(name, text):
    """keep the last one in local/ and say what is new; secrets are left out"""
    lines = [l for l in text.splitlines() if not SECRET.search(l)]
    kept = SAVED.parent / f"unifi-{name}.txt"
    old = kept.read_text().splitlines() if kept.exists() else []
    new, gone = [l for l in lines if l not in old], [l for l in old if l not in lines]
    kept.write_text("\n".join(lines) + "\n")
    if not old:
        say(f"{name}: {len(lines)} lines, kept in local/{kept.name}")
        return
    if new:
        say(f"{name} new: " + "  ".join(new[:60]) + (f"  (+{len(new) - 60} more)" if len(new) > 60 else ""))
    if gone:
        say(f"{name} gone: " + "  ".join(gone[:40]))


def complete(reply):
    head, found, body = reply.partition(b"\r\n\r\n")
    if not found:
        return False
    for line in head.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"):
            return len(body) >= int(line.split(b":")[1])
    return False


if __name__ == "__main__":
    main()
