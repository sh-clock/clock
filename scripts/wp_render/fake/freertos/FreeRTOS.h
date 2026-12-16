#pragma once
/*
 * fake/freertos/FreeRTOS.h — host harness shim for
 * <freertos/FreeRTOS.h>. Only the types/macros gltf_wallpaper.c uses.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY UINT32_MAX
/* The render task waits 500 ms per tick (2 fps); identity on host. */
#define pdMS_TO_TICKS(x) (x)
