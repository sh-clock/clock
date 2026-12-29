/* esp_err.h / nvs.h — stress_s20 host fake (same shape as the UI
 * visual harness fakes; nothing here runs NVS on the host).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdlib.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 1
#define ESP_ERR_NOT_FOUND 2
#define ESP_ERR_INVALID_ARG 3
#define ESP_ERR_INVALID_STATE 5
#define ESP_ERR_INVALID_SIZE 6
/* S50: the real esp_err.h defines this; pps_time.c (compiled on host
 * by pps_cap_test) uses it around the capture setup calls. */
#define ESP_ERROR_CHECK(x) do { \
    if ((esp_err_t)(x) != ESP_OK) { abort(); } \
} while (0)
#define ESP_RETURN_ON_ERROR(x, tag, ...) do { esp_err_t __e = (x); if (__e != ESP_OK) return __e; } while (0)
static inline const char *esp_err_to_name(esp_err_t e)
{
    switch (e) {
    case ESP_OK: return "ESP_OK";
    case ESP_FAIL: return "ESP_FAIL";
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    default: return "ESP_ERR_UNKNOWN";
    }
}
