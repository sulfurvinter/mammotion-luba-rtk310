<!-- 2026-12-10, by claude: moved firmware dumps + dissection artifacts into
     rtk310-mn320_rtk_v04/firmware-1.11.6.919-1.11.6.914/ (updated paths below);
     added "Firmware versions" section. -->
# Mammotion Luba RTK Base Station — Firmware Analysis

Hands-on forensic/reverse-engineering analysis of an owned Mammotion Luba robot-mower
RTK GPS base station (ESP32-S3-based), connected over USB serial at `/dev/ttyACM0`.

## Goal

Understand what the base station's firmware does and does, specifically:
- How WiFi provisioning works and whether credentials are recoverable from the device.
- Which GNSS/RTK chip is onboard and how it talks to the ESP32-S3 (which UART/GPIO pins).
- General inventory of the flash contents (partitions, OTA slots, stored secrets).

## Hardware / setup

- Device: ESP32-S3 SoC, exposed as `/dev/ttyACM0` over USB.
- Full flash dumped via `esptool` (installed in `~/.venvs/esptool/`) into per-partition
  `.bin` files, now under `rtk310-mn320_rtk_v04/firmware-1.11.6.919-1.11.6.914/`:
  - `Bootloader_0x0.bin`, `Partition_Table_0x8000.bin`, `phy_init_0x9000.bin`,
    `otadata_0xA000.bin`, `fctry_0xC000.bin`, `ota_0_0x10000.bin`, `ota_1_0x1B0000.bin`,
    `nvs_0x7FC000.bin`, `userdata_0x350000.bin`
  - `full_flash_used_flash_0x0.bin` — full 8MB flash dump.
- Live serial console captured before/after WiFi provisioning via the Mammotion app:
  `serial_capture.txt`, `serial_capture2.txt` (same folder).
- Device model (per enclosing folder / dumped unit): **RTK310 / MN320 (rtk_v04)**.
  (The nearby `rtk300-hm441_rtk/` folder holds photos of a *different* unit, not this dump.)

## Findings so far

**Partition layout & boot state**
- Partition table parsed cleanly; every file's offset/size matches the table exactly.
- `otadata` analysis (sequence number + CRC32, empirically matched to ESP-IDF's
  `crc32_le(UINT32_MAX, &ota_seq, 4)`) confirms **`ota_0` is the actively booting slot**.
- Both OTA image headers (magic 0xE9, segment headers, SHA256 footer) validate correctly.

**Firmware identity**
- Device runs Espressif's **BLUFI example app** (BLE-based WiFi provisioning): BLE GATT
  server for pairing, STA-mode WiFi by default; soft-AP only activates on explicit BLUFI
  commands (never automatic) — matches what's observed live over serial.
- GNSS/RTK chip is a **Unicore UM960 (UM960E)** receiver, talked to over UART.
  Device-identity strings: `GnssUM960E`, `LubaGnssUM960`. (The driver also carries a
  model-support table listing `UM980`/`UM982`/`UM980i`/`UM980A`/`UM960A`, which is why
  an earlier string scan mis-identified it as UM980/UM982; the onboard part is the UM960.)

**Firmware versions — 2026-12-10, by claude**
- Read directly from the binaries (FACTS): the ESP-IDF **app descriptor** (offset `0x20`,
  magic `0xABCD5432`) + the boot banner strings (`Software Version:%s, build Time: %s`,
  `Software git branch:%s, commit id: %s`). Both A/B OTA slots are valid apps, each a
  different build — hence the folder name `firmware-1.11.6.919-1.11.6.914`:

  | Slot | Flash addr | Firmware version | Git commit | Build date/time | Dev-ver literal |
  |------|-----------|------------------|-----------|-----------------|-----------------|
  | **ota_0** (active) | 0x10000 | **1.11.6.919** | `827efa17` | **2026-01-29** 13:34:42 | 1.15.0.0 |
  | ota_1 (previous)   | 0x1B0000 | **1.11.6.914** | `668fd046` | **2025-07-29** 06:32:00 | 1.12.0.0 |

  - `ota_0` is the newer build (Jan 2026) and is the active/booting slot (confirmed earlier
    via `otadata` sequence+CRC); `ota_1` is the prior firmware (Jul 2025) kept in the B slot.
  - Quirk: Mammotion left the descriptor's `version`/`project_name` fields **empty** and put
    the version only in the logged banner; the descriptor's `idf_ver` field was repurposed to
    hold the **git short-hash** (`827efa17` for ota_0) instead of a normal ESP-IDF version.
- Component/library versions found in `ota_0` (NOT the app version — identified from their
  surrounding banner strings):
  - **`1.15.0.0`** (ota_0) / `1.12.0.0` (ota_1) — a device/module version used by the OTA &
    device-info reporting (`BDEV_INFO`, `device version:%s`). INFERENCE: this is likely the
    version reported to the Mammotion cloud for OTA module management, not the ESP app version.
  - **`2.3.0_FY_1.6.0`** — Aliyun IoT Link Kit **C-SDK** version, sent in the MQTT auth string
    (`_v=sdk-c-2.3.0_FY_1.6.0`; `FY` is a vendor tag).
  - **`1.1.0`** — **SFUD** (Serial Flash Universal Driver) library version.
- Solar board carries its own separate, OTA-updatable firmware version (see solar section:
  `solar_soft_version_get`, `solarVersion`, `ip2366_version:`) — not captured in this dump.

**Recovered secrets (security finding)**
- The `nvs` partition is **not encrypted** — plaintext recoverable via `strings`.
- WiFi credentials were recovered in plaintext under `nvs.net80211` (`sta.ssid` /
  `sta.pswd`) — both the current network and a second, older saved network.
  Actual SSID/password values redacted from this document 2026-12-11 (by claude);
  they live only in the (git-excluded) raw flash dumps, not in this repo.
- `fctry` partition contains BLE bonding keys and **three sets of Aliyun IoT credentials**
  (ProductKey/ProductSecret/DeviceName/DeviceSecret, MQTT endpoint, ALCS key).
- Treat these dump files and `serial_capture*.txt` as sensitive — they contain real
  credentials for this device and its home WiFi.

**Solar/power-board serial protocol (UART0, GPIO43/44) — 2026-12-10, via Ghidra, by claude**
- Topology: UART0 link `uart_esp2solar` connects the ESP to a **microcontroller on the
  solar board** (NOT the IP2366 directly — IP2366 is a USB-C charger IC). The solar board
  runs its own updatable firmware (`solar_img`, `solar_factory_fota`, `solar_soft_version_get`,
  `solarBoard`/`solarVersion`); ESP queries IP2366 version *through* that MCU (`ip2366_version:`).
- Protocol: framed BINARY message-bus (not ASCII). `msgbus_sync_send to %d info id %u`,
  `reqmsg data length error, msg_len:%d, info_len:%d`, `dev:%d, type:%d`. Device IDs:
  solar=0, pc/esp2pc=1 (parallel link, same framework). RX task `solar_msg_rx_task`,
  periodic poller `solar_user_event_task`.
- ESP READS (telemetry): `bat_vol, bat_ec, chg_vol, chg_ec, chg_cap, bat_adc_vol,
  chg_adc_vol, bat_ntc_temp, bat_ntc_ec, bat_ntc_vol` (battery V / current, charge V /
  current / capacity, raw ADC volts, battery NTC temperature) + `get_solar_bat_state`.
- ESP SENDS (commands): version queries (solar fw, board, ip2366), reboot (`reboot success`),
  firmware OTA to the solar board (`solar_factory_fota_init`), and a sleep/low-power request
  (board replies `The low-power mode of solar is not supported!`).
- NOT decoded (decomp gaps in `FUN_42013af8`/`FUN_420192e8`): exact wire frame (header/magic,
  numeric info-IDs, checksum). Semantic content above is confirmed from strings + structure.

**Multicolor status LED — RESOLVED (2026-12-10, via Ghidra, by claude)**
- The ESP32-S3 drives a discrete 3-pin RGB LED (NOT an addressable WS2812) on
  **GPIO11, GPIO12, GPIO13**, digital on/off via `gpio_set_level` (no PWM).
- FreeRTOS task `led_event_task`; state machine `FUN_42014d60` reads a status byte
  (@0x3fc9e0a4) and dispatches to color handlers (0x42014c88..0x42014d3c), each calling
  `gpio_set_level(pin, level)` for pins 11/12/13. Confirmed: the pointer at 0x42000a3c is
  gpio_set_level — called from 26 sites with pins {6,7,11,12,13,17} and level 0/1.
- Color combos (each pin = one primary): all-off=(0,0,0); 11-only; 12-only; 13-only;
  11+12; 11+13. "All-zero = off" implies active-high (common-cathode), i.e. 1 = on
  (inference, not certain). Physical R/G/B-to-pin mapping and anode/cathode not
  determinable from firmware — needs the board/schematic or a multimeter.
- CONFIRMED on hardware 2026-12-11 (custom fw boot blink, by claude): **GPIO11 = red, GPIO12 = green, GPIO13 = blue**, lit when the pin is high.
- GPIO11/12/13 are ordinary S3 GPIOs (strapping pins are 0/3/45/46), free for reuse —
  e.g. a custom rover firmware could show RTK fix status (red/float/fixed) on this LED.

**GPIO pins for GNSS UART — RESOLVED (2026-12-09, via Ghidra, by claude)**
- Earlier flat-binary `objdump -b binary -m xtensa` attempt was abandoned as unreliable
  (no function-boundary awareness; a single misaligned instruction desyncs the rest of
  this variable-length ISA).
- Resolved with **Ghidra 12.2** (installed at `~/ghidra`, JDK 25, ships an Xtensa
  processor module `Xtensa:LE:32:default` in-box — no 3rd-party extension needed).
  Imported `irom_main` seg at 0x42000020 and added DROM (0x3c110020) + IRAM blocks so
  `l32r` literal pools resolve. Auto-analysis left gaps on the flat blob, so the UART
  driver fns were recovered by: deriving the `l32r` target formula
  `target = ((pc+3)&~3) + ((imm16<<2)|0xFFFC0000)` (calibrated against a known literal),
  locating `uart_set_pin` via its `tx/rx/rts/cts_io_num error` string literals
  (@0x42080b48..b54, code @ ~0x4208e6ac), then force-disassembling each caller and
  reading the `uart_set_pin(port, tx, rx, rts)` constant args. Scripts in session
  scratchpad `ghidra_scripts/` (AddBlocks, DecompAll, Dis5, FindSetPin, etc.).

  **Verified ESP32-S3 UART map (all init at 115200 baud):**
  | UART | TX   | RX   | Peripheral | Evidence (firmware strings) |
  |------|------|------|------------|-----------------------------|
  | UART0 | GPIO43 | GPIO44 | Solar / power IC (IP2366) | `solar_user_event_task`, `ip2366_version` |
  | UART1 | GPIO4  | GPIO5  | LoRa radio (RTK→rover)    | `lora_uart_event_task`, `basestation_send_to_rover` |
  | **UART2** | **GPIO2** | **GPIO1** | **GNSS UM960** | `rtk_unicore_init error, register callback failed.` |

  - GNSS init fn (`rtk_unicore_init`) calls `uart_driver_install(2,...)`,
    `uart_param_config(2,...)`, `uart_set_pin(2, 2, 1, -1)` → TX=GPIO2, RX=GPIO1 (ESP
    side: TX→UM960 RX, RX←UM960 TX). No RTS/CTS. GPIO43/44 are the ESP32-S3 default
    console pins, consistent with UART0 being the non-GNSS link.

**GNSS UART baud (2026-12-09, by claude)** — two-stage:
  - **Initial/probe baud = 115200** (FACT): `uart_param_config(2,&cfg)` loads the baud
    field from literal `115200` @ `0x42001284` (= the `DAT_42001284` traced into the cfg
    struct in Ghidra).
  - **Operating baud = 460800** (FACT for the command; inference for the ESP-side switch):
    the firmware sends the Unicore ASCII command `config com1 460800` (and
    `config standby com1 460800`) to set the receiver's COM1 to 460800. `460800` exists
    as a code literal exactly once (@ `0x420011f0`), adjacent to the 115200 literal in the
    same GNSS-init pool. The ESP then switches its own UART2 to match — inferred from the
    `update main com baudrate to %d` / `uart_set_baudrate` / `change baudrate` strings in
    this routine (read from strings + paired literal, not a full decompiled call-trace).
  - Sequence (from stage/log strings): open UART2 @115200 → `RTK_INIT_STAGE_BAUD_DET`
    (`baudrate detected: %d`) → `config com1 460800` → ESP `uart_set_baudrate` to 460800 →
    `baudrate %d config success!`.
  - No wide baud-probe table: the only UART baud literals present are 115200 and 460800
    (the `1000000` literals elsewhere are 1-second µs timeouts, not UART baud).

**Commands sent ESP32 → UM960 (2026-12-09, by claude)**
  Unicore ASCII commands the RTK driver sends to configure the UM960 as an RTCM3 base
  station. FACT: these strings live in the RTK driver rodata and are referenced by driver
  code (81 code literals point into the command string block @ ~0x3c11f300..0x3c11ff00);
  send/ack infra confirms transmission (`retry send cmd: %s`, `rtcm mode cfg send cmd: %s`,
  `rtk_cmd: %s response ok`, `cmd_len: %d, cmd: %s`, `recv cmd %s`, `recv cmd versionb ack.`,
  ack tokens `$command,` / `response: OK` / `$KMD` / `$KMDOK`).
  Init/probe flow (stage strings): PREPARE → BAUD_DET → QUERY_DEV (`versionb`) → config → SUCCESS.

  | Command | Purpose |
  |---|---|
  | `unlog` | stop all default periodic output |
  | `versionb` / `VERSIONB` | query fw/model (UM960 ID step) |
  | `MODE BASE` / `mode base time 60 1.5 2.5` | base-station mode; self-survey ≥60 s, std 1.5/2.5 m |
  | `config signalgroup 2` | select signal group 2 |
  | `config RTCMB1CB2A Enable` / `CONFIG RTCMB1CB2A ENABLE` | enable BeiDou B1C/B2a in RTCM |
  | `rtcm1006 …` / `rtcm1033 …` | station ARP+ant height / rcvr+antenna descriptors |
  | `rtcm1074/1084/1094/1124 com1 2 0` | MSM4 obs: GPS/GLONASS/Galileo/BeiDou |
  | `rtcm1073/1083/1093/1123 … 4 0` | MSM3 obs (alternate profile) |
  | `gpgga com1 1` / `gpgsv com1 1` | NMEA position / sats-in-view, 1 Hz |
  | `envinfob com1 1` / `agcb com1 1` | binary env + AGC telemetry, 1 Hz |
  | `CONFIG PPS ENABLE2 GPS POSITIVE 100000 4000 0 0` | enable PPS output |
  | `config com1 460800` | raise COM1 baud to 460800 |
  | `config standby com1 460800` / `config standby on` / `CONFIG STANDBY OFF` | standby enter/exit |
  | `saveconfig` | persist config to receiver flash |

  - Two RTCM profiles exist (explicit-`com1` MSM4 @2 s, 1006/1033 @10 s; vs no-port MSM3 @4 s,
    1006/1033 @60 s); `rtcm mode: %d` selector chooses which is sent.
  - Strong inference: per-command purpose (standard Unicore semantics) and overall order
    (reconstructed from stage strings + grouping). Byte-exact send order / default rtcm-mode
    branch not yet traced — would need a Ghidra decompile of the config fn.

  **Cross-referenced vs vendor manual (2026-12-09, by claude)** — against
  `Unicore Reference Commands Manual For N4 High Precision Products_V2_EN_R1.4.pdf`
  (NebulasIV / N4 protocol, applicable to UM960). RESULT: every command the firmware
  sends is a valid N4 command with matching syntax — confirms the target is a UM960-class
  receiver. Notable confirmations: 460800 is in the supported baud list (`CONFIG COMx`);
  `freset` resets baud to 115200 (explains the 115200→460800 two-stage); `CONFIG PPS
  ENABLE2` is a documented UM960-specific variant (UM960L lacks ENABLE2/3); 1074/1084/1094/1124
  = MSM4, 1073/1083/1093/1123 = MSM3 (per manual RTCM table); RTCMB1CB2a = BeiDou B1C/B2a.
  Three forms were NOT in R1.4; re-checked against newer revisions R1.6 (Oct 2024) and
  **R1.16 (2026, newest; PDF now in this dir)** — results (2026-12-09, by claude):
    - `envinfob com1 1` — RESOLVED: ENVINFO/ENVINFOB added in R1.6 (§7.3.87); R1.10 refined
      its 9th field to a position/environment score = the firmware's `baseStationQual`.
      Legit documented command; R1.4 was just too old.
    - `config standby …` / `config standby on` / `CONFIG STANDBY OFF` — PARTIAL: no standalone
      `CONFIG STANDBY` section in ANY checked revision (R1.4/R1.6/R1.13/R1.16); the literal
      "CONFIG STANDBY" appears 0 times. Only reference is the RESET table (STANDBY is a config
      category preserved across `RESET CONFIG`, alongside serial port / SIGNALGROUP / LOGLIST)
      — so it is a real persisted receiver feature with no published command spec.
      INFERENCE (not from manual; consistent with firmware): a web source claims syntax
      `CONFIG STANDBY [port] [baudrate]` with factory default `CONFIG STANDBY COM1 115200`.
      Unverified (likely AI-generated, no section cite) BUT fits the firmware's
      `config standby com1 460800` exactly (port=com1, baud=460800) and the 115200 power-on
      default. Working interpretation: designate COM1@460800 as the standby/wake control link;
      `config standby on`/`OFF` = enter/exit low-power standby (grouped w/ rtk_enter/exit_lowpower).
    - `mode base time 60 1.5 2.5` — STILL undocumented even in R1.16: newest manual defines only
      `MODE BASE <ID> TIME <Time> <Distance>` (Distance 0–10 m). The firmware's 3rd arg has no
      documented counterpart; almost certainly time=60, H-tol=1.5 m, V-tol=2.5 m (overriding the
      documented no-param defaults 2.5 m / 3.5 m). Treated as an OEM/firmware-specific extension
      (consistent with Mammotion using a customized/newer-than-public UM960 firmware).
    - minor: trailing `0` in `rtcm1074 com1 2 0` is almost certainly output offset/phase
      (period 2 s, offset 0); manual RTCM examples show only the single-rate form.
  Newest manual online: R1.16 (en.unicore.com; also R1.15). PDFs in this dir: R1.4, R1.13, R1.16.

  **Corroborated vs Unicore official base-station FAQ (2026-12-09, by claude)** — Unicore's
  FAQ gives the canonical base setup: `gpgga 1` → `mode base 60` (GGA pos type → 7) →
  `RTCM1005/1033/1074/1084/1094/1124 1` → `saveconfig`. The firmware follows this recipe as a
  production-tuned SUPERSET: same MSM4 set (1074/1084/1094/1124), same gpgga + saveconfig.
  Differences are sensible deployment choices, not anomalies:
    - uses RTCM1006 (ARP + antenna height) instead of FAQ's 1005 (ARP only).
    - tuned intervals (station info 10 s, MSM 2 s; alt MSM3 profile @4 s) vs FAQ's flat 1 Hz —
      bandwidth mgmt for the LoRa link to the rover.
    - adds unlog / versionb / signalgroup / RTCMB1CB2A / envinfob+agcb telemetry / PPS /
      baud-bump / standby beyond the minimal FAQ flow.
  Conclusion: firmware is doing textbook Unicore RTK base provisioning on the UM960.

## Files in `firmware-1.11.6.919-1.11.6.914/disasm_segments/`

Extracted ESP image segments from `ota_0_0x10000.bin` (same folder), with raw objdump disassembly
(caveat above applies — not reliable for exact operand/address extraction):
- `iram_init_0x40374000.bin` / `iram_init.asm`
- `iram_other_0x40376d18.bin` / `iram_other.asm`
- `irom_main_0x42000020.bin` / `irom_main.asm` (large, 17MB disassembly)
- `drom_data_0x3c110020.bin` — string/data segment, no disassembly (used to locate
  string literal addresses for cross-referencing)

## Open tasks

1. ~~Determine actual GPIO pins for the ESP32-S3↔UM960 UART~~ — DONE 2026-12-09 (Ghidra;
   UART2 TX=GPIO2 RX=GPIO1). Optionally physically verify with a multimeter/logic analyzer.
2. Optionally capture a longer serial window to see if `recv_rtcm_count` /
   `recv_rtk_data_count` / `baseStationQual` climb once the GNSS antenna has clear sky.
