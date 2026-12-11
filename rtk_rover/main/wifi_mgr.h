// 2026-12-11 16:15 — created by Claude: WiFi manager (STA with setup-AP + captive portal fallback).
#pragma once
#include <stdbool.h>

void wifi_mgr_start(void);
bool wifi_mgr_is_ap_active(void);
bool wifi_mgr_sta_connected(void);
void wifi_mgr_save(const char *ssid, const char *pass);  // saves and reconnects
void wifi_mgr_forget(void);                              // erase creds + reboot to setup AP
char *wifi_mgr_status_json(void);                        // malloc'd
char *wifi_mgr_scan_json(void);                          // malloc'd, blocking ~2-3 s
