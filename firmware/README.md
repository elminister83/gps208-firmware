# GPS208 firmware (CH579F), version 0.9.1

Replaces the program of the management processor. Traffic between the ports is switched
by the RTL8367S chips and PoE is driven by the U4 controller: both keep working while
this program is stopped or restarting.

**Status.** Tried on a real GPS208 V6, up to version 0.9.1, and **everything tried
works**, also with a real UniFi controller. Seen working on the switch:

- start, both switch chips, address by DHCP, web page and password
- update from the web page
- port numbers as on the case, link and speed, traffic counters
- PoE on/off, power cycle and total limit, watts per port and PoE voltage
- VLANs, mirroring, bandwidth limits, MAC table, loop detection, cable test, jumbo
  frames, flow control, QoS, aggregation and LACP, IGMP snooping, ACLs
- the recovery program after a power cut
- adoption by UniFi

The two points still unconfirmed are listed
[at the end](#not-yet-confirmed-on-hardware). One unit, one board revision.

## Port numbers

Numbers are those printed on the case. Seen from the front, left to right:

| Uplink 1 | Uplink 2 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|---|
| UP1 | UP2 | PoE | PoE | PoE | PoE | PoE | PoE | PoE | PoE |

The web page draws them this way. In commands, in the tables and in UniFi they are
ports 1–8, then **9 = Uplink 1** and **10 = Uplink 2**. The default uplink is 10, the
socket next to port 1.

Up to version 0.8.0 the sockets were numbered from the other end. Settings saved by
those versions are converted at the first start of 0.9.0: names, VLANs, speeds and the
rest stay with their sockets. Per-port settings stored in a UniFi controller follow the
number instead, so check them there.

## Password

There is one, for the page and for the serial console. The factory one is `admin`: at
the first access, from either side, another one must be chosen (6–23 characters, no
spaces or accented letters). Nothing else can be done until then.

- The switch **does not keep it**: the flash holds only a key derived from it (salted
  SHA-256, repeated 1000 times). The page **does not send it**: it derives the same key
  in the browser and signs every request with it. A recorded request sent again is
  refused.
- After 5 wrong passwords the address that tries them waits 30 seconds, and every
  further mistake doubles the pause (up to 16 minutes). After 30 mistakes in one minute
  from different addresses everybody waits, except the last one that got in. On the
  serial console, after 5 mistakes one password a minute is tried (`recover` stays
  available).
- Change it in System → Password, or on the console with `password <new>`; the change is
  saved at once.
- "Factory settings" and `defaults` set it back to `admin`.
- **Forgotten:** within the first minute after power on, type `recover` at the
  `password:` prompt of the console. The password goes back to `admin`, the other
  settings stay. Choose a new one at once: until then anybody on the network can do it
  for you.

## Web page

`http://address-of-the-switch`, user `admin`.

| Screen | Content |
|---|---|
| Dashboard | front panel, PoE power and voltage, graphs |
| PoE | watts per port, on/off, restart the powered device, total limit |
| Ports | names, allowed speed, on/off, devices seen |
| Statistics | bytes, packets, errors |
| MAC table | addresses per port, flush |
| VLAN | up to 8, to be confirmed within 60 seconds |
| Links | loop detection, aggregation (static or LACP), jumbo frames, IGMP/MLD snooping, flow control |
| QoS | four queues, strict or weighted; port priority, 802.1p, DSCP |
| ACL rules | up to 8: drop, let through or give priority, by MAC, EtherType, VLAN, IP, protocol, port |
| Cable test | breaks and short circuits per pair, with the distance |
| Mirroring, Isolation, Bandwidth and storms, EEE saving | |
| UniFi | adoption by a controller as a US8P150 |
| System | switch name, management address, password, port map, factory settings |
| Update | upload a new `gps208.bin` |

## Management network

DHCP out of the box, with the switch name as host name (default `GPS208`); with no
answer in 30 seconds it takes `192.168.1.20`. System shows the address in use and,
apart from it, the fixed one. The name can be changed on the page, on the console
(`host <name>`) or by renaming the device in UniFi. Without VLANs the management answers
on every port.

**Management VLAN** (VLAN screen): with VLANs on, the page and UniFi answer only on the
chosen VLAN, untagged on the processor. The port you reach them from must be part of it
(on the uplink, usually tagged). Out of the box it is VLAN 1.

Every change made from the page is on trial:

- with a fixed address, you have 60 seconds to connect to a port of the new VLAN and
  confirm;
- with DHCP the switch asks for an address on the new VLAN: look it up in the router,
  open the page, sign in and confirm within 3 minutes. If no DHCP server answers there,
  after 30 seconds the management restarts and goes back to how it was.

Without a confirmation everything goes back. If the page is lost all the same, on the
console: `vlan off`, then `save`.

There is no filter on who may connect by address: ACL rules always let the traffic for
the switch itself through.

## Security: what there is and what there is not

There is: a password that must be changed, never stored or sent in clear, signed
requests that cannot be replayed, pauses after wrong guesses, a management VLAN, UniFi
off out of the box and encrypted after adoption, an uploaded firmware covered by the
signature of the request.

There is **no HTTPS** (it does not fit), and this leaves open:

- **Somebody who can alter the traffic** between the PC and the switch can serve a
  modified page that takes the password. The signature protects against listening and
  replaying, not against a man in the middle.
- **Somebody listening** sees state and settings, and from a signed request can try
  passwords offline: it matters that yours is **long** (12 characters or more, not a
  word).
- **The first change** from `admin` can be decrypted by listening, because `admin` is
  known: do it with the PC plugged straight into the switch, or on the console.
- The key in the flash does not reveal the password, but whoever reads it from the chip
  can get into this switch. Whoever holds the switch can reset the password from the
  serial console anyway.
- The firmware is **not signed by a maker**: whoever has the password can install
  anything.
- The minimum length is checked by the page and the console (from the web the switch
  only receives the key).
- The chip has no random generator: salt and one-time numbers come from arrival times.
- With UniFi on and not yet adopted, anybody on the network can pose as the controller:
  that is how adoption works.

Keep it on the management VLAN and do not expose it to the Internet.

## Limits

- Aggregation: two to four ports among ports 5–8, or among ports 1–3, one group for each
  switch chip. The uplink cannot be grouped.
- LACP on the chip without the processor goes through the internal link. If the
  management disappears, on the console `lag off`, then `save`.
- Port and ACL priorities apply between ports of the same chip (chip 0: ports 4–8;
  chip 1: ports 1–3 and the uplinks); between the two, 802.1p tags or DSCP are needed.
- Loop detection never turns the uplink off; a port turned off is tried again after 5
  minutes.
- Cable test: not on the uplink; the link of the port drops for a few seconds.
- No STP, no LLDP. Isolation and mirroring work between ports of the same chip.
- **Flow control:** during bring-up, pause frames on the internal links with a dead far
  end froze the whole home network twice. A normal build leaves flow control as the
  chips start: if a network stalls when the switch is plugged in, set it off for every
  port (Links screen, or `flow all off` and `save` on the console).

## With UniFi

| From the controller | Effect |
|---|---|
| ports, PoE, port names, restart of a powered device | applied; the names appear on the page too |
| name of the device | becomes the switch name |
| fixed speed and duplex | applied (on the uplink only auto and 1000) |
| IP address: DHCP or fixed | applied; the management processor restarts, traffic and PoE do not |
| jumbo frames | applied |
| loop protection (on any port) | turns loop detection on, with shutdown |
| aggregation | a LACP group, if the hardware can form it |
| flow control | applied if the value is recognised (format never seen) |
| QoS, IGMP snooping, ACL, cable test | **do not arrive**: set them on the page |
| VLANs | applied, up to 8; refused if they would cut management off the uplink |
| management VLAN | accepted if it is 1 or the one already set here |

What the controller sends prevails over what was set by hand. The key names come from
the goodtop-unifi project. VLANs from the controller **have no 60 second confirmation**:
they apply at once, and the firmware only checks that the management VLAN stays on the
uplink as before.

Tried with a real controller (Network 10.6.109), first with the firmware in the emulator
(adoption, port off, PoE off ("shutdown"), PoE restart and port name), then on the real
switch, where what was tried works. Not every row of the table has been tried against the
real controller.

## Serial console

The 4-hole header, 115200 8N1. Everything is set from the web page: the cable is for the
password, the network and a restart. Any terminal will do (it must send Enter as CR or
CR+LF), or the script:

```powershell
.\scripts\gps208-serial.ps1
```

| What | Commands |
|---|---|
| Look | `status`, `probe` (asks the switch chips again), `help` |
| Network | `ip`, `mask`, `gw`, `dhcp on` / `off`, `uplink 10`, `host <name>` |
| Access | `password <new>`, `logout`, `recover` (at the password prompt) |
| Way back in | `vlan off`, `lag off`, `flow all off`, then `save` |
| System | `save`, `reboot`, `defaults` |

The commands the page itself sends (`loop`, `jumbo`, `igmp`, `flow`, `qos`, `prio`,
`lag`, `acl`, `cable`, `modules`) are accepted here too, though `help` does not list
them. Changes stay across a restart only after `save`; the network changes at the next
start. The console asks for the password again after 10 idle minutes. With the switch
open and mains powered, connect the wires before applying power, do not touch the inside
and do not connect the adapter's VCC.

There is **no backup or restore of the configuration** any more (up to 0.8.0 the console
had `show config`).

## Update and recovery

No external memory is needed. The file uploaded from the page goes to the second half of
the flash, is checked and, at the restart, copied over the program. A small recovery
program in the first KB (`src/boot.c`) does the copy: if power fails half way, it starts
again at the next power on.

- **Covers:** an installation interrupted by a power cut or a restart.
- **Does not cover:** a faulty firmware that is installed completely and then hangs or
  loses the network. That needs the serial programmer.
- The recovery program is not updated from the page: if `boot.c` changes, write it with
  the serial programmer.
- The update from the page works on hardware; keep the serial header reachable all the
  same.

| Two files, not to be swapped | |
|---|---|
| `firmware/build/gps208.hex` | recovery program + program: for the **serial programmer** |
| `firmware/build/gps208.bin` | program only: for the **web page** |

Flash: `0x00000` recovery, `0x00400` program (up to 122 KB), `0x1EE00` file waiting,
`0x3D800` installation request, `0x3DA00` password, `0x3DC00` UniFi, `0x3E000` settings
(two copies: a save cut short leaves the previous one). An update that adds settings
keeps the existing ones. Settings survive an update from the page and are **erased** by
the serial programmer.

Room left: about 11 KB of flash and next to no RAM. A new feature that keeps data in
memory needs some recovered elsewhere.

## MAC address

The one on the label, read from the data flash where the factory left it (the firmware
does not write it). If the data flash has been erased, the CH579's own is used.

## Hardware notes

- The processor's Ethernet goes through an RTL8201F to MAC port 7 of switch 0 (MII,
  10 Mbit/s full duplex, forced).
- The two switch chips are joined by SGMII, forced on, without microcode.
- PB23/PB22 pulse the reset of the network chips; this is needed at start.
- Front ports to chip ports: 1–3 = switch 1 ports 2–0; 4–8 = switch 0 ports 4–0;
  Uplink 2 = switch 1 port 3; Uplink 1 = switch 1 port 4 (inferred, not checked). The
  map can be changed in System → Port map.
- In the enable mask of the PoE controller bit 7 is port 1; the watts in its reply run
  the other way, port 8 first (a device in socket 3 is the sixth value).

## Building and testing

```powershell
python firmware/build.py
```
```powershell
python tools/test/test_fw.py
```
```powershell
python tools/test/serve.py
```

The last one shows the page on `http://localhost:8208` with invented data, served by the
real firmware inside the emulator.

The program is built with link time optimisation (the vendor's code is not), and the
page is packed without comments and indentation. The functions the tests take hold of by
name are marked `SEAM`.

**Bad flash pages.** The chip of the first unit has pages that do not take data. If
`local/bad-pages.txt` exists (not published: one hexadecimal address of a 256 byte page
per line, `#` for comments), the build lays the program out around them. A write that
fails verification at the same addresses every time points to this.

## Writing the chip the first time

**Erasing it removes the original program for good: it cannot be read back.**

1. A 3.3 V bench supply, **mains disconnected** (never both).
2. The 4-hole header: hole 1 GND, hole 2 the adapter's TX **with about 10 kΩ in
   series**, hole 3 the adapter's RX.
3. Pin 17 (PB22) to ground through about 220 Ω, then power on.
4. WCHISPTool (from the WCH site), CH57x / CH579 series, serial connection, file
   `firmware/build/gps208.hex`.
5. WCHISPTool options (they differ from the defaults, check them one by one):

   | Option | Value | Why |
   |---|---|---|
   | Download Cfg Pin | PB22 | as it is now |
   | RST as manual reset input pin | **no** | reset is pin 16, wired to the network chip |
   | No-key serial port download | yes | as it is now |
   | Code and data protection mode | yes | as it is now |
   | Clear CodeFlash | **yes** | factory leftovers would block the UniFi save |
   | Clear DataFlash | **no** | it holds the identity of the unit |

   After writing, and **before** releasing pin 17, `scripts/wch-config.ps1` must still
   show the user configuration `40 FF FF 50`.
6. Release pin 17 and power cycle.

If something goes wrong start over: the bootloader stays.

## First start, with the serial cable still attached

A terminal at 115200 (or `scripts/gps208-serial.ps1`): password `admin`, then the new
one.

1. `status`: address, PoE and ports must appear.
2. `probe`: both switches must answer with their identifier.
3. Plug the network cable and open the page.
4. Plug a device into one port at a time and check that the right one lights up on the
   dashboard.
5. Check that the watts appear on the right port.
6. **Try the update from the page** by uploading the same `gps208.bin`, before closing
   the switch.

Emergency commands on the console (after the password): `vlan off`, then `save`;
`defaults`, then the new password, `save` and `reboot`.

## Not yet confirmed on hardware

No fault is known in these; they have just not been checked.

- The new DHCP request when the management VLAN changes: it uses WCH's network library,
  which the emulator does not run.
- The UniFi settings of the table above that have not been tried on the real switch.

## Folders

| | |
|---|---|
| `src/` | program and recovery program (`boot.c`) |
| `web/index.html` | the page (packed into the build) |
| `unifi/` | UniFi agent, adapted from HoraFlex (MIT licence included) |
| `wch/` | WCH network library |
| `../tools/test/` | emulator, fake switch and tests |
