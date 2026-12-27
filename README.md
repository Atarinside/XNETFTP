# XNETFTP — FTP server for the Atari NetUSBee, in the background of GEM

*(Français plus bas)*

`XNETFTP.ACC` is a desk accessory for the Atari ST / STE / TT / Falcon with a
NetUSBee (or EtherNEC) cartridge. FileZilla, or any FTP client in passive
mode, can read and write the Atari's drives **while the GEM desktop stays
usable**.

![XNETFTP window](docs/xnetftp_window.png)

> **Status: first version, running on a real Falcon 030** (68882, 14 MB, TOS
> 4.04, CompactFlash with HDDriver 12, NetUSBee): DHCP, FileZilla login and
> browsing the drives. The transfers were tested on a PC (including with lost
> packets) and on an emulated Falcon and ST. Not tried yet on a real ST or TT.

## Install
1. Copy `bin/XNETFTP.ACC` to the root of the boot drive (`C:\`) and reboot.
   Remove other programs that use the card (STinG, uIPtool / `UIP.ACC`).
2. *Desk* menu → **XNETFTP (network)** → **[ Activate ]**.
3. FileZilla: host = the address shown in the window, port 21, encryption
   *Only use plain FTP (insecure)*, one simultaneous transfer.

Drives appear as folders (`/C`, `/D`…). The user guide is built in: **[?]**.
The language, English or French, follows the TOS.

## Settings
`C:\XNETFTP.INF`, a text file created at the first start: `ON`, `DHCP`, `IP`,
`MASK`, `GATEWAY`, `NAME`, `USER`, `PASS`, `PORT`, `FLOPPIES`, `MAC`. With an
empty `USER`, anyone on the network can log in. FTP sends the password in clear
text: keep it inside your home network.

## What is inside
- `src/` — portable code: Ethernet, ARP, IPv4, ICMP echo, UDP, DHCP client,
  TCP (servers only), FTP server (PASV/EPSV, LIST/MLSD, REST, APPE, RNFR/RNTO…).
  Written from the RFCs.
- `atari/` — RTL8019AS driver, GEMDOS files, GEM accessory.
- `host/` — tests.

It is not based on uIP or uIPtool.

## Build
`m68k-atari-mintelf-gcc` 13 and [libcmini](https://github.com/freemint/libcmini)
0.54 built with `-fleading-underscore`; see the head of the `Makefile`.

```sh
make LIBCMINI=/path/to/libcmini ULIB=/path/to/prefixed/libgcc
make build/XTEST.TOS        # self test for the Atari, no card needed
make -f Makefile.host test  # driver model and memory tests on a PC
```

`XTEST.TOS` works in `C:\XTST`, removes it, and writes `C:\RESULT.TXT`.

## Licence
MIT, © 2026 Haltero / Abstract — see [`LICENSE`](LICENSE). The binary is linked
with libcmini (LGPL). Written with the help of an AI assistant (Claude).

---

## Français
`XNETFTP.ACC` est un accessoire : un serveur FTP pour la carte NetUSBee, à
utiliser avec FileZilla pendant que le bureau GEM reste disponible.
Première version, essayée avec FileZilla sur un vrai Falcon 030 (TOS 4.04,
NetUSBee).
Copier `bin/XNETFTP.ACC` en `C:\`, retirer `UIP.ACC` ou STinG, redémarrer, puis
menu *Bureau* → **XNETFTP (réseau)** → **[ Activer ]**. Le mode d'emploi complet
est dans l'accessoire, bouton **[?]**.
