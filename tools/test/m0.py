"""A small ARMv6-M (Cortex-M0) interpreter, enough to run functions of the firmware.

Peripherals read as zero and ignore writes unless hooked. Unaligned accesses
fault, as they do on the chip.
"""
import struct
from elftools.elf.elffile import ELFFile

RETURN = 0xFFFFFFF0
M = 0xFFFFFFFF


class Fault(Exception):
    pass


class Machine:
    def __init__(self, elf_path):
        self.flash = bytearray(b"\xff" * 0x41000)      # code, data flash, info flash
        self.flash[0x40608:0x4060E] = bytes.fromhex("cae94e a71454".replace(" ", ""))
        self.ram = bytearray(0x9000)      # the last 4 KB: scratch for the tests
        self.symbols = {}
        self.stubs = {}
        self.io_read = {}
        self.io_write = {}
        with open(elf_path, "rb") as f:
            elf = ELFFile(f)
            for seg in elf.iter_segments():
                if seg["p_type"] != "PT_LOAD" or not seg["p_filesz"]:
                    continue
                data, va, pa = seg.data(), seg["p_vaddr"], seg["p_paddr"]
                if pa < 0x40000:
                    self.flash[pa:pa + len(data)] = data
                if va >= 0x20000000:
                    self.ram[va - 0x20000000:va - 0x20000000 + len(data)] = data
            for s in elf.get_section_by_name(".symtab").iter_symbols():
                if s.name and s["st_info"]["type"] in ("STT_FUNC", "STT_OBJECT"):
                    v = s["st_value"]
                    if s["st_info"]["type"] == "STT_FUNC":
                        v &= ~1     # Thumb bit
                    self.symbols.setdefault(s.name, (v, s["st_size"]))
        self.r = [0] * 16
        self.n = self.z = self.c = self.v = 0
        self.ipsr = 0       # set it to run a handler as that exception
        self.min_sp = 0x20008000
        self.steps = 0

    def addr(self, name):
        return self.symbols[name][0]

    def stub(self, name, fn):
        self.stubs[self.addr(name)] = fn

    # ---- memory ----
    def _region(self, a, size):
        if a + size <= 0x41000:
            return self.flash, a
        if 0x20000000 <= a and a + size <= 0x20009000:
            return self.ram, a - 0x20000000
        if a >= 0x40000000:
            return None, a
        raise Fault(f"access to {a:#010x} at pc {self.r[15]:#x}")

    def load(self, a, size):
        if a & (size - 1):
            raise Fault(f"unaligned read {a:#x} size {size} at pc {self.r[15]:#x}")
        m, o = self._region(a, size)
        if m is None:
            return self.io_read.get(a, lambda: 0)()
        return int.from_bytes(m[o:o + size], "little")

    def store(self, a, size, v):
        if a & (size - 1):
            raise Fault(f"unaligned write {a:#x} size {size} at pc {self.r[15]:#x}")
        m, o = self._region(a, size)
        if m is None:
            f = self.io_write.get(a)
            if f:
                f(v)
            return
        if m is self.flash:
            raise Fault(f"direct write to flash {a:#x} at pc {self.r[15]:#x}")
        m[o:o + size] = (v & ((1 << (8 * size)) - 1)).to_bytes(size, "little")

    def read(self, a, n):
        m, o = self._region(a, n)
        return bytes(m[o:o + n])

    def write(self, a, data):
        m, o = self._region(a, len(data))
        m[o:o + len(data)] = data

    def cstr(self, a):
        out = bytearray()
        while self.load(a, 1):
            out.append(self.load(a, 1))
            a += 1
        return out.decode("latin1")

    # ---- calls ----
    def call(self, name, *args, limit=200_000_000):
        r = self.r
        sp = 0x20008000 - 64
        for i, a in enumerate(args[4:]):
            self.store(sp + 4 * i, 4, a & M)
        for i, a in enumerate(args[:4]):
            r[i] = a & M
        r[13], r[14] = sp, RETURN | 1
        r[15] = self.addr(name) if isinstance(name, str) else name
        end = self.steps + limit
        while r[15] != RETURN:
            pc = r[15]
            if pc in self.stubs:
                res = self.stubs[pc](self, r[0], r[1], r[2], r[3])
                if res is not None:
                    r[0] = res & M
                r[15] = r[14] & ~1
                continue
            self.step()
            if self.steps > end:
                raise Fault(f"runaway, pc {r[15]:#x}")
        return r[0]

    # ---- execution ----
    def _add(self, a, b, carry=0, flags=True):
        s = a + b + carry
        res = s & M
        if flags:
            self.n, self.z, self.c = res >> 31, int(res == 0), int(s > M)
            self.v = ((~(a ^ b) & (a ^ res)) >> 31) & 1
        return res

    def _nz(self, v):
        self.n, self.z = (v >> 31) & 1, int(v & M == 0)
        return v & M

    def _shift(self, kind, v, n):
        if n == 0:
            return v
        if kind == 0:       # LSL
            self.c = (v >> (32 - n)) & 1 if n <= 32 else 0
            return (v << n) & M if n < 32 else 0
        if kind == 1:       # LSR
            self.c = (v >> (n - 1)) & 1 if n <= 32 else 0
            return v >> n if n < 32 else 0
        if kind == 2:       # ASR
            n = min(n, 32)
            sv = v - (1 << 32) if v >> 31 else v
            self.c = (sv >> (n - 1)) & 1
            return (sv >> n) & M
        n &= 31             # ROR
        res = ((v >> n) | (v << (32 - n))) & M if n else v
        self.c = res >> 31
        return res

    def _cond(self, c):
        n, z, cy, v = self.n, self.z, self.c, self.v
        base = [z, cy, n, v, cy and not z, n == v, (not z) and n == v][c >> 1]
        return bool(base) != bool(c & 1)

    def step(self):
        r = self.r
        pc = r[15]
        if pc < 0x40000:
            op = self.flash[pc] | (self.flash[pc + 1] << 8)
        elif 0x20000000 <= pc < 0x20008000:     # code copied to RAM
            op = self.ram[pc - 0x20000000] | (self.ram[pc - 0x1FFFFFFF] << 8)
        else:
            raise Fault(f"execution at {pc:#x}")
        r[15] = pc + 2
        self.steps += 1
        rd, rn, rm = op & 7, (op >> 3) & 7, (op >> 6) & 7
        top = op >> 11
        if top < 3:                                     # shift by immediate
            n = (op >> 6) & 31
            if top and n == 0:
                n = 32
            r[rd] = self._nz(self._shift(top, r[rn], n))
        elif top == 3:                                  # add/sub 3 operand
            b = rm if op & 0x400 else r[rm]
            if op & 0x200:
                r[rd] = self._add(r[rn], ~b & M, 1)
            else:
                r[rd] = self._add(r[rn], b)
        elif top < 8:                                   # mov/cmp/add/sub imm8
            d, imm = (op >> 8) & 7, op & 255
            k = top - 4
            if k == 0:
                r[d] = self._nz(imm)
            elif k == 1:
                self._add(r[d], ~imm & M, 1)
            elif k == 2:
                r[d] = self._add(r[d], imm)
            else:
                r[d] = self._add(r[d], ~imm & M, 1)
        elif (op >> 10) == 0x10:                        # data processing
            f = (op >> 6) & 15
            a, b = r[rd], r[rn]
            if f == 0: r[rd] = self._nz(a & b)
            elif f == 1: r[rd] = self._nz(a ^ b)
            elif f in (2, 3, 4, 7):
                kind = {2: 0, 3: 1, 4: 2, 7: 3}[f]
                r[rd] = self._nz(self._shift(kind, a, b & 255))
            elif f == 5: r[rd] = self._add(a, b, self.c)
            elif f == 6: r[rd] = self._add(a, ~b & M, self.c)
            elif f == 8: self._nz(a & b)
            elif f == 9: r[rd] = self._add(0, ~b & M, 1)
            elif f == 10: self._add(a, ~b & M, 1)
            elif f == 11: self._add(a, b)
            elif f == 12: r[rd] = self._nz(a | b)
            elif f == 13: r[rd] = self._nz((a * b) & M)
            elif f == 14: r[rd] = self._nz(a & ~b & M)
            else: r[rd] = self._nz(~b & M)
        elif (op >> 10) == 0x11:                        # high registers, bx
            f = (op >> 8) & 3
            d = (op & 7) | ((op >> 4) & 8)
            s = (op >> 3) & 15
            sv = (pc + 4) if s == 15 else r[s]
            dv = (pc + 4) if d == 15 else r[d]
            if f == 0:
                res = (dv + sv) & M
                r[d] = res & ~1 if d == 15 else res
            elif f == 1:
                self._add(dv, ~sv & M, 1)
            elif f == 2:
                r[d] = sv & ~1 if d == 15 else sv
            else:
                if op & 0x80:
                    r[14] = (pc + 2) | 1
                r[15] = sv & ~1
        elif top == 9:                                  # ldr literal
            r[(op >> 8) & 7] = self.load(((pc + 4) & ~3) + (op & 255) * 4, 4)
        elif (op >> 12) == 5:                           # load/store register
            a = (r[rn] + r[rm]) & M
            f = (op >> 9) & 7
            if f == 0: self.store(a, 4, r[rd])
            elif f == 1: self.store(a, 2, r[rd])
            elif f == 2: self.store(a, 1, r[rd])
            elif f == 3:
                v = self.load(a, 1)
                r[rd] = (v - 256 if v & 0x80 else v) & M
            elif f == 4: r[rd] = self.load(a, 4)
            elif f == 5: r[rd] = self.load(a, 2)
            elif f == 6: r[rd] = self.load(a, 1)
            else:
                v = self.load(a, 2)
                r[rd] = (v - 65536 if v & 0x8000 else v) & M
        elif (op >> 13) == 3 or (op >> 12) == 8:        # load/store imm5
            imm = (op >> 6) & 31
            if (op >> 12) == 8:
                size = 2
            else:
                size = 1 if op & 0x1000 else 4
            a = (r[rn] + imm * size) & M
            if op & 0x800:
                r[rd] = self.load(a, size)
            else:
                self.store(a, size, r[rd])
        elif (op >> 12) == 9:                           # sp relative
            d, a = (op >> 8) & 7, r[13] + (op & 255) * 4
            if op & 0x800:
                r[d] = self.load(a, 4)
            else:
                self.store(a, 4, r[d])
        elif (op >> 12) == 10:                          # adr / add sp
            base = r[13] if op & 0x800 else (pc + 4) & ~3
            r[(op >> 8) & 7] = (base + (op & 255) * 4) & M
        elif (op >> 12) == 11:
            self._misc(op)
        elif (op >> 12) == 12:                          # stm / ldm
            b = (op >> 8) & 7
            regs = [i for i in range(8) if op & (1 << i)]
            a = r[b]
            for i in regs:
                if op & 0x800:
                    r[i] = self.load(a, 4)
                else:
                    self.store(a, 4, r[i])
                a += 4
            if not (op & 0x800 and b in regs):
                r[b] = a & M
        elif (op >> 12) == 13:                          # conditional branch
            c = (op >> 8) & 15
            if c >= 14:
                raise Fault(f"svc/udf at {pc:#x}")
            if self._cond(c):
                off = op & 255
                off -= 256 if off & 0x80 else 0
                r[15] = pc + 4 + off * 2
        elif top == 28:                                 # branch
            off = op & 0x7FF
            off -= 0x800 if off & 0x400 else 0
            r[15] = pc + 4 + off * 2
        else:                                           # 32 bit
            op2 = self.flash[pc + 2] | (self.flash[pc + 3] << 8)
            r[15] = pc + 4
            if (op & 0xF800) == 0xF000 and (op2 & 0xD000) == 0xD000:    # bl
                s = (op >> 10) & 1
                i1 = 1 - (((op2 >> 13) & 1) ^ s)
                i2 = 1 - (((op2 >> 11) & 1) ^ s)
                off = (s << 24) | (i1 << 23) | (i2 << 22) | ((op & 0x3FF) << 12) | ((op2 & 0x7FF) << 1)
                off -= (1 << 25) if s else 0
                r[14] = (pc + 4) | 1
                r[15] = (pc + 4 + off) & M
            elif (op & 0xFFF0) == 0xF380:                               # msr
                if op2 & 0xFF == 8:                                     # MSP
                    r[13] = r[op & 15]
            elif (op & 0xFFF0) == 0xF3B0:                               # barriers
                pass
            elif op == 0xF3EF:                                          # mrs
                r[(op2 >> 8) & 15] = self.ipsr if op2 & 0xFF == 5 else 0
            else:
                raise Fault(f"unknown instruction {op:04x} {op2:04x} at {pc:#x}")

    def _misc(self, op):
        r = self.r
        rd, rn = op & 7, (op >> 3) & 7
        h = (op >> 8) & 15
        if h == 0:                                      # add/sub sp
            imm = (op & 127) * 4
            r[13] += -imm if op & 0x80 else imm
        elif h == 2:                                    # extend
            f, v = (op >> 6) & 3, r[rn]
            if f == 0: r[rd] = ((v & 0xFFFF) - (0x10000 if v & 0x8000 else 0)) & M
            elif f == 1: r[rd] = ((v & 0xFF) - (0x100 if v & 0x80 else 0)) & M
            elif f == 2: r[rd] = v & 0xFFFF
            else: r[rd] = v & 0xFF
        elif h in (4, 5):                               # push
            regs = [i for i in range(8) if op & (1 << i)] + ([14] if h == 5 else [])
            r[13] -= 4 * len(regs)
            self.min_sp = min(self.min_sp, r[13])
            for k, i in enumerate(regs):
                self.store(r[13] + 4 * k, 4, r[i])
        elif h in (12, 13):                             # pop
            regs = [i for i in range(8) if op & (1 << i)] + ([15] if h == 13 else [])
            for k, i in enumerate(regs):
                v = self.load(r[13] + 4 * k, 4)
                r[i] = v & ~1 if i == 15 else v
            r[13] += 4 * len(regs)
        elif h == 10:                                   # rev
            v = r[rn].to_bytes(4, "little")
            f = (op >> 6) & 3
            if f == 0: r[rd] = int.from_bytes(v, "big")
            elif f == 1: r[rd] = int.from_bytes(bytes([v[1], v[0], v[3], v[2]]), "little")
            else:
                x = (v[0] << 8) | v[1]
                r[rd] = (x - 0x10000 if x & 0x8000 else x) & M
        elif h in (6, 15):                              # cps, hints
            pass
        else:
            raise Fault(f"unknown misc {op:04x} at {r[15] - 2:#x}")


def u16(v):
    return struct.pack("<H", v)


def u32(v):
    return struct.pack("<I", v)


def u64(v):
    return struct.pack("<Q", v)
