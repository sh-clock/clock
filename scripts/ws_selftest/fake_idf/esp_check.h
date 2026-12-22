#pragma once
/* esp_check shim — the macros bus_client.c uses (same shape as the
 * net_selftest one). */
#include "esp_err.h"
#include "esp_log.h"
#define ESP_RETURN_ON_ERROR(x, tag, msg, ...) do { \
    esp_err_t __err_rc = (x); \
    if (__err_rc != ESP_OK) { \
        ESP_LOGE(tag, "%s(%d): " msg, esp_err_to_name(__err_rc), \
                 (int)__err_rc, ##__VA_ARGS__); \
        return __err_rc; \
    } \
} while (0)
#define ESP_RETURN_ON_FALSE(x, err, tag, msg, ...) do { \
    if (!(x)) { ESP_LOGE(tag, msg, ##__VA_ARGS__); return err; } \
} while (0)
#define ESP_GOTO_ON_ERROR(x, gototag, tag, msg, ...) do { \
    esp_err_t __err_rc = (x); \
    if (__err_rc != ESP_OK) { \
        ESP_LOGE(tag, "%s(%d): " msg, esp_err_to_name(__err_rc), \
                 (int)__err_rc, ##__VA_ARGS__); \
        goto gototag; \
    } \
} while (0)
