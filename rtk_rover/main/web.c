// 2026-12-11 16:15 — created by Claude: HTTP server — status page, JSON API, WiFi setup,
// UM960 command console, mode config, LED identify and web OTA (with project-name check).
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "web.h"
#include "gnss.h"
#include "led.h"
#include "wifi_mgr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static esp_err_t send_json(httpd_req_t *r, char *json)   // takes ownership
{
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(r, json ? json : "{}");
    free(json);
    return e;
}

static esp_err_t ok(httpd_req_t *r) { return httpd_resp_sendstr(r, "{\"ok\":true}"); }

// reads whole (small) body; caller frees
static char *read_body(httpd_req_t *r, size_t max)
{
    if (r->content_len == 0 || r->content_len > max) return NULL;
    char *b = malloc(r->content_len + 1);
    if (!b) return NULL;
    size_t got = 0;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, b + got, r->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) { free(b); return NULL; }
        got += n;
    }
    b[got] = 0;
    return b;
}

static void reboot_later(void *arg) { vTaskDelay(pdMS_TO_TICKS(1000)); esp_restart(); }

/* ------------------------------------------------------------ pages */

static esp_err_t h_index(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_send(r, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t h_status(httpd_req_t *r)
{
    char *g = gnss_status_json();
    char *w = wifi_mgr_status_json();
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    char sys[256];
    snprintf(sys, sizeof sys,
             "{\"fw\":\"%s\",\"idf\":\"%s\",\"built\":\"%s %s\",\"part\":\"%s\","
             "\"uptime\":%lld,\"heap\":%u,\"heap_min\":%u}",
             d->version, d->idf_ver, d->date, d->time, run ? run->label : "?",
             esp_timer_get_time() / 1000000, (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size());
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(r, "{\"gnss\":");
    httpd_resp_sendstr_chunk(r, g ? g : "{}");
    httpd_resp_sendstr_chunk(r, ",\"wifi\":");
    httpd_resp_sendstr_chunk(r, w ? w : "{}");
    httpd_resp_sendstr_chunk(r, ",\"sys\":");
    httpd_resp_sendstr_chunk(r, sys);
    httpd_resp_sendstr_chunk(r, "}");
    free(g); free(w);
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t h_log(httpd_req_t *r)
{
    char q[32], v[12];
    uint32_t since = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK &&
        httpd_query_key_value(q, "since", v, sizeof v) == ESP_OK) since = strtoul(v, NULL, 10);
    return send_json(r, gnss_log_json(since));
}

/* ------------------------------------------------------------ GNSS control */

static esp_err_t h_cmd(httpd_req_t *r)
{
    char *b = read_body(r, 200);
    if (!b) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "body 1..200 bytes");
    for (char *p = b; *p; p++) if (*p == '\r' || *p == '\n') *p = ' ';   // one command only
    gnss_send_cmd(b);
    free(b);
    return ok(r);
}

static esp_err_t h_mode(httpd_req_t *r)
{
    char *b = read_body(r, 512);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    free(b);
    if (!j) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "bad json");
    gnss_cfg_t c;
    gnss_get_cfg(&c);
    cJSON *x;
    if ((x = cJSON_GetObjectItem(j, "mode")) && cJSON_IsNumber(x)) c.mode = x->valueint;
    if ((x = cJSON_GetObjectItem(j, "survey_s")) && cJSON_IsNumber(x)) c.survey_s = x->valueint;
    if ((x = cJSON_GetObjectItem(j, "survey_dist_m")) && cJSON_IsNumber(x)) c.survey_dist_m = x->valuedouble;
    if ((x = cJSON_GetObjectItem(j, "lat")) && cJSON_IsNumber(x)) c.lat = x->valuedouble;
    if ((x = cJSON_GetObjectItem(j, "lon")) && cJSON_IsNumber(x)) c.lon = x->valuedouble;
    if ((x = cJSON_GetObjectItem(j, "hgt")) && cJSON_IsNumber(x)) c.hgt = x->valuedouble;
    cJSON_Delete(j);
    if (!gnss_set_cfg(&c)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "value out of range");
    return ok(r);
}

static esp_err_t h_led(httpd_req_t *r)
{
    char q[32], v[8];
    if (httpd_req_get_url_query_str(r, q, sizeof q) != ESP_OK ||
        httpd_query_key_value(q, "gpio", v, sizeof v) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "gpio=");
    int g = atoi(v);
    if (g != CONFIG_LED_RED_GPIO && g != CONFIG_LED_GREEN_GPIO && g != CONFIG_LED_BLUE_GPIO)
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "not an LED gpio");
    led_test_gpio(g, 3);
    return ok(r);
}

/* ------------------------------------------------------------ WiFi */

static esp_err_t h_scan(httpd_req_t *r) { return send_json(r, wifi_mgr_scan_json()); }

static esp_err_t h_wifi(httpd_req_t *r)
{
    char *b = read_body(r, 256);
    cJSON *j = b ? cJSON_Parse(b) : NULL;
    free(b);
    cJSON *s = j ? cJSON_GetObjectItem(j, "ssid") : NULL, *p = j ? cJSON_GetObjectItem(j, "pass") : NULL;
    if (!cJSON_IsString(s) || !s->valuestring[0] || strlen(s->valuestring) > 32 ||
        (p && (!cJSON_IsString(p) || strlen(p->valuestring) > 64))) {
        cJSON_Delete(j);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "ssid 1..32, pass 0..64");
    }
    wifi_mgr_save(s->valuestring, p ? p->valuestring : "");
    cJSON_Delete(j);
    return ok(r);
}

static esp_err_t h_forget(httpd_req_t *r)
{
    ok(r);
    wifi_mgr_forget();   // reboots
    return ESP_OK;
}

static esp_err_t h_reboot(httpd_req_t *r)
{
    ok(r);
    xTaskCreate(reboot_later, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/* ------------------------------------------------------------ OTA */

static esp_err_t h_ota(httpd_req_t *r)
{
    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    if (!dst) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
    if (r->content_len == 0 || r->content_len > dst->size)
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "bad image size");

    ESP_LOGI(TAG, "OTA: %u bytes -> %s", (unsigned)r->content_len, dst->label);
    char *buf = malloc(4096);
    if (!buf) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    esp_ota_handle_t h = 0;
    bool begun = false;
    size_t got = 0;
    const char *err = NULL;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, buf, (r->content_len - got > 4096 ? 4096 : r->content_len - got));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) { err = "receive failed"; break; }
        if (!begun) {
            // first chunk: check it is an app image built from this project
            size_t off = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
            if (n < (int)(off + sizeof(esp_app_desc_t)) || (uint8_t)buf[0] != ESP_IMAGE_HEADER_MAGIC) {
                err = "not an ESP32 app image (.bin)"; break;
            }
            const esp_app_desc_t *nd = (const esp_app_desc_t *)(buf + off);
            if (nd->magic_word != ESP_APP_DESC_MAGIC_WORD ||
                strcmp(nd->project_name, esp_app_get_description()->project_name)) {
                err = "image is not a mammotion_rtk_rover build"; break;
            }
            if (esp_ota_begin(dst, OTA_SIZE_UNKNOWN, &h) != ESP_OK) { err = "ota_begin failed"; break; }
            begun = true;
        }
        if (esp_ota_write(h, buf, n) != ESP_OK) { err = "flash write failed"; break; }
        got += n;
    }
    free(buf);
    if (!err && esp_ota_end(h) != ESP_OK) err = "image verification failed";
    else if (err && begun) esp_ota_abort(h);
    if (!err && esp_ota_set_boot_partition(dst) != ESP_OK) err = "set boot partition failed";
    if (err) {
        ESP_LOGE(TAG, "OTA failed: %s", err);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, err);
    }
    ESP_LOGI(TAG, "OTA ok, rebooting into %s", dst->label);
    httpd_resp_sendstr(r, "{\"ok\":true}");
    xTaskCreate(reboot_later, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/* ------------------------------------------------------------ captive portal */

static esp_err_t h_404(httpd_req_t *r, httpd_err_code_t code)
{
    if (wifi_mgr_is_ap_active()) {
        // captive-portal probes (generate_204, hotspot-detect.html, ...) -> setup page
        httpd_resp_set_status(r, "302 Found");
        httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
        return httpd_resp_send(r, NULL, 0);
    }
    return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "not found");
}

void web_start(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.max_uri_handlers = 20;
    c.stack_size = 8192;
    c.lru_purge_enable = true;
    c.core_id = 0;
    c.recv_wait_timeout = 15;
    httpd_handle_t s;
    if (httpd_start(&s, &c) != ESP_OK) { ESP_LOGE(TAG, "httpd_start failed"); return; }
    const httpd_uri_t u[] = {
        { .uri = "/", .method = HTTP_GET, .handler = h_index },
        { .uri = "/api/status", .method = HTTP_GET, .handler = h_status },
        { .uri = "/api/log", .method = HTTP_GET, .handler = h_log },
        { .uri = "/api/cmd", .method = HTTP_POST, .handler = h_cmd },
        { .uri = "/api/mode", .method = HTTP_POST, .handler = h_mode },
        { .uri = "/api/led", .method = HTTP_POST, .handler = h_led },
        { .uri = "/api/scan", .method = HTTP_GET, .handler = h_scan },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi },
        { .uri = "/api/forget", .method = HTTP_POST, .handler = h_forget },
        { .uri = "/api/reboot", .method = HTTP_POST, .handler = h_reboot },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = h_ota },
    };
    for (size_t i = 0; i < sizeof u / sizeof u[0]; i++) httpd_register_uri_handler(s, &u[i]);
    httpd_register_err_handler(s, HTTPD_404_NOT_FOUND, h_404);
    ESP_LOGI(TAG, "web server up");
}
