// 2026-12-11 16:15 — created by Claude: Unicore UM960 driver for the Mammotion RTK310 board.
//  - UART2 TX=GPIO2 / RX=GPIO1, GPIO8 driven high, GPIO9 reset pulse, GPIO10 PPS
//    (all read from the stock firmware's rtk_unicore_init, see README.md)
//  - auto baud detection (stock firmware leaves COM1 at 460800, factory default is 115200)
//  - one stream parser for NMEA ($), Unicore ASCII replies ($command / #MSG) and RTCM3 (0xD3)
//  - NMEA formats checked against Unicore N4 Reference Commands Manual R1.16 §7.2/7.3
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "gnss.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "cJSON.h"
#include "sdkconfig.h"

static const char *TAG = "gnss";

#define UART_PORT   ((uart_port_t)CONFIG_GNSS_UART_NUM)
#define RX_BUF      (16 * 1024)
#define NMEA_LINE_MAX    512
#define RTCM_MAX    (1023 + 6)
#define MAX_SATS    160
#define MAX_SIG     4
#define NSYS        6
#define LOG_LINES   64
#define LOG_LEN     200

static const char *SYS_NAME[NSYS] = {"GPS", "GLONASS", "Galileo", "BeiDou", "QZSS", "NavIC"};

typedef struct {
    uint8_t sys, prn;
    int8_t  el;
    int16_t az;
    uint8_t nsig;
    char    sig[MAX_SIG];   // NMEA signal id (hex char), '0' if absent
    uint8_t snr[MAX_SIG];   // dB-Hz, 0 = not tracking
    int64_t seen_us;
} sat_t;

typedef struct {
    // link
    bool     link;
    int      baud;
    int64_t  last_valid_us;
    uint32_t lines_ok, bad_cs, bytes;
    char     version[160];
    // GGA / RMC / GSA / GST
    int      qual;            // GGA quality, -1 never seen
    char     utc[12], date[8];
    double   lat, lon, alt, sep;
    int      nsat_used;
    float    hdop, pdop, vdop;
    int      fix_dim;         // GSA 1/2/3
    float    age;             // differential age, -1 if empty
    int      stn_id;
    float    sig_lat, sig_lon, sig_alt; // GST
    bool     have_gst;
    float    speed_kn, course;
    char     rmc_mode;
    int64_t  gga_us;
    // satellites
    sat_t    sats[MAX_SATS];
    int      nsats;
    uint8_t  used[NSYS][32];
    uint8_t  nused[NSYS];
    int64_t  used_us[NSYS];
    // RTCM
    uint32_t rtcm_frames, rtcm_bytes, rtcm_crc_err;
    uint16_t rtcm_type[24];
    uint32_t rtcm_count[24];
    int      rtcm_ntypes;
    int64_t  rtcm_last_us;
} gnss_state_t;

static gnss_state_t S;
static gnss_cfg_t s_cfg = { .mode = GNSS_MODE_BASE_SURVEY, .survey_s = 60, .survey_dist_m = 0 };
static SemaphoreHandle_t s_mtx, s_tx_mtx;
static volatile bool s_reconfig;

// console log ring
static char     s_log[LOG_LINES][LOG_LEN];
static uint32_t s_log_seq[LOG_LINES];
static uint32_t s_seq;

// PPS
static volatile uint32_t s_pps_count;
static volatile int64_t  s_pps_us;

/* ---------------------------------------------------------------- helpers */

static void log_line(const char *prefix, const char *txt)
{
    // caller must hold s_mtx
    int i = s_seq % LOG_LINES;
    snprintf(s_log[i], LOG_LEN, "%s%s", prefix, txt);
    s_log_seq[i] = ++s_seq;
}

static void IRAM_ATTR pps_isr(void *arg)
{
    s_pps_count++;
    s_pps_us = esp_timer_get_time();
}

static uint32_t crc24q(const uint8_t *d, int n)
{
    uint32_t crc = 0;
    for (int i = 0; i < n; i++) {
        crc ^= (uint32_t)d[i] << 16;
        for (int b = 0; b < 8; b++) {
            crc <<= 1;
            if (crc & 0x1000000) crc ^= 0x1864CFB;
        }
    }
    return crc & 0xFFFFFF;
}

static int talker_sys(const char *t)
{
    if (!strncmp(t, "GP", 2)) return 0;
    if (!strncmp(t, "GL", 2)) return 1;
    if (!strncmp(t, "GA", 2)) return 2;
    if (!strncmp(t, "GB", 2) || !strncmp(t, "BD", 2)) return 3;
    if (!strncmp(t, "GQ", 2) || !strncmp(t, "QZ", 2)) return 4;
    if (!strncmp(t, "GI", 2) || !strncmp(t, "IR", 2)) return 5;
    return -1;  // GN = combined
}

// NMEA ddmm.mmmm -> degrees
static double nmea_deg(const char *v, const char *hemi)
{
    if (!v || !*v) return NAN;
    double x = atof(v);
    int d = (int)(x / 100);
    double deg = d + (x - d * 100) / 60.0;
    if (hemi && (*hemi == 'S' || *hemi == 'W')) deg = -deg;
    return deg;
}

// split in place on ','; strips "*hh". returns field count
static int split(char *s, char **f, int max)
{
    char *star = strchr(s, '*');
    if (star) *star = 0;
    int n = 0;
    f[n++] = s;
    for (char *p = s; *p && n < max; p++) {
        if (*p == ',') { *p = 0; f[n++] = p + 1; }
    }
    return n;
}

static bool nmea_checksum_ok(const char *line)
{
    const char *star = strrchr(line, '*');
    if (!star || strlen(star) < 3) return false;
    uint8_t cs = 0;
    for (const char *p = line + 1; p < star; p++) cs ^= (uint8_t)*p;
    return cs == (uint8_t)strtol(star + 1, NULL, 16);
}

/* ---------------------------------------------------------------- NMEA handlers */

static sat_t *sat_get(int sys, int prn)
{
    for (int i = 0; i < S.nsats; i++)
        if (S.sats[i].sys == sys && S.sats[i].prn == prn) return &S.sats[i];
    if (S.nsats >= MAX_SATS) return NULL;
    sat_t *s = &S.sats[S.nsats++];
    memset(s, 0, sizeof(*s));
    s->sys = sys; s->prn = prn;
    return s;
}

static void on_gsv(int sys, char **f, int n)
{
    if (sys < 0 || n < 4) return;
    int body = n - 4;
    char sig = '0';
    if (body % 4 == 1) { sig = f[n - 1][0] ? f[n - 1][0] : '0'; body--; }
    int64_t now = esp_timer_get_time();
    for (int k = 0; k + 4 <= body; k += 4) {
        if (!f[4 + k][0]) continue;
        int prn = atoi(f[4 + k]);
        sat_t *s = sat_get(sys, prn);
        if (!s) return;
        s->el = f[5 + k][0] ? atoi(f[5 + k]) : -99;
        s->az = f[6 + k][0] ? atoi(f[6 + k]) : -1;
        int snr = f[7 + k][0] ? atoi(f[7 + k]) : 0;
        int j;
        for (j = 0; j < s->nsig; j++) if (s->sig[j] == sig) break;
        if (j == s->nsig && s->nsig < MAX_SIG) s->nsig++;
        if (j < MAX_SIG) { s->sig[j] = sig; s->snr[j] = snr; }
        s->seen_us = now;
    }
}

static void on_gsa(int talker, char **f, int n)
{
    if (n < 18) return;
    int sys = talker;
    if (n >= 19 && f[18][0]) {
        int id = (int)strtol(f[18], NULL, 16);   // NMEA 4.11 system id: 1=GPS..6=NavIC
        if (id >= 1 && id <= 6) sys = id - 1;
    }
    S.fix_dim = atoi(f[2]);
    S.pdop = atof(f[15]); S.hdop = atof(f[16]); S.vdop = atof(f[17]);
    if (sys < 0) return;
    int64_t now = esp_timer_get_time();
    if (now - S.used_us[sys] > 300000) S.nused[sys] = 0;   // new epoch for this system
    S.used_us[sys] = now;
    for (int i = 3; i <= 14; i++) {
        if (f[i][0] && S.nused[sys] < 32) S.used[sys][S.nused[sys]++] = atoi(f[i]);
    }
}

static void on_gga(char **f, int n)
{
    if (n < 14) return;
    snprintf(S.utc, sizeof S.utc, "%s", f[1]);
    S.lat = nmea_deg(f[2], f[3]);
    S.lon = nmea_deg(f[4], f[5]);
    S.qual = f[6][0] ? atoi(f[6]) : 0;
    S.nsat_used = atoi(f[7]);
    if (f[8][0]) S.hdop = atof(f[8]);
    S.alt = f[9][0] ? atof(f[9]) : NAN;
    S.sep = f[11][0] ? atof(f[11]) : NAN;
    S.age = f[13][0] ? atof(f[13]) : -1;
    S.stn_id = (n > 14 && f[14][0]) ? atoi(f[14]) : -1;
    S.gga_us = esp_timer_get_time();
}

static void on_rmc(char **f, int n)
{
    if (n < 10) return;
    S.speed_kn = atof(f[7]);
    S.course = atof(f[8]);
    snprintf(S.date, sizeof S.date, "%s", f[9]);
    S.rmc_mode = (n > 12 && f[12][0]) ? f[12][0] : '?';
}

static void on_gst(char **f, int n)
{
    if (n < 9) return;
    S.sig_lat = atof(f[6]); S.sig_lon = atof(f[7]); S.sig_alt = atof(f[8]);
    S.have_gst = true;
}

static void handle_line(char *line)
{
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (line[0] == '#') {                               // Unicore ASCII log (e.g. #VERSIONA)
        S.last_valid_us = now; S.lines_ok++;
        if (!strncmp(line, "#VERSIONA", 9)) snprintf(S.version, sizeof S.version, "%s", line);
        log_line("< ", line);
    } else if (!strncmp(line, "$command", 8) || !strncmp(line, "$KMD", 4)) {  // command reply
        S.last_valid_us = now; S.lines_ok++;
        log_line("< ", line);
    } else if (line[0] == '$' && strlen(line) > 6) {
        if (!nmea_checksum_ok(line)) { S.bad_cs++; goto out; }
        S.last_valid_us = now; S.lines_ok++;
        char tk[3] = { line[1], line[2], 0 };
        char typ[4] = { line[3], line[4], line[5], 0 };
        char *f[48];
        int n = split(line, f, 48);
        int sys = talker_sys(tk);
        if      (!strcmp(typ, "GSV")) on_gsv(sys, f, n);
        else if (!strcmp(typ, "GSA")) on_gsa(sys, f, n);
        else if (!strcmp(typ, "GGA")) on_gga(f, n);
        else if (!strcmp(typ, "RMC")) on_rmc(f, n);
        else if (!strcmp(typ, "GST")) on_gst(f, n);
    } else {
        log_line("< ", line);
    }
out:
    xSemaphoreGive(s_mtx);
}

static void handle_rtcm(const uint8_t *p, int len)
{
    int body = len - 6;
    if (crc24q(p, len - 3) != (uint32_t)((p[len - 3] << 16) | (p[len - 2] << 8) | p[len - 1])) {
        xSemaphoreTake(s_mtx, portMAX_DELAY); S.rtcm_crc_err++; xSemaphoreGive(s_mtx);
        return;
    }
    uint16_t type = body >= 2 ? ((p[3] << 4) | (p[4] >> 4)) : 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    S.rtcm_frames++; S.rtcm_bytes += len;
    S.rtcm_last_us = S.last_valid_us = esp_timer_get_time();
    int i;
    for (i = 0; i < S.rtcm_ntypes; i++) if (S.rtcm_type[i] == type) break;
    if (i == S.rtcm_ntypes && S.rtcm_ntypes < 24) S.rtcm_type[S.rtcm_ntypes++] = type;
    if (i < 24) S.rtcm_count[i]++;
    xSemaphoreGive(s_mtx);
    // TODO next step: forward p/len to an NTRIP server / TCP client / LoRa here.
}

/* ---------------------------------------------------------------- stream parser */

static enum { P_IDLE, P_LINE, P_RTCM } s_ps;
static char    s_line[NMEA_LINE_MAX];
static int     s_ll;
static uint8_t s_rtcm[RTCM_MAX];
static int     s_rl, s_rneed;

static void parse_byte(uint8_t c)
{
again:
    switch (s_ps) {
    case P_IDLE:
        if (c == '$' || c == '#') { s_ps = P_LINE; s_ll = 0; s_line[s_ll++] = c; }
        else if (c == 0xD3) { s_ps = P_RTCM; s_rl = 0; s_rtcm[s_rl++] = c; s_rneed = 3; }
        break;
    case P_LINE:
        if (c == '\n' || c == '\r') {
            if (s_ll > 1) { s_line[s_ll] = 0; handle_line(s_line); }
            s_ps = P_IDLE;
        } else if (c < 0x20 || c > 0x7e || s_ll >= NMEA_LINE_MAX - 1) {
            s_ps = P_IDLE;          // binary garbage inside a line: resync on this byte
            goto again;
        } else {
            s_line[s_ll++] = c;
        }
        break;
    case P_RTCM:
        s_rtcm[s_rl++] = c;
        if (s_rl == 3) {
            if (s_rtcm[1] & 0xFC) { s_ps = P_IDLE; break; }     // reserved bits must be 0
            s_rneed = (((s_rtcm[1] & 3) << 8) | s_rtcm[2]) + 6;
        }
        if (s_rl >= 3 && s_rl >= s_rneed) { handle_rtcm(s_rtcm, s_rl); s_ps = P_IDLE; }
        break;
    }
}

static void pump(int ms)
{
    static uint8_t buf[1024];
    int64_t end = esp_timer_get_time() + (int64_t)ms * 1000;
    do {
        int n = uart_read_bytes(UART_PORT, buf, sizeof buf, pdMS_TO_TICKS(20));
        if (n > 0) {
            S.bytes += n;
            for (int i = 0; i < n; i++) parse_byte(buf[i]);
        }
    } while (esp_timer_get_time() < end);
}

/* ---------------------------------------------------------------- commands */

bool gnss_send_cmd(const char *cmd)
{
    if (!s_tx_mtx) return false;
    xSemaphoreTake(s_tx_mtx, portMAX_DELAY);
    uart_write_bytes(UART_PORT, cmd, strlen(cmd));
    uart_write_bytes(UART_PORT, "\r\n", 2);
    xSemaphoreGive(s_tx_mtx);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    log_line("> ", cmd);
    xSemaphoreGive(s_mtx);
    ESP_LOGI(TAG, "> %s", cmd);
    return true;
}

static void cmd_wait(const char *cmd)
{
    gnss_send_cmd(cmd);
    pump(150);
}

static void apply_config(void)
{
    char b[128];
    cmd_wait("unlog");
    cmd_wait("gpgga 1");
    cmd_wait("gprmc 1");
    cmd_wait("gpgsa 1");
    cmd_wait("gpgsv 1");
    cmd_wait("gpgst 1");
    switch (s_cfg.mode) {
    case GNSS_MODE_ROVER:
        cmd_wait("mode rover survey");
        break;
    case GNSS_MODE_BASE_SURVEY:
        if (s_cfg.survey_dist_m > 0)
            snprintf(b, sizeof b, "mode base time %u %.1f", s_cfg.survey_s, s_cfg.survey_dist_m);
        else
            snprintf(b, sizeof b, "mode base time %u", s_cfg.survey_s);
        cmd_wait(b);
        break;
    case GNSS_MODE_BASE_FIXED:
        snprintf(b, sizeof b, "mode base %.11f %.11f %.4f", s_cfg.lat, s_cfg.lon, s_cfg.hgt);
        cmd_wait(b);
        break;
    }
    if (s_cfg.mode != GNSS_MODE_ROVER) {
        // same message set as Unicore's base FAQ / stock firmware (1006 instead of 1005)
        cmd_wait("rtcm1006 10");
        cmd_wait("rtcm1033 10");
        cmd_wait("rtcm1074 1");
        cmd_wait("rtcm1084 1");
        cmd_wait("rtcm1094 1");
        cmd_wait("rtcm1124 1");
    }
    cmd_wait("versiona");
}

static bool detect_baud(void)
{
    static const int bauds[] = {460800, 115200, 230400, 921600, 9600, 38400};
    for (int i = 0; i < (int)(sizeof bauds / sizeof bauds[0]); i++) {
        uart_set_baudrate(UART_PORT, bauds[i]);
        uart_flush_input(UART_PORT);
        s_ps = P_IDLE;
        uint32_t before = S.lines_ok + S.rtcm_frames;
        gnss_send_cmd("versiona");
        pump(1500);
        if (S.lines_ok + S.rtcm_frames - before >= 1) {
            S.baud = bauds[i];
            ESP_LOGI(TAG, "UM960 answers at %d baud", bauds[i]);
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            char m[48]; snprintf(m, sizeof m, "link up at %d baud", bauds[i]);
            log_line("* ", m);
            xSemaphoreGive(s_mtx);
            return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- NVS cfg */

static void cfg_load(void)
{
    nvs_handle_t h;
    if (nvs_open("gnss", NVS_READONLY, &h) != ESP_OK) return;
    size_t sz = sizeof s_cfg;
    gnss_cfg_t c;
    if (nvs_get_blob(h, "cfg", &c, &sz) == ESP_OK && sz == sizeof c) s_cfg = c;
    nvs_close(h);
}

void gnss_get_cfg(gnss_cfg_t *out) { *out = s_cfg; }

bool gnss_set_cfg(const gnss_cfg_t *cfg)
{
    if (cfg->mode > GNSS_MODE_BASE_FIXED) return false;
    if (cfg->mode == GNSS_MODE_BASE_SURVEY && (cfg->survey_s < 1 || cfg->survey_s > 3600 ||
        cfg->survey_dist_m < 0 || cfg->survey_dist_m > 10)) return false;
    if (cfg->mode == GNSS_MODE_BASE_FIXED && (fabs(cfg->lat) > 90 || fabs(cfg->lon) > 180 ||
        fabs(cfg->hgt) > 30000)) return false;
    s_cfg = *cfg;
    nvs_handle_t h;
    if (nvs_open("gnss", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "cfg", &s_cfg, sizeof s_cfg);
        nvs_commit(h);
        nvs_close(h);
    }
    s_reconfig = true;
    return true;
}

/* ---------------------------------------------------------------- task */

static void hw_init(void)
{
    if (CONFIG_GNSS_EN_GPIO >= 0) {
        gpio_config_t c = { .pin_bit_mask = 1ULL << CONFIG_GNSS_EN_GPIO,
                            .mode = GPIO_MODE_OUTPUT, .pull_up_en = 1 };
        gpio_config(&c);
        gpio_set_level(CONFIG_GNSS_EN_GPIO, 1);
    }
    if (CONFIG_GNSS_RESET_GPIO >= 0) {
        gpio_config_t c = { .pin_bit_mask = 1ULL << CONFIG_GNSS_RESET_GPIO,
                            .mode = GPIO_MODE_OUTPUT, .pull_up_en = 1 };
        gpio_config(&c);
#if CONFIG_GNSS_RESET_ON_BOOT
        gpio_set_level(CONFIG_GNSS_RESET_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(200));
#endif
        gpio_set_level(CONFIG_GNSS_RESET_GPIO, 1);
    }
    if (CONFIG_GNSS_PPS_GPIO >= 0) {
        gpio_config_t c = { .pin_bit_mask = 1ULL << CONFIG_GNSS_PPS_GPIO,
                            .mode = GPIO_MODE_INPUT, .pull_up_en = 1,
                            .intr_type = GPIO_INTR_POSEDGE };
        gpio_config(&c);
        gpio_install_isr_service(0);
        gpio_isr_handler_add(CONFIG_GNSS_PPS_GPIO, pps_isr, NULL);
    }
    uart_config_t uc = {
        .baud_rate = 115200, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(UART_PORT, RX_BUF, 2048, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_PORT, &uc));
    ESP_ERROR_CHECK(uart_set_pin(UART_PORT, CONFIG_GNSS_TX_GPIO, CONFIG_GNSS_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    // UM960 boot time after reset (stock fw waits 500 ticks after releasing reset)
    vTaskDelay(pdMS_TO_TICKS(1500));
}

static void gnss_task(void *arg)
{
    hw_init();
    for (;;) {
        S.link = false;
        while (!detect_baud()) {
            ESP_LOGW(TAG, "UM960 not answering on any baud rate, retrying");
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
        S.link = true;
        apply_config();
        s_reconfig = false;
        for (;;) {
            pump(200);
            if (s_reconfig) { s_reconfig = false; apply_config(); }
            if (esp_timer_get_time() - S.last_valid_us > 5000000) {
                ESP_LOGW(TAG, "no data from UM960 for 5 s, re-detecting");
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                log_line("* ", "link lost, re-detecting baud");
                xSemaphoreGive(s_mtx);
                break;
            }
            // expire satellites not reported for 5 s
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            int64_t now = esp_timer_get_time();
            for (int i = 0; i < S.nsats;) {
                if (now - S.sats[i].seen_us > 5000000) S.sats[i] = S.sats[--S.nsats];
                else i++;
            }
            xSemaphoreGive(s_mtx);
        }
    }
}

void gnss_start(void)
{
    memset(&S, 0, sizeof S);
    S.qual = -1;
    s_mtx = xSemaphoreCreateMutex();
    s_tx_mtx = xSemaphoreCreateMutex();
    cfg_load();
    // core 1: keeps NMEA/RTCM parsing away from WiFi/lwIP on core 0
    xTaskCreatePinnedToCore(gnss_task, "gnss", 6144, NULL, 10, NULL, 1);
}

int gnss_fix_quality(void)
{
    if (!S.link || esp_timer_get_time() - S.last_valid_us > 5000000) return -1;
    if (esp_timer_get_time() - S.gga_us > 3000000) return 0;
    return S.qual < 0 ? 0 : S.qual;
}

/* ---------------------------------------------------------------- JSON */

static const char *qual_text(int q)
{
    // GGA quality per Unicore N4 manual Table 7-18
    switch (q) {
    case 0: return "No fix";
    case 1: return "Single (autonomous)";
    case 2: return "DGPS";
    case 3: return "PPS";
    case 4: return "RTK fixed";
    case 5: return "RTK float";
    case 6: return "Dead reckoning";
    case 7: return "Base (fixed position)";
    case 8: return "Simulator";
    default: return "—";
    }
}

static void num_or_null(cJSON *o, const char *k, double v)
{
    if (isnan(v)) cJSON_AddNullToObject(o, k); else cJSON_AddNumberToObject(o, k, v);
}

char *gnss_status_json(void)
{
    cJSON *r = cJSON_CreateObject();
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_mtx, portMAX_DELAY);

    cJSON *l = cJSON_AddObjectToObject(r, "link");
    cJSON_AddBoolToObject(l, "up", gnss_fix_quality() >= 0);
    cJSON_AddNumberToObject(l, "baud", S.baud);
    cJSON_AddNumberToObject(l, "bytes", S.bytes);
    cJSON_AddNumberToObject(l, "lines", S.lines_ok);
    cJSON_AddNumberToObject(l, "bad_cs", S.bad_cs);
    cJSON_AddStringToObject(l, "version", S.version);

    cJSON *f = cJSON_AddObjectToObject(r, "fix");
    int q = gnss_fix_quality();
    cJSON_AddNumberToObject(f, "qual", q);
    cJSON_AddStringToObject(f, "qual_text", q < 0 ? "No GNSS link" : qual_text(q));
    cJSON_AddNumberToObject(f, "dim", S.fix_dim);
    cJSON_AddStringToObject(f, "utc", S.utc);
    cJSON_AddStringToObject(f, "date", S.date);
    num_or_null(f, "lat", S.lat);
    num_or_null(f, "lon", S.lon);
    num_or_null(f, "alt", S.alt);
    num_or_null(f, "sep", S.sep);
    cJSON_AddNumberToObject(f, "used", S.nsat_used);
    cJSON_AddNumberToObject(f, "hdop", S.hdop);
    cJSON_AddNumberToObject(f, "pdop", S.pdop);
    cJSON_AddNumberToObject(f, "vdop", S.vdop);
    cJSON_AddNumberToObject(f, "age", S.age);
    cJSON_AddNumberToObject(f, "stn", S.stn_id);
    if (S.have_gst) {
        cJSON_AddNumberToObject(f, "sig_lat", S.sig_lat);
        cJSON_AddNumberToObject(f, "sig_lon", S.sig_lon);
        cJSON_AddNumberToObject(f, "sig_alt", S.sig_alt);
    }
    cJSON_AddNumberToObject(f, "speed_kn", S.speed_kn);
    cJSON_AddNumberToObject(f, "course", S.course);
    char m[2] = { S.rmc_mode ? S.rmc_mode : '?', 0 };
    cJSON_AddStringToObject(f, "rmc_mode", m);

    // satellites: [sys, prn, el, az, used, [[sig, snr], ...]]
    cJSON *sa = cJSON_AddArrayToObject(r, "sats");
    for (int i = 0; i < S.nsats; i++) {
        sat_t *s = &S.sats[i];
        bool used = false;
        if (now - S.used_us[s->sys] < 3000000)
            for (int k = 0; k < S.nused[s->sys]; k++) if (S.used[s->sys][k] == s->prn) used = true;
        cJSON *e = cJSON_CreateArray();
        cJSON_AddItemToArray(e, cJSON_CreateString(SYS_NAME[s->sys]));
        cJSON_AddItemToArray(e, cJSON_CreateNumber(s->prn));
        cJSON_AddItemToArray(e, cJSON_CreateNumber(s->el));
        cJSON_AddItemToArray(e, cJSON_CreateNumber(s->az));
        cJSON_AddItemToArray(e, cJSON_CreateBool(used));
        cJSON *sg = cJSON_CreateArray();
        for (int k = 0; k < s->nsig; k++) {
            cJSON *p = cJSON_CreateArray();
            char id[2] = { s->sig[k], 0 };
            cJSON_AddItemToArray(p, cJSON_CreateString(id));
            cJSON_AddItemToArray(p, cJSON_CreateNumber(s->snr[k]));
            cJSON_AddItemToArray(sg, p);
        }
        cJSON_AddItemToArray(e, sg);
        cJSON_AddItemToArray(sa, e);
    }

    cJSON *rt = cJSON_AddObjectToObject(r, "rtcm");
    cJSON_AddNumberToObject(rt, "frames", S.rtcm_frames);
    cJSON_AddNumberToObject(rt, "bytes", S.rtcm_bytes);
    cJSON_AddNumberToObject(rt, "crc_err", S.rtcm_crc_err);
    cJSON_AddNumberToObject(rt, "age_ms", S.rtcm_last_us ? (now - S.rtcm_last_us) / 1000 : -1);
    cJSON *ty = cJSON_AddArrayToObject(rt, "types");
    for (int i = 0; i < S.rtcm_ntypes; i++) {
        cJSON *p = cJSON_CreateArray();
        cJSON_AddItemToArray(p, cJSON_CreateNumber(S.rtcm_type[i]));
        cJSON_AddItemToArray(p, cJSON_CreateNumber(S.rtcm_count[i]));
        cJSON_AddItemToArray(ty, p);
    }
    xSemaphoreGive(s_mtx);

    cJSON *pp = cJSON_AddObjectToObject(r, "pps");
    cJSON_AddNumberToObject(pp, "count", s_pps_count);
    cJSON_AddNumberToObject(pp, "age_ms", s_pps_us ? (now - s_pps_us) / 1000 : -1);

    cJSON *c = cJSON_AddObjectToObject(r, "cfg");
    cJSON_AddNumberToObject(c, "mode", s_cfg.mode);
    cJSON_AddNumberToObject(c, "survey_s", s_cfg.survey_s);
    cJSON_AddNumberToObject(c, "survey_dist_m", s_cfg.survey_dist_m);
    cJSON_AddNumberToObject(c, "lat", s_cfg.lat);
    cJSON_AddNumberToObject(c, "lon", s_cfg.lon);
    cJSON_AddNumberToObject(c, "hgt", s_cfg.hgt);

    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

char *gnss_log_json(uint32_t since)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(r, "lines");
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint32_t first = s_seq > LOG_LINES ? s_seq - LOG_LINES + 1 : 1;
    if (since + 1 > first) first = since + 1;
    for (uint32_t q = first; q <= s_seq; q++)
        cJSON_AddItemToArray(a, cJSON_CreateString(s_log[(q - 1) % LOG_LINES]));
    cJSON_AddNumberToObject(r, "seq", s_seq);
    xSemaphoreGive(s_mtx);
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}
