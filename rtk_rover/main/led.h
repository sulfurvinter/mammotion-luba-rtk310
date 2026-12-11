// 2026-12-11 16:15 — created by Claude: discrete RGB status LED on GPIO11/12/13.
#pragma once
#include <stdint.h>

typedef enum {
    LED_ST_BOOT = 0,     // during boot
    LED_ST_WIFI_SETUP,   // setup AP active (blue blink)
    LED_ST_NO_GNSS,      // UM960 not answering (red fast blink)
    LED_ST_NO_FIX,       // red slow blink
    LED_ST_SINGLE,       // yellow (R+G) solid: single / DGPS
    LED_ST_FLOAT,        // green blink: RTK float
    LED_ST_FIXED,        // green solid: RTK fixed or base position fixed
} led_state_t;

void led_init(void);
void led_boot_identify(void);           // GPIO11 x1, GPIO12 x2, GPIO13 x3
void led_set_state(led_state_t st);
void led_test_gpio(int gpio, int blinks); // used by web "identify" buttons
void led_start_task(void);
