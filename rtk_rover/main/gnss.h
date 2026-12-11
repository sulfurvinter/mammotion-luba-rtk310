// 2026-12-11 16:15 — created by Claude: UM960 GNSS driver interface (UART, NMEA/RTCM parser, modes).
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    GNSS_MODE_ROVER = 0,        // MODE ROVER SURVEY, no RTCM out
    GNSS_MODE_BASE_SURVEY = 1,  // MODE BASE TIME <s> [dist] + RTCM out
    GNSS_MODE_BASE_FIXED = 2,   // MODE BASE <lat> <lon> <hgt> + RTCM out
} gnss_mode_t;

typedef struct {
    gnss_mode_t mode;
    uint16_t survey_s;          // 1..3600
    float survey_dist_m;        // 0..10 (0 = always re-survey)
    double lat, lon, hgt;       // fixed-base coordinates (deg, deg, m)
} gnss_cfg_t;

void gnss_start(void);                         // spawns task on core 1
bool gnss_send_cmd(const char *cmd);           // raw Unicore command (no CRLF needed)
void gnss_get_cfg(gnss_cfg_t *out);
bool gnss_set_cfg(const gnss_cfg_t *cfg);      // stores in NVS + applies
char *gnss_status_json(void);                  // malloc'd JSON, caller frees
char *gnss_log_json(uint32_t since);           // console lines with seq > since
int  gnss_fix_quality(void);                   // GGA quality, -1 = no GNSS link
