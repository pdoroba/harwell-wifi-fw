# Harwell WiFi replacement firmware (ESP32-BIT plug-in)

<img src="docs/setup-page.png" alt="Harwell clock WiFi setup page" width="300" align="right">

**Setup page.** When the module can't join its WiFi network, it starts a
`Harwell-Setup` access point and serves this page at http://192.168.4.1/.
The screenshot is the page exactly as built into the firmware, rendered in a
phone-sized browser with sample data (network names are examples).

How this firmware was made, step by step: [docs/HOW-IT-WAS-MADE.md](docs/HOW-IT-WAS-MADE.md)
<br clear="right">

Drop-in replacement for the Sgitheach "IDK 1.5.0" firmware on the ESP32-BIT
WiFi plug-in. It talks the same serial protocol to the Harwell (1.4.0), but
reads each setting by its declared length. That means SSIDs, passwords and
hostnames can contain spaces. IDK 1.5.0 cuts them off at the first space.

Status, 2026-12-14 (1.7.0-hw): running on a Harwell (firmware 1.4.0). It
joins a WPA2 network whose SSID contains spaces and an apostrophe, and the
clock's start-up sequence, connection queries, SNTP time sync, ping and web
API requests all work (ping and API tested from the module console).

## Setup network (new in 1.7.0)

If the module can't join its network (5 failed attempts), it starts its own
WPA2 access point, "Harwell-Setup" (default password "harwellsetup"; change it
on the page). Joining it opens a setup page (captive portal), or browse to
http://192.168.4.1/. The page shows the status, lists nearby networks, and
saves a network name and password to the module's flash.

- Settings saved on the page take priority over the SD card's wifi.ini until
  "Forget, use the SD card settings" is pressed. The clock's own WiFi report
  still shows the SD card's network name.
- The clock hard-resets the module after a failed join, so the module records
  "setup mode" in flash and restarts the setup network at boot.
- While the setup network is up, the module retries its network every 45 s.
  After it connects, the setup network closes 2 minutes later.
- Erasing the module's flash (or the NVS partition) clears the saved settings.

Written by Claude (Anthropic's AI assistant) in Claude Code, from captured
clock <-> IDK traffic. The IDK source wasn't available, so this is a fresh
implementation, not a patch.

## Build

    . ~/esp/esp-idf-v6.1.1/export.sh
    idf.py build

## Flash (clock open)

1. Clock off. Move the main board's option-3 jumper (X3 "Option Jumpers")
   onto the WiFi module's Prog pins (X2 on the plug-in; GPIO0 to GND).
2. Programmer ribbon on the module's 2x3 header X1, brown wire to the dot.
3. Clock on, press RESET on the programmer.
4. Flash:

       python -m esptool --chip esp32 -p /dev/ttyACM0 -b 115200 \
         --before no-reset --after no-reset write-flash \
         --flash-mode dio --flash-freq 40m --flash-size 4MB \
         0x1000 build/bootloader/bootloader.bin \
         0x8000 build/partition_table/partition-table.bin \
         0x10000 build/harwell_wifi.bin

5. Clock off, put the jumper back on the main board (option 3), clock on.

Do NOT jumper the main board's X1: that is the battery back-up link.

To go back to the original firmware, flash
Sgitheach's IDK 1.5.0 files (from the Sgitheach downloads for the Harwell) (0x1000 bootloader, 0x8000 partition
table, 0x10000 main.bin, 0x210000 spiffs.bin).

## Protocol (from captures; see proto.h)

Frame `NAME,len,payload*cc\r\n`, CRC-8 poly 0x31 init 0xFF over
`NAME,len,payload*`. The clock uses UART2 (ESP TX GPIO17 / RX GPIO16), 115200 8N1.

| Clock sends | Module replies |
|---|---|
| (boot) | `REDY` |
| `SRST` | restarts, then `REDY` |
| `VERG n` (1..12) | `VERG n,value` (version, date, time, chip, model, cores, features, rev, flash hex, heap hex, min heap hex, IDF) |
| `WIFS code,value` (1 country, 2 dns0, 3 dns1, 4 ip, 5 gw, 6 nm, 7 hostname, 8 ssid, 9 password, 10 dhcp) | `OKOK` |
| `NTPS 1..3,server`, `APIS 1,url`, `PNGS 1 url / 2 count / 3 size` | `OKOK` |
| `INIT` | `WIFG 11,mac` then `OKOK` |
| `OKOK` | `OKOK` |
| `WIFG 22` | `22,0/1` (have IP) |
| `WIFG 20` | `20,conn,phy(b1 g2 n4),auth,pairwise,group,primary,second,rssi` |
| `WIFG 12` | `12,ip gw nm` |
| `JOIN` | `OKOK`, then events `WIFE 2 started`, `4 connected`, `100 got IP`, `5 disconnected`, `3 stopped`; after 5 failures `ERRR 20,JOIN failed` |
| `NTPA` | `NTPE epoch YYYY-MM-DD HH:MM:SS` (UTC) |
| `PNGA` | `PNGE 1,ip`, then `PNGE 3,size,seq,ttl,ms` per reply, then `PNGE 4,sent,recv,ms` |
| `APIA` | `APIE 3,httpstatus`, then `APIE 4,body` |

Extras: the console (UART0, the 2x3 header) logs every message in both
directions and the disconnect reason codes. It also accepts protocol frames
typed there, and their replies go back to the console. `SCAN` lists visible
networks. A failed join with "no AP found" logs a scan automatically.

## Licence

CC BY-NC-SA 4.0, the licence Sgitheach uses for its clock designs. See LICENSE.

## Also in this repository

- `docs/USER-GUIDE.pdf`: user guide for the setup network and page.
- `binaries/`: ready-to-flash files and their offsets.
- `recordings/`: the scrubbed captures the protocol was worked out from.
- Tag `v1.6.0-hw`: the same firmware without the setup page.
