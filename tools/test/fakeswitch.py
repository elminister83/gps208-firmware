"""Register-level stand-in for the two RTL8367S: enough of the tables, PHYs and
counters for the firmware's switch code to run for real."""

LINK, CPU = 6, 7        # where the extra ports are wired in this model


class Chip:
    def __init__(self, n):
        self.n = n
        self.reg = {}
        self.ocp = {}
        self.vlan = {}
        self.writes = []
        self.acl_rule, self.acl_act = {}, {}
        self.cable = {}             # (phy, address) -> cable test result
        self.cable_at = {}
        for p in range(5):
            self.ocp[p, 0xA400] = 0x1140
            self.ocp[p, 0xA408] = 0x0DE1
            self.ocp[p, 0xA412] = 0x0200
        self.reg[0x1352 + LINK] = 0x16              # up, full, 1000
        if n == 0:
            self.reg[0x1352 + CPU] = 0x15           # up, full, 100
        self.lut = []           # (mac bytes, vid, port)

    def set_port(self, p, speed):
        self.reg[0x1352 + p] = {0: 0, 10: 0x14, 100: 0x15, 1000: 0x16}[speed]

    def read(self, r):
        return self.reg.get(r, 0)

    def write(self, r, v):
        self.writes.append((r, v))
        self.reg[r] = v
        if r == 0x1F00:
            a = self.reg.get(0x1F02, 0)
            msb = (self.reg.get(0x1D15, 0) >> 6) & 0x3F
            ocp = (msb << 10) | (((a >> 8) & 0xF) << 6) | ((a & 0x1F) << 1)
            phy = (a >> 5) & 7
            if v == 3:
                data = self.reg.get(0x1F03, 0)
                if ocp == 0xA422 and data & 1:
                    data |= 0x8000          # the cable test is over at once
                elif ocp == 0xA436:
                    self.cable_at[phy] = data
                self.ocp[phy, ocp] = data
            elif ocp == 0xA438:
                self.reg[0x1F04] = self.cable.get((phy, self.cable_at.get(phy, 0)), 0)
            else:
                self.reg[0x1F04] = self.ocp.get((phy, ocp), 0)
            self.reg[0x1F01] = 0
        elif r == 0x06D9:
            self.acl_rule.clear()
            self.acl_act.clear()
        elif r == 0x0500:
            if v == 9:                              # write an ACL rule half
                self.acl_rule[self.reg[0x0501]] = [self.reg.get(0x0510 + i, 0) for i in range(10)]
            elif v == 10:                           # ...or its action
                self.acl_act[self.reg[0x0501]] = [self.reg.get(0x0510 + i, 0) for i in range(4)]
            elif v & 0xF == 0xB:                      # write the VLAN table
                w = [self.reg.get(0x0510 + i, 0) for i in range(3)]
                mbr = (w[0] & 0xFF) | ((w[2] & 7) << 8)
                untag = (w[0] >> 8) | ((w[2] >> 3 & 7) << 8)
                self.vlan[self.reg[0x0501]] = (mbr, untag)
            elif v & 0xF == 4:                      # next unicast entry
                i = self.reg[0x0501]
                if i < len(self.lut):
                    mac, vid, port = self.lut[i]
                    self.reg[0x0502] = 0x1000 | i
                    words = [mac[4] << 8 | mac[5], mac[2] << 8 | mac[3], mac[0] << 8 | mac[1],
                             vid | ((port >> 3) << 15), (port & 7) << 8 | 3 << 11, 0]
                    for k, x in enumerate(words):
                        self.reg[0x0520 + k] = x
                else:
                    self.reg[0x0502] = 0
        elif r == 0x1005:
            self.reg[0x1005] = 0


class Switch:
    def __init__(self, sim):
        self.chips = [Chip(0), Chip(1)]
        m = sim.m
        m.stub("smi_probe", lambda m, c, *a: 0x6367)
        m.stub("smi_present", lambda m, c, *a: 1)
        m.stub("smi_read", lambda m, c, r, *a: self.chips[c].read(r))
        m.stub("smi_write", lambda m, c, r, v, *a: self.chips[c].write(r, v) or 0)
