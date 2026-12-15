# How the Harwell and Fortress WiFi firmwares were made

December 2026. Written by Claude (Anthropic's AI assistant) in Claude Code.

## Summary

Two replacement firmwares now run on the ESP32-BIT WiFi plug-ins of a Harwell Dekatron clock and a Fortress E1T clock, both designed by Grahame Marsh (Sgitheach). Both were written by Claude over 13 to 15 December 2026, and both are tested on the real clocks.

| Clock | Original module firmware | Replacement | Why it was needed |
| --- | --- | --- | --- |
| Harwell (clock firmware 1.4.0) | Sgitheach IDK 1.5.0 | [harwell-wifi-fw](https://github.com/pdoroba/harwell-wifi-fw) 1.6.0-hw, then 1.7.0-hw | IDK cuts the network name off at the first space, so the clock could never join a network whose name has spaces |
| Fortress (clock firmware 1.1.7) | Espressif ESP-AT 1.1.2.0 | [fortress-wifi-fw](https://github.com/pdoroba/fortress-wifi-fw) 1.0.0-fw | Worked already; replaced to add the setup web page |

Both replacements speak exactly the serial protocol the clock already expects, so neither clock's own firmware was changed. Both add a setup network (Harwell-Setup, Fortress-Setup) with a web page for choosing a WiFi network from a phone when the module can't connect.

The method was the same both times: record what the clock and the original module say to each other, write new firmware that gives the same answers, back up and flash it, then test every feature the clock uses against the clock itself.

## Harwell: finding why it would not join

The Harwell's module was cutting the WiFi network name off at its first space, so it searched for a network that does not exist. Finding that took three rounds.

1. **Configuration.** The Harwell's wifi.ini had the same network name and password as a working Fortress a metre away. Changing the RF power setting and the country code made no difference; the clock console's debug level 3 showed only "Disconnected from WiFi AP" five times, then "JOIN failed".
2. **The network side.** The router's DHCP log and the access point's client log had no trace of the Harwell's MAC address at all. A module that never even reaches the access point pointed to the radio, the antenna or the network name, not the password.
3. **The module's own console.** With the clock opened, the programmer was connected to the module's 2x3 programming header (X1) without the Prog jumper, so the module ran normally while its UART0 log was read. The schematic confirmed this header does not clash with the clock's link to the module (UART2, GPIO16/17). At start-up the log printed the network name as received, cut off at the first space. That was the root cause.

The hardware was fine: once the name was sent whole, the same module joined, and its scans showed the access points with a usable signal.

## Harwell: why a replacement firmware

A replacement firmware was the only fix that kept the real network name; the IDK source is not published, so patching it properly was not possible.

| Option | Outcome |
| --- | --- |
| Add a second network name without spaces on the access point | Worked at once, and was used as the immediate workaround. It also gave a working setup to record the protocol from. |
| Go back to the older ESP-AT module firmware | Would also need the clock downgraded to firmware 1.3.0, the last to use ESP-AT. Rejected. |
| Patch the IDK binary | No source to work from: the "Firmware - IDK Source Code" download folder is empty. Too fragile. |
| Report the bug to Grahame Marsh | Done in parallel: a report with redacted logs and a suggested fix (read each value by its declared length). |
| Write a new firmware that speaks the same protocol | Chosen. Keeps the real network name and needs no change to the clock. |

## Harwell: working out the IDK protocol

The IDK protocol is a set of short text messages with a declared length and an 8-bit checksum, and all of it could be read from one recording. With the no-space network in place, the clock console at debug level 3 printed every message in both directions while the clock started, joined, synced the time, pinged and called its web API.

Each message has the form `NAME,len,payload*cc` followed by CR LF. `len` is the payload length in characters, so a payload may contain spaces and commas. The checksum `cc` is two hex digits.

The checksum was identified by testing candidates against known messages (`OKOK,0,*bc`, `SRST,0,*45`, `JOIN,0,*18`, `INIT,0,*ff`). It is CRC-8 with polynomial 0x31 and starting value 0xFF, computed over everything from the name up to and including the `*`. Every message in the recording then checked.

| Group | Messages | Purpose |
| --- | --- | --- |
| Start-up | REDY, SRST, OKOK, VERG 1 to 12 | Module ready, reset, acknowledge, version details |
| Settings | WIFS 1 to 10, NTPS, PNGS, APIS | Country, DNS, IP, hostname, network name, password, DHCP; time servers; ping target; API URL |
| Network | INIT, JOIN, WIFD, WIFE events, WIFG 11/12/20/22 | Start WiFi, join, disconnect, status events, MAC / IP / link / connected queries |
| Services | NTPA/NTPE, PNGA/PNGE, APIA/APIE | Time sync, ping results, web API status and body |
| Errors | ERRR | Failure reports |

The recording also showed two quirks of the Harwell's own firmware, reported to Grahame: the clock always sends country GB whatever wifi.ini says, and it never sends the RF power setting.

## Harwell: building, flashing and testing 1.6.0

Firmware 1.6.0-hw joined the real network name on its first boot and passed every test the clock can run. It is written in C on ESP-IDF v6.1.1, Espressif's current framework.

Design choices:

- **Parse by length.** The message parser reads exactly `len` characters of payload, so spaces, commas and `*` in a value are kept. It accepts one or two checksum digits and resynchronises after garbage.
- **Two serial ports.** UART2 (GPIO17 out, GPIO16 in) talks to the clock. UART0, the programming header, carries the log and also accepts protocol messages, so every command can be tested from the PC without the clock. Replies go back to whichever port asked.
- **Same replies as IDK.** Message names, field order and event codes copy the recording, for example the five `WIFE` disconnect events before `ERRR 20,JOIN failed`.
- **Better diagnostics.** The log shows every message (passwords hidden), the access point's reason for any failed join, and a network scan after a "network not found" failure.
- **One sender at a time.** A lock around each outgoing message stops two tasks interleaving their output; this replaced a shared buffer that could be overwritten.

Flashing borrows a jumper because the module needs GPIO0 held low at reset:

1. Clock off. Move the main board's option-3 jumper (it only enables automatic HT start-up) onto the module's Prog pins (X2). The main board's X1 is the battery back-up link and is never touched.
2. Programmer cable on the module's header X1, brown wire to the dot. Clock on, press RESET on the programmer.
3. Flash with esptool at 115200 baud with `--before no-reset --after no-reset`, then verify the written hashes.
4. Clock off, jumper back to option 3, clock on.

| Test | Result |
| --- | --- |
| Start-up and join with a name containing spaces and an apostrophe | Joined, got its usual address |
| Clock's status queries (WIFG 12, 20, 22) | Correct replies |
| Time sync (NTPA) | Correct time, repeated |
| Ping from the clock (WIFP) | 5 sent, 5 received |
| Web API from the clock (WIFA, run on 1.7.0, whose ping and API code is unchanged) | HTTP 200, all seven JSON fields parsed by the clock |

## The setup web page (Harwell 1.7.0)

Version 1.7.0-hw adds a setup network that appears only when the module cannot join, and lets a phone pick a network and save its password. The page code (portal.c) was later reused unchanged on the Fortress apart from its name and colours.

| Decision | Chosen | Reason |
| --- | --- | --- |
| When the setup network appears | Only after a failed join (5 attempts) | A clock that is online needs no setup, and an open setup network all the time is a needless way in |
| Protection | WPA2, default password harwellsetup, changeable on the page | Stops neighbours reconfiguring the clock; the user guide recommends changing the default |
| How the page opens | A small DNS server answers every name with 192.168.4.1, and unknown pages redirect there | Phones then show the page automatically, like hotel WiFi |
| Page settings versus SD card | Page settings win until "Forget" is pressed | Otherwise the clock would overwrite them at its next restart |
| Surviving resets | A "setup mode" flag in flash restarts the setup network at boot | The Harwell hard-resets the module about every 70 seconds after a failed join |
| Recovering by itself | Retry the network every 45 s while in setup mode | A router restart fixes itself without anyone touching a phone |
| Closing | 2 minutes after a successful join | Long enough for the page to show the result |

The known limitation: the clock's own WiFi report still shows the SD card's network name, because the clock firmware cannot ask the module which name is in use.

Testing: a deliberately wrong name sent from the console made the module fail, report `ERRR 20,JOIN failed` to the clock and raise the setup network within a second. A phone joined it, the page opened, and saving the real network connected the module again; the module log confirmed the saved settings were in use.

![A failed join raises the setup network until the module is back online](setup-mode-cycle.png)

The Fortress firmware uses the same cycle; its join gives up after 3 tries within the clock's 20-second timeout instead of 5.

## Fortress: choosing the route

The Fortress firmware was written from scratch to answer ESP-AT's commands (route 2), with modifying ESP-AT itself kept as the fallback (route 1).

The Fortress uses the same ESP32-BIT plug-in, but runs Espressif's standard ESP-AT 1.1.2.0, and the clock drives it with plain-text AT commands such as `AT+CWJAP="name","password"`. ESP-AT already handles spaces, so the Fortress's WiFi worked; the goal was only to add the setup page.

| | Route 1: modify ESP-AT 1.1.2.0 | Route 2: new firmware answering AT commands |
| --- | --- | --- |
| Source | Published by Espressif (Apache 2.0), but the core command handlers in 1.x are a precompiled library | All new code |
| Tools | Needs the 2018-era ESP-IDF v3.x alongside the current one | Same ESP-IDF v6.1.1 as the Harwell |
| Risk to the clock | Very low: every reply stays the real one | Every reply the clock reads must match ESP-AT exactly |
| Shared code with the Harwell | Little | Setup page, WiFi joining and recovery logic |

Route 2 depended on knowing every command the clock can send and every reply it expects, so the next step was recording them.

## Fortress: recording, writing and testing 1.0.0

Firmware 1.0.0-fw passed every test on the Fortress on its first flash. The work had four steps.

**1. Recording without opening the clock.** The Fortress's wifi.ini debug level 2 prints every AT command and every raw reply on the clock console. Four sources together gave the full picture:

- the power-on sequence: echo off, UART, version, free RAM, station mode, auto-connect off, RF power, MAC, DNS, time servers, hostname, DHCP; then a check about once a minute of connection status, IP address and time;
- the clock's 20 built-in WiFi queries (WIFG 0 to 19) and raw replies to 16 commands sent through the console;
- a deliberate failed join (WIFS 1): `WIFI DISCONNECT`, `+CWJAP:3`, `ERROR`, and a ping (WIFS 4): `+PING:127`, `OK`;
- the AT strings inside the Fortress firmware files 1.1.7 and 1.1.8, which list every command the clock can ever send, including a static-IP command spelled `AT+CWCIPSTA`.

Two behaviours mattered for the design. Until ESP-AT's first time sync it answers the time query with a 1970 date, and the clock treats that as "not ready" and asks again a minute later. And after a failed join the clock does not try again until its next scheduled sync, up to 6 hours later.

**2. Writing it.** The firmware reads each line from the clock, answers in ESP-AT 1.1.2.0's exact format, and copies its behaviour: echo until `ATE0`, `busy p...` while a join, scan or ping is running, `WIFI CONNECTED` / `WIFI GOT IP` / `WIFI DISCONNECT` as unsolicited reports, the 1970 date before sync, and `ERR CODE:0x01090000` for unknown commands. Quoted parameters follow the escaping rules in wifi.ini's comments, tested on the PC with those exact examples. Unlike ESP-AT, it keeps retrying every 45 s after a failure, which fixes the 6-hour gap. The setup network is Fortress-Setup, with the page themed cyan to match the E1T glow.

**3. Back up, then flash.** The full 4 MB of ESP-AT was read from the module and checked against the chip before anything was written, so the original can always be restored in one step. Flashing used the same jumper method as the Harwell, borrowing the Fortress's option-3 jumper ("Allow PSU"), which also keeps the high voltage from starting while the clock is open.

**4. Testing against the clock.**

| Test | Result |
| --- | --- |
| Power-on settings, join, address | Same address as before; all replies accepted |
| Time | First check got the 1970 date, the next got the correct time; the clock set its clock from WiFi |
| Ping (WIFS 4) | `+PING:180`, read by the clock |
| All 20 WIFG queries | Same replies as ESP-AT; the two access-point queries return the same errors as ESP-AT |
| Failed join from the console | `+CWJAP:3`, `ERROR`, setup network up within a second |
| Phone setup | Page opened, network saved, connected 3 s later, setup network closed after 2 minutes |

The one difference left is cosmetic: `AT+SYSFLASH?` returns a bare `OK` instead of ESP-AT's list of certificate storage areas, which the Fortress does not use.

## Safety, backups and reverting

Either clock can be put back to its original module firmware in one flashing step, and neither clock's own firmware was changed.

| Clock | Going back |
| --- | --- |
| Harwell | Flash Sgitheach's IDK 1.5.0 files: bootloader 0x1000, partition table 0x8000, main 0x10000, spiffs 0x210000 |
| Fortress | Write a 4 MB ESP-AT backup image, taken before the first flash, at address 0 |

Rules followed throughout:

- Every flash was confirmed by the clock's owner first and verified by hash afterwards.
- The clock was powered off before any jumper moved. The programmer's Erase button and the clock console's bootloader commands were never used.
- Published recordings have the WiFi password, network names, MAC addresses and local IP addresses replaced with placeholders. An ESP-AT backup stores the network details, so it is never published.
- On the Fortress console, `WIFY` (hard reset of the WiFi system) is avoided: it resets the module, but the clock never rejoins and its WiFi task refuses further commands until the clock is power-cycled. This is a quirk of the clock firmware, found during recording.

## Lessons

The decisive step both times was reading the module's own view of events instead of inferring it from the clock.

- **The device's own log ends guessing.** Several sessions of configuration changes on the Harwell were settled by one line in the module's console.
- **Record before you write.** Copying replies from recordings, not from documentation, is why both firmwares worked on their first flash; the 1970 time answer and the 6-hour retry gap would not have been found otherwise.
- **Test against the real clock.** Each feature was tested twice: from the module's console, then from the clock, which proved the clock parses every reply.
- **Back up first.** The Fortress backup was verified against the chip before the first write.
