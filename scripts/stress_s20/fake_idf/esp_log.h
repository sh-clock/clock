/* esp_log.h — stress_s20 host fake: printf + a capture ring so the
 * driver can ASSERT on real log lines (e.g. the power_modes.c
 * "LD2450 disconnected in DAY_IDLE: lockout escape armed" WARN).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdio.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* implemented in stress_model_fake.c: prints "X tag: line" and keeps
 * the last 64 lines for assertions. */
void stress_log_capture(char level, const char *tag, const char *fmt, ...);

#define ESP_LOGI(tag, ...) stress_log_capture('I', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) stress_log_capture('W', tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) stress_log_capture('E', tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) do {} while (0)

#ifdef __cplusplus
}
#endif
