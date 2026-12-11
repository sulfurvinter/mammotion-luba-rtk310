// 2026-12-11 16:15 — created by Claude: WiFi manager.
//  - credentials in NVS namespace "wifimgr" (WiFi driver storage set to RAM)
//  - boot: STA if credentials exist; if no IP within 20 s (or none stored) the setup AP
//    "MammotionRTK-XXXX" is started (APSTA) with a captive-portal DNS at 192.168.4.1
//  - if STA is down for > 3 min later on, the setup AP comes back automatically
//  - once STA gets an IP the setup AP is switched off (when no client is using it)
#include <string.h>
#include <stdio.h>
#include "wifi_mgr.h"
#include "dns_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "nvs.h"
#include "cJSON.h"
#include "mdns.h"
#include "sdkconfig.h"

static const char *TAG = "wifimgr";

static esp_netif_t *s_sta, *s_ap;
static char s_ssid[33], s_pass[65];
static char s_ap_ssid[33];
static volatile bool s_ap_on, s_connected, s_ever_connected;
static volatile int64_t s_down_since;

static bool load_creds(void)
{
    nvs_handle_t h;
    if (nvs_open("wifimgr", NVS_READONLY, &h) != ESP_OK) return false;
    size_t a = sizeof s_ssid, b = sizeof s_pass;
    bool ok = nvs_get_str(h, "ssid", s_ssid, &a) == ESP_OK && s_ssid[0];
    if (nvs_get_str(h, "pass", s_pass, &b) != ESP_OK) s_pass[0] = 0;
    nvs_close(h);
    return ok;
}

static void sta_apply(void)
{
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, s_ssid, sizeof wc.sta.ssid);
    strlcpy((char *)wc.sta.password, s_pass, sizeof wc.sta.password);
    wc.sta.threshold.authmode = s_pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
}

static void ap_on(void)
{
    if (s_ap_on) return;
    ESP_LOGI(TAG, "starting setup AP \"%s\"", s_ap_ssid);
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    wifi_config_t ac = { 0 };
    strlcpy((char *)ac.ap.ssid, s_ap_ssid, sizeof ac.ap.ssid);
    ac.ap.ssid_len = strlen(s_ap_ssid);
    ac.ap.max_connection = 4;
    ac.ap.channel = 6;
    const char *pw = CONFIG_WIFI_AP_PASSWORD;
    if (strlen(pw) >= 8) {
        strlcpy((char *)ac.ap.password, pw, sizeof ac.ap.password);
        ac.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ac.ap.authmode = WIFI_AUTH_OPEN;
    }
    esp_wifi_set_config(WIFI_IF_AP, &ac);
    s_ap_on = true;
    dns_server_start();
}

static void ap_off(void)
{
    if (!s_ap_on) return;
    wifi_sta_list_t l;
    if (esp_wifi_ap_get_sta_list(&l) == ESP_OK && l.num > 0) return;  // someone is on it
    ESP_LOGI(TAG, "stopping setup AP");
    dns_server_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_on = false;
}

// 1 s housekeeping task (core 0)
static void wifimgr_task(void *arg)
{
    int retry_cnt = 0;
    for (;; vTaskDelay(pdMS_TO_TICKS(1000))) {
        if (s_connected) {
            if (s_ap_on) ap_off();
            retry_cnt = 0;
            continue;
        }
        if (!s_ssid[0]) { ap_on(); continue; }
        int64_t down = esp_timer_get_time() - s_down_since;
        // setup AP after 20 s at boot, or 3 min after a working connection was lost
        if (!s_ap_on && down > (s_ever_connected ? 180000000LL : 20000000LL)) ap_on();
        // reconnect every 5 s, every 30 s while the setup AP is up (STA scans disturb the AP)
        if (++retry_cnt >= (s_ap_on ? 30 : 5)) {
            retry_cnt = 0;
            esp_wifi_connect();
        }
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_ssid[0]) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_connected) s_down_since = esp_timer_get_time();
        s_connected = false;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&e->ip_info.ip));
        s_connected = true;
        s_ever_connected = true;
    }
}

void wifi_mgr_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta = esp_netif_create_default_wifi_sta();
    s_ap = esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(s_sta, CONFIG_MDNS_HOSTNAME);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof s_ap_ssid, "MammotionRTK-%02X%02X", mac[4], mac[5]);

    esp_wifi_set_mode(WIFI_MODE_STA);
    if (load_creds()) {
        ESP_LOGI(TAG, "stored network \"%s\"", s_ssid);
        sta_apply();
    } else {
        ESP_LOGI(TAG, "no stored network");
    }
    s_down_since = esp_timer_get_time();
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);     // mains/USB powered: keep latency low for the web UI

    mdns_init();
    mdns_hostname_set(CONFIG_MDNS_HOSTNAME);
    mdns_instance_name_set("Mammotion RTK UM960");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);

    xTaskCreatePinnedToCore(wifimgr_task, "wifimgr", 4096, NULL, 3, NULL, 0);
}

bool wifi_mgr_is_ap_active(void) { return s_ap_on; }
bool wifi_mgr_sta_connected(void) { return s_connected; }

void wifi_mgr_save(const char *ssid, const char *pass)
{
    strlcpy(s_ssid, ssid, sizeof s_ssid);
    strlcpy(s_pass, pass ? pass : "", sizeof s_pass);
    nvs_handle_t h;
    if (nvs_open("wifimgr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", s_ssid);
        nvs_set_str(h, "pass", s_pass);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "new network \"%s\" saved, connecting", s_ssid);
    esp_wifi_disconnect();
    sta_apply();
    s_down_since = esp_timer_get_time();
    esp_wifi_connect();
}

void wifi_mgr_forget(void)
{
    nvs_handle_t h;
    if (nvs_open("wifimgr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

char *wifi_mgr_status_json(void)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ap_active", s_ap_on);
    cJSON_AddStringToObject(r, "ap_ssid", s_ap_ssid);
    cJSON_AddStringToObject(r, "sta_ssid", s_ssid);
    cJSON_AddBoolToObject(r, "connected", s_connected);
    cJSON_AddStringToObject(r, "hostname", CONFIG_MDNS_HOSTNAME);
    if (s_connected) {
        esp_netif_ip_info_t ip;
        char b[16];
        if (esp_netif_get_ip_info(s_sta, &ip) == ESP_OK) {
            esp_ip4addr_ntoa(&ip.ip, b, sizeof b);
            cJSON_AddStringToObject(r, "ip", b);
        }
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            cJSON_AddNumberToObject(r, "rssi", ap.rssi);
            cJSON_AddNumberToObject(r, "channel", ap.primary);
        }
    }
    char *o = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return o;
}

char *wifi_mgr_scan_json(void)
{
    cJSON *r = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(r, "networks");
    wifi_scan_config_t sc = { .show_hidden = false };
    esp_err_t e = esp_wifi_scan_start(&sc, true);
    if (e != ESP_OK) {
        cJSON_AddStringToObject(r, "error", esp_err_to_name(e));
    } else {
        uint16_t n = 30;
        wifi_ap_record_t *recs = calloc(n, sizeof *recs);
        if (recs && esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
            for (int i = 0; i < n; i++) {
                if (!recs[i].ssid[0]) continue;
                bool dup = false;   // list each SSID once (strongest first, already sorted)
                for (int j = 0; j < i; j++)
                    if (!strcmp((char *)recs[j].ssid, (char *)recs[i].ssid)) dup = true;
                if (dup) continue;
                cJSON *o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "ssid", (char *)recs[i].ssid);
                cJSON_AddNumberToObject(o, "rssi", recs[i].rssi);
                cJSON_AddBoolToObject(o, "open", recs[i].authmode == WIFI_AUTH_OPEN);
                cJSON_AddItemToArray(a, o);
            }
        }
        free(recs);
    }
    char *o = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return o;
}
