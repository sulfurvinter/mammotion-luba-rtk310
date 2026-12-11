// 2026-12-11 16:15 — created by Claude: custom firmware for the Mammotion RTK310/MN320 base
// station board (ESP32-S3 + Unicore UM960). Boot: LED identify blink -> GNSS task (core 1)
// -> WiFi manager + web UI (core 0) -> mark OTA image valid -> LED shows fix status.
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs_flash.h"
#include "led.h"
#include "gnss.h"
#include "wifi_mgr.h"
#include "web.h"

static const char *TAG = "main";

void app_main(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);

    led_init();
    gnss_start();          // reset pulse + baud detection run in parallel with the blink
    led_boot_identify();   // GPIO11 x1, GPIO12 x2, GPIO13 x3
    led_start_task();

    wifi_mgr_start();
    web_start();

    // new OTA image got this far -> keep it (otherwise the bootloader rolls back)
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "OTA image %s marked valid", run->label);
    }

    for (;;) {
        int q = gnss_fix_quality();
        led_state_t ls;
        if (wifi_mgr_is_ap_active() && !wifi_mgr_sta_connected()) ls = LED_ST_WIFI_SETUP;
        else if (q < 0)              ls = LED_ST_NO_GNSS;
        else if (q == 0)             ls = LED_ST_NO_FIX;
        else if (q == 4 || q == 7)   ls = LED_ST_FIXED;
        else if (q == 5)             ls = LED_ST_FLOAT;
        else                         ls = LED_ST_SINGLE;
        led_set_state(ls);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
