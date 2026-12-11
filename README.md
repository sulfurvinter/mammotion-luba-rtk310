<!-- 2026-12-11 17:08 — created by claude -->
# Mammotion Luba RTK310

Reverse engineering of the **Mammotion RTK310 / MN320 (rtk_v04)** RTK-GPS base-station
unit used by Mammotion Luba robot mowers — plus **example ESP32-S3 firmware** that reuses
the board as a standalone RTK base/rover with a web interface.

The unit is built around an **ESP32-S3** (8 MB flash) driving a **Unicore UM960** GNSS/RTK
receiver, a LoRa radio link to the mower, and a solar/battery charge board. This repo
documents how the stock firmware works and provides clean, open firmware to repurpose the
hardware.

## Contents

- **[`project.md`](project.md)** — the analysis write-up: flash/partition layout, firmware
  versions, the ESP32-S3 ↔ UM960 UART wiring (pins/baud) recovered from disassembly, the full
  set of Unicore N4 commands the stock firmware sends (cross-referenced against Unicore's
  manual), the RGB status LED, and the solar-board serial protocol.
- **[`rtk_rover/`](rtk_rover/)** — example ESP-IDF firmware for the board: WiFi manager +
  captive-portal setup AP, a web page showing fix type / position / sky plot / C/N0 / satellite
  table / RTCM counts, a UM960 command console, selectable Rover / Base modes stored in NVS,
  OTA with rollback, and LED status. See [`rtk_rover/README.md`](rtk_rover/README.md).

## Hardware pin map (summary)

| GPIO | Use |
|------|-----|
| 2 / 1 | UART2 TX→UM960 RX / RX←UM960 TX (GNSS) |
| 9 | UM960 reset (active low) |
| 10 | UM960 PPS input |
| 11 / 12 / 13 | RGB status LED (red / green / blue, active-high) |
| 43 / 44 | UART0 → solar-board MCU |
| 4 / 5 | UART1 → LoRa radio (stock: link to mower) |

Full details, confidence levels, and evidence are in `project.md`.

## Not included (see `.gitignore`)

- **Raw flash dumps** — they contain real WiFi and Aliyun IoT credentials and BLE bonding
  keys for a specific physical unit, so they are deliberately excluded.
- **Unicore / IP2366 vendor PDFs** — third-party copyrighted documents. The relevant ones are
  the *Unicore Reference Commands Manual for N4 High Precision Products* (R1.4 / R1.13 / R1.16)
  and the IP2366 datasheet; obtain them from the vendors.

## Status / disclaimer

Work in progress, for a unit the author owns. This is independent reverse engineering for
interoperability and repair; not affiliated with or endorsed by Mammotion or Unicore. Flashing
custom firmware will overwrite the stock image — keep your own backup first.
