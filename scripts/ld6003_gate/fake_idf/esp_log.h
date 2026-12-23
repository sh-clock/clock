/* esp_log.h — ld6003 host syntax gate fake (printf; -fsyntax-only
 * never runs it).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdio.h>

#define ESP_LOGI(tag, ...) ((void)(tag), printf(__VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), printf(__VA_ARGS__))
#define ESP_LOGE(tag, ...) ((void)(tag), printf(__VA_ARGS__))
#define ESP_LOGD(tag, ...) do { (void)(tag); } while (0)
