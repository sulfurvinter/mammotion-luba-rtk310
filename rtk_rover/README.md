<!-- 2026-12-11 16:15 — created by Claude; updated same day: flashed, LED colours confirmed -->
# mammotion_rtk_rover

Custom ESP-IDF firmware for the **Mammotion RTK310 / MN320 (rtk_v04)** base-station board
(ESP32-S3, 8 MB flash, Unicore **UM960** GNSS). Stage 1: run the UM960 as a base (or rover) and
show everything on a web page. The board analysis is in `../project.md`.

## Features
- **WiFi manager**: joins your network. With no stored network, or no IP within 20 s, it opens the
  setup AP **`MammotionRTK-XXXX`** (open network) with a captive portal at 192.168.4.1. The AP also
  comes back if WiFi stays down for more than 3 min. mDNS name: **http://mammotion-rtk.local**
- **Web page**: fix type (GGA quality: no fix / single / DGPS / RTK float / RTK fixed / base),
  lat/lon/alt, σ from GST, DOPs, a sky plot, C/N0 bars, and a satellite table (system, PRN, elev/azim,
  used-in-fix, every signal with its C/N0), PPS status, RTCM frame counts per message type,
  and a UM960 command console.
- **Receiver mode** (stored in NVS, re-applied at boot): Rover / Base self-survey
  (`mode base time <s> [dist]`) / Base fixed (`mode base <lat> <lon> <h>`). Base modes enable
  RTCM 1006, 1033 @10 s and 1074/1084/1094/1124 @1 s.
- **OTA**: upload `build/mammotion_rtk_rover.bin` on the page. Images whose project name is not
  `mammotion_rtk_rover` are refused. Rollback is on: a new image that crashes before it brings up
  WiFi and the web server is rolled back.
- **Boot LED identify**: GPIO11 (red) blinks **once**, GPIO12 (green) **twice**, GPIO13 (blue)
  **three times**. The page also has "Blink GPIOxx" buttons.
- LED status after boot: blue blink = setup AP; fast red = UM960 not answering; red flash = no fix;
  yellow = single/DGPS; green blink = RTK float; green = RTK fixed / base fixed.

## Pin map (from disassembly of the stock fw 1.11.6.919, `rtk_unicore_init` etc.)
| GPIO | Use | Status |
|---|---|---|
| 2 / 1 | UART2 TX→UM960 RX / RX←UM960 TX | FACT (uart_set_pin args) |
| 8 | output, set HIGH before GNSS use | FACT that stock does this. Purpose (power enable or boot select) **unconfirmed** |
| 9 | output, LOW → 500 ticks → HIGH | FACT. Interpreted as UM960 reset (active low) |
| 10 | input, pull-up, rising-edge ISR | FACT. Interpreted as UM960 PPS |
| 11/12/13 | RGB LED: 11 = red, 12 = green, 13 = blue, on when the pin is high | FACT (pins from disassembly, colours confirmed by eye on the board 2026-12-11) |
| 43/44 | UART0 → solar-board MCU | not used. **The console is moved to USB Serial/JTAG** so logs don't reach that MCU |
| 4/5, 6, 7 | LoRa UART1, LoRa control, LoRa reset | not used (left unconfigured) |
| 17 | toggled around solar/PC UART writes | not used |
| 38 | external SPI flash CS (SFUD) | not used |

UM960 baud: the stock firmware switches COM1 to 460800 (and probably saved it). This firmware
probes 460800, 115200, 230400, 921600, 9600 and 38400 with `versiona` and keeps whichever answers.

## Build / flash
```
. ~/esp/esp-idf/export.sh
./buildflash.sh            # build (ESP-IDF 5.5.3, target esp32s3)
./buildflash.sh first      # FIRST time only: erase-flash + flash via /dev/ttyACM0
./buildflash.sh flash      # later USB flashes (keeps WiFi/NVS)
```
After that, use OTA from the web page.
**Restoring stock**: write `full_flash_used_flash_0x0.bin` (8 MB dump) at 0x0 with esptool.

## Open questions / risks
- GPIO8's real function is not known. It is driven high, as the stock firmware does.
- The solar-board MCU on UART0 is never talked to. It is unknown whether it expects polling
  (e.g. to keep battery power on). It is fine on USB power; check battery-only behaviour.
- MODE BASE height: the manual does not say whether it is ellipsoidal or MSL (unverified).
- In base mode, RTCM is generated and counted but **not forwarded anywhere yet**. Next step:
  NTRIP server/caster push, a TCP RTCM server, and/or the LoRa link. There is a hook in `handle_rtcm()` in gnss.c.
- PPS is not configured by this firmware. It relies on the receiver's saved config (stock sends
  `CONFIG PPS ENABLE2 GPS POSITIVE 100000 4000 0 0`). Send it from the console if PPS shows "none".

## Web API
`GET /api/status`, `GET /api/log?since=N`, `POST /api/cmd` (text), `POST /api/mode` (json),
`GET /api/scan`, `POST /api/wifi` {ssid,pass}, `POST /api/forget`, `POST /api/reboot`,
`POST /api/led?gpio=N`, `POST /api/ota` (raw .bin body).
