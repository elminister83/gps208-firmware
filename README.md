# GPS208 V6 custom firmware

English · [Italiano](README.it.md)

<p align="center"><img src="docs/images/gps208.png" width="447" alt="GPS208 V6: two uplink ports and eight PoE ports"></p>

Replacement firmware for the management processor (WCH CH579F) of the **GPS208 V6**
8+2 port PoE switch: local web interface, serial console and UniFi adoption, with no
vendor cloud.

> [!WARNING]
> **Experimental, but working.** Tried on a real GPS208 V6: network, web page, update
> from the browser, PoE, the switching and traffic functions, recovery after a power cut
> and adoption by a real UniFi controller. **Everything tried works.** It is one unit;
> the few points not confirmed are listed in [firmware/README.md](firmware/README.md).
> Flashing means erasing the chip, and the factory firmware is read protected: once
> erased it is **gone for good**. You do it at your own risk.

## What it does

Port traffic is switched by two Realtek RTL8367S and PoE is driven by a separate
controller, so both keep working while this program restarts.

| Area | Features |
|---|---|
| Monitoring | dashboard, watts and voltage per port, statistics, MAC table, cable test |
| Ports | names, speed, on/off, PoE on/off/cycle, total power limit |
| Switching | 8 VLANs, selectable management VLAN, LACP and static aggregation, IGMP/MLD snooping, jumbo frames, flow control, loop detection |
| Traffic | QoS, ACL rules, mirroring, port isolation, rate limit, storm control, EEE |
| Management | web interface, switch name (DHCP, UniFi), firmware update from the browser; serial console for password, network and restart |
| UniFi | adoption as a US8P150, tried on the real switch with a real controller (Network 10.6.109) |

**Language:** the whole interface (web page, serial console and serial script) is in
**English**, and so is the source code. The pinout notes are in Italian.

## The web interface

Screenshots from the demo, with simulated data.

![Dashboard: front panel, PoE power and voltage, traffic graphs](docs/images/dashboard.jpg)

![VLAN page in the dark theme](docs/images/vlan.jpg)

![System page: management network and password](docs/images/system.jpg)

## Security

The password is neither stored nor sent in clear: the flash holds a salted derived
key, the page signs every request with it, repeated requests are refused and wrong
guesses are slowed down. There is **no HTTPS** (it does not fit): someone able to
alter the traffic between you and the switch can still take over the page. Use a long
password, keep the switch on a management VLAN and never expose it to the Internet.

First access is `admin` / `admin`, and a new password is required at once. Do that
first change over a direct cable or from the serial console.

## Hardware

| Part | Role |
|---|---|
| WCH CH579F (Cortex-M0, 250 KB flash, 32 KB RAM) | management processor, runs this firmware |
| 2 × Realtek RTL8367S | the ten ports |
| Realtek RTL8201F | joins the processor to the switch (10 Mbit/s) |
| separate PoE controller | driven over a 9600 baud serial line |

Pinout and protocol notes (in Italian): [docs/gps208-pinout.md](docs/gps208-pinout.md).

## Building

The build script expects Windows and these two packages, which are not included:

1. [xPack GNU Arm Embedded GCC](https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack/releases),
   unpacked so that `tools/gcc/<version>/bin/arm-none-eabi-gcc.exe` exists;
2. `CH579EVT.ZIP` from [WCH](https://www.wch-ic.com/downloads/CH579EVT_ZIP.html),
   unpacked into `tools/evt/` (so that `tools/evt/EVT/EXAM/SRC` exists).

```powershell
python firmware/build.py
```

It produces `firmware/build/gps208.hex` (recovery block and program, for the serial
programmer) and `gps208.bin` (program only, for the update page). Building never
touches the switch.

## Testing without hardware

The tests run the built firmware in a small Cortex-M0 interpreter against simulated
switch chips, PoE controller, network and UniFi controller. They take several minutes.

```powershell
pip install cryptography
```
```powershell
python tools/test/test_fw.py
```

To look at the web page with invented data on `http://localhost:8208`:

```powershell
python tools/test/serve.py
```

## Flashing

Read [firmware/README.md](firmware/README.md) in full first: flashing, first start, port
numbers, serial commands, security and limits. In short:

- work from a 3.3 V bench supply with **mains disconnected**, never both;
- put about 10 kΩ in series on the adapter's TX line;
- pull PB22 (pin 17) to ground to start the WCH serial bootloader;
- keep the bootloader enabled and **do not erase the DataFlash**, which holds the
  factory identity of the unit.

What has not been confirmed on hardware yet is listed in the same file.

## Layout

| Path | Content |
|---|---|
| `firmware/src` | program and recovery block |
| `firmware/web` | the web page |
| `firmware/unifi` | UniFi agent |
| `firmware/wch` | WCH network library and driver |
| `tools/test` | interpreter, fake switch and tests |
| `scripts` | PowerShell: serial configuration, read-only bootloader and PoE helpers |
| `docs` | pinout and protocol notes |

## Credits and licences

This project is released under the [MIT licence](LICENSE), with these exceptions: the
files listed below keep their own terms, and the picture of the switch belongs to its
owner.

- UniFi agent adapted from [HoraFlex](https://github.com/msaifuddin/HoraFlex), MIT
  ([licence](firmware/unifi/LICENSE-HoraFlex)).
- [RTLPlayground](https://github.com/hlyi/RTLPlayground),
  [rtl8367-controller](https://github.com/maxx-ukoo/rtl8367-controller) and
  [goodtop-unifi](https://github.com/Perkka2/goodtop-unifi) were references.
- `firmware/wch` is © Nanjing Qinheng Microelectronics (WCH), to be used only with
  their microcontrollers, as stated in the files (`eth_driver.c` is modified).

This project is not affiliated with the switch maker, WCH, Realtek or Ubiquiti. UniFi
is a trademark of Ubiquiti.
