"""Demo of the web page served by the firmware itself, running in the
interpreter with invented traffic. Nothing here touches the hardware.

    python tools/test/serve.py      then open http://localhost:8208  (admin / admin, then choose one)
"""
import random
import socketserver
import sys
import threading
import time
import pathlib

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from fakeswitch import Switch
from test_fw import Sim
from m0 import u16, u32, u64

PORT = 8208
lock = threading.Lock()
start = time.time()

sim = Sim()
del sim.m.stubs[sim.m.addr("sw_port_enable")]       # let the real code run
sim.m.stub("fw_apply", lambda m, *a: print("<install and restart>"))
switch = Switch(sim)
UP = {0: 1000, 1: 100, 2: 1000, 4: 1000, 8: 1000}
for i, sp in UP.items():
    chip, port = {0: (0, 0), 1: (0, 1), 2: (0, 2), 4: (1, 0), 8: (0, 4)}[i]
    switch.chips[chip].set_port(port, sp)
switch.chips[0].lut = [(bytes([0x24, 0x5a, 0x4c, 1, 2, i]), 1, p) for i, p in enumerate((0, 1, 2, 4, 4, 4, 7))]
switch.chips[1].lut = [(bytes([0xb8, 0x27, 0xeb, 9, 8, 7]), 1, 0)]
total = [[0] * 6 for _ in range(10)]
for chip in switch.chips:                            # an invented cable fault
    for phy in range(5):
        for k, (code, raw) in enumerate(((0x60, 984), (0x60, 992), (0x48, 400), (0x60, 984))):
            chip.cable[phy, 0x802A + 4 * k] = code
            chip.cable[phy, 0x802C + 4 * k] = raw
# the network card is not started here: one send descriptor for LACP
sim.m.write(0x20008400, u32(0) + u32(0) + u32(0x20008500) + u32(0x20008400))
sim.m.write(sim.m.addr("DMATxDescToSet"), u32(0x20008400))
sim.m.stub("ETH_TxPktChainMode", lambda m, *a: 1)
for i in range(10):
    sim.m.store(sim.m.addr("ports") + 48 * i + 2, 1, 1)
last = time.time()


def update():
    global last
    now = time.time()
    dt, last = now - last, now
    ms = int((now - start) * 1000) + 60000
    sim.at(ms)
    base = sim.m.addr("ports")
    for i in range(10):
        up = i in UP
        if up:
            for k, rate in enumerate((2_000_000, 600_000, 1800, 700)):
                total[i][k] += int(rate * dt * random.uniform(0.4, 1.6) * (1 + i % 3))
        en = sim.m.load(base + 48 * i + 2, 1)
        rec = bytes([up and en, up, en, 0]) + u16(UP.get(i, 0) if en else 0) + u16(ms & 0xFFFF)
        rec += b"".join(u64(v) for v in total[i][:4]) + u32(0) + u32(0)
        sim.m.write(base + 48 * i, rec)
    watts = [6.2, 0.0, 12.8, 0.0, 3.9, 0.0, 0.0, 0.0]
    text = ",".join(f"{w * random.uniform(0.95, 1.05) if w else 0:.1f}" for w in reversed(watts))       # w1 is port 8
    sim.rx_fifo.clear()
    sim.poe_reply(f"{text},53.7,ff", ms)
    sim.m.call("features_poll")


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(10)
        data = b""
        try:
            while b"\r\n\r\n" not in data:
                part = self.request.recv(4096)
                if not part:
                    return
                data += part
            head, _, body = data.partition(b"\r\n\r\n")
            length = 0
            for line in head.split(b"\r\n"):
                if line.lower().startswith(b"content-length:"):
                    length = int(line.split(b":")[1])
            while len(body) < length:
                part = self.request.recv(65536)
                if not part:
                    return
                body += part
        except OSError:
            return
        request = head + b"\r\n\r\n" + body
        with lock:
            update()
            sock = 1
            sim.sent[sock] = bytearray()
            sim.m.call("web_open", sock)
            for k in range(0, len(request), 500):
                part = request[k:k + 500]
                sim.m.write(0x20008000, part)
                sim.m.call("web_input", sock, 0x20008000, len(part))
            for _ in range(3000):
                sim.m.call("web_poll")
                if sock in sim.closed:
                    break
            sim.closed.clear()
            reply = bytes(sim.sent[sock])
        self.request.sendall(reply)


class Server(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


if __name__ == "__main__":
    print(f"http://localhost:{PORT}  (admin / admin, then choose one)", flush=True)
    Server(("127.0.0.1", PORT), Handler).serve_forever()
