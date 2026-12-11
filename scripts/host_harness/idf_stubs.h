/* idf_stubs.h — minimal ESP-IDF API stubs so the real UI code runs on the
 * host for visual audits. Only what ui_*.c/status_display.c include. */
#pragma once
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

/* logging */
#define ESP_LOGI(tag, ...) do { printf("I %s: ", tag); printf(__VA_ARGS__); printf("\n"); } while(0)
#define ESP_LOGW(tag, ...) do { printf("W %s: ", tag); printf(__VA_ARGS__); printf("\n"); } while(0)
#define ESP_LOGE(tag, ...) do { printf("E %s: ", tag); printf(__VA_ARGS__); printf("\n"); } while(0)
#define ESP_LOGD(tag, ...) do {} while(0)

/* freertos (not needed on host: no tasks are spawned by ui code) */
typedef int TickType_t;
#define portMAX_DELAY 0
#define pdMS_TO_TICKS(x) (x)

/* esp_timer */
typedef int64_t esp_timer_time_t;
static inline int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* esp_err */
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1

/* nvs */
typedef int nvs_handle_t;
#define NVS_READWRITE 1
#define NVS_READONLY 0
