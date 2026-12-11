# 2026-12-11 16:15 — created by Claude: top-level ESP-IDF project for running the
# Mammotion RTK310/MN320 base-station board (ESP32-S3 + Unicore UM960) on custom firmware.
cmake_minimum_required(VERSION 3.16)
set(PROJECT_VER "0.1.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(mammotion_rtk_rover)
