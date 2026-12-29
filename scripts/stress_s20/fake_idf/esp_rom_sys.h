/* esp_rom_sys.h — stress_s20 host fake: main/pps_time.c includes it
 * but calls no ROM helpers; only the attribute macros need to resolve
 * (esp_attr.h, same as the real header's include chain).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include "esp_attr.h"
