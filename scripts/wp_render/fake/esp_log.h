#pragma once
/* fake/esp_log.h — host harness shim for <esp_log.h> (plain printf). */
#include <stdio.h>
#define ESP_LOGI(tag, ...) do { printf("I %s: ", tag); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { printf("W %s: ", tag); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGE(tag, ...) do { printf("E %s: ", tag); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGD(tag, ...) do { } while (0)
