// 2026-12-11 16:15 — created by Claude: captive-portal DNS server. Answers every query
// with 192.168.4.1 so phones/laptops pop up the setup page when joining the setup AP.
#include <string.h>
#include "dns_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_log.h"

static const char *TAG = "dns";
static TaskHandle_t s_task;
static volatile bool s_run;

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (sock < 0 || bind(sock, (struct sockaddr *)&a, sizeof a) < 0) {
        ESP_LOGE(TAG, "bind failed");
        if (sock >= 0) close(sock);
        s_task = NULL; vTaskDelete(NULL);
    }
    struct timeval tv = { .tv_sec = 1 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t buf[512];
    while (s_run) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        int n = recvfrom(sock, buf, sizeof buf - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        // walk the question name to find its end
        int p = 12;
        while (p < n && buf[p]) p += buf[p] + 1;
        p += 5;                                     // 0 terminator + QTYPE + QCLASS
        if (p > n) continue;
        buf[2] = 0x81; buf[3] = 0x80;               // response, RD+RA, no error
        buf[6] = 0; buf[7] = 1;                     // 1 answer
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        uint8_t ans[16] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1 };
        memcpy(buf + p, ans, sizeof ans);
        sendto(sock, buf, p + sizeof ans, 0, (struct sockaddr *)&from, fl);
    }
    close(sock);
    s_task = NULL;
    vTaskDelete(NULL);
}

void dns_server_start(void)
{
    if (s_task) return;
    s_run = true;
    xTaskCreatePinnedToCore(dns_task, "dns", 3072, NULL, 4, &s_task, 0);
}

void dns_server_stop(void) { s_run = false; }
