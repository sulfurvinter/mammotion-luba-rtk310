#!/usr/bin/env bash
# 2026-12-11 16:15 — created by Claude: build (all cores) and optionally flash over native USB.
# Usage: ./buildflash.sh            build only
#        ./buildflash.sh flash      build + flash app (keeps NVS / WiFi settings)
#        ./buildflash.sh first      FIRST flash over the stock Mammotion firmware: erase-flash + flash
#        ./buildflash.sh monitor    serial monitor (console is on USB Serial/JTAG)
set -e
cd "$(dirname "$0")"
. ~/esp/esp-idf/export.sh >/dev/null
PORT=${PORT:-/dev/ttyACM0}
idf.py build -- -j"$(nproc)" 2>/dev/null || idf.py build
case "$1" in
  flash)   idf.py -p "$PORT" flash monitor ;;
  first)   echo "This ERASES the stock Mammotion firmware, fctry (cloud keys) and NVS."
           echo "Backup: ../mammotion/rtk310-mn320_rtk_v04/firmware-1.11.6.919-1.11.6.914/full_flash_used_flash_0x0.bin"
           read -rp "Type YES to continue: " a; [ "$a" = YES ] || exit 1
           idf.py -p "$PORT" erase-flash flash monitor ;;
  monitor) idf.py -p "$PORT" monitor ;;
esac
