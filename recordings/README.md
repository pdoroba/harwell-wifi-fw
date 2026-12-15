# Recordings

Captures made on 14 December 2026 that the replacement firmware was built from.

| File | What it shows |
|---|---|
| clock-console-protocol-log.txt | The Harwell (firmware 1.4.0) console at debug level 3 talking to Sgitheach's IDK 1.5.0 module firmware: start-up, settings, join, SNTP, ping and web API. Recorded with a network name without spaces, which IDK handles. |
| idk-1.5.0-module-console-log.txt | The module's own UART0 console under IDK 1.5.0 at start-up, showing the network name cut off at its first space ("SSID set to Example"). |

Scrubbed for publication: the WiFi password is `<PASSWORD>`, network names
are replaced by stand-ins ("Example Net IoT", "ExampleNetIoT" and similar;
the cut-off name keeps its first word), MAC/BSSID addresses by `xx:xx:...`,
and local IP addresses by `192.168.0.x`. Message lengths and CRC-8 checksums
were recalculated after the substitutions, so every frame still verifies.
