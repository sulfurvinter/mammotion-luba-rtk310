// 2026-12-11 16:15 — created by Claude: RGB LED driver. Pins are plain on/off outputs
// (stock firmware uses gpio_set_level only, no PWM). Boot sequence blinks GPIO11 once,
// GPIO12 twice, GPIO13 three times so the physical colour of each pin can be identified.
#include "led.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "led";
static volatile led_state_t s_state = LED_ST_BOOT;
static volatile int s_test_gpio = -1, s_test_blinks = 0;
static const int s_pins[3] = {CONFIG_LED_RED_GPIO, CONFIG_LED_GREEN_GPIO, CONFIG_LED_BLUE_GPIO};

static void pin_set(int gpio, int on)
{
#if CONFIG_LED_ACTIVE_HIGH
    gpio_set_level(gpio, on ? 1 : 0);
#else
    gpio_set_level(gpio, on ? 0 : 1);
#endif
}

static void rgb(int r, int g, int b)
{
    pin_set(CONFIG_LED_RED_GPIO, r);
    pin_set(CONFIG_LED_GREEN_GPIO, g);
    pin_set(CONFIG_LED_BLUE_GPIO, b);
}

static void blink_pin(int gpio, int n)
{
    for (int i = 0; i < n; i++) {
        pin_set(gpio, 1); vTaskDelay(pdMS_TO_TICKS(300));
        pin_set(gpio, 0); vTaskDelay(pdMS_TO_TICKS(300));
    }
}

void led_init(void)
{
    uint64_t mask = 0;
    for (int i = 0; i < 3; i++) mask |= 1ULL << s_pins[i];
    gpio_config_t c = { .pin_bit_mask = mask, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&c);
    rgb(0, 0, 0);
}

void led_boot_identify(void)
{
    ESP_LOGI(TAG, "LED identify: GPIO%d x1, GPIO%d x2, GPIO%d x3",
             s_pins[0], s_pins[1], s_pins[2]);
    rgb(0, 0, 0);
    for (int i = 0; i < 3; i++) {
        blink_pin(s_pins[i], i + 1);
        vTaskDelay(pdMS_TO_TICKS(700));
    }
}

void led_set_state(led_state_t st) { s_state = st; }

void led_test_gpio(int gpio, int blinks)
{
    s_test_blinks = blinks;
    s_test_gpio = gpio;
}

static void led_task(void *arg)
{
    uint32_t t = 0;   // 100 ms ticks
    for (;;) {
        if (s_test_gpio >= 0) {
            int g = s_test_gpio, n = s_test_blinks;
            s_test_gpio = -1;
            rgb(0, 0, 0); vTaskDelay(pdMS_TO_TICKS(400));
            blink_pin(g, n);
            vTaskDelay(pdMS_TO_TICKS(400));
        }
        bool ph5 = (t % 10) < 5;     // 1 Hz, 50 %
        bool ph1 = (t % 20) < 1;     // short flash every 2 s
        bool fast = (t % 4) < 2;     // 2.5 Hz
        switch (s_state) {
        case LED_ST_BOOT:       rgb(0, 0, 0); break;
        case LED_ST_WIFI_SETUP: rgb(0, 0, ph5); break;
        case LED_ST_NO_GNSS:    rgb(fast, 0, 0); break;
        case LED_ST_NO_FIX:     rgb(ph1, 0, 0); break;
        case LED_ST_SINGLE:     rgb(1, 1, 0); break;
        case LED_ST_FLOAT:      rgb(0, ph5, 0); break;
        case LED_ST_FIXED:      rgb(0, 1, 0); break;
        }
        t++;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void led_start_task(void)
{
    xTaskCreatePinnedToCore(led_task, "led", 2560, NULL, 2, NULL, 1);
}
