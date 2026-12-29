/* esp_attr.h — stress_s20 host fake: the IRAM/DRAM placement
 * attributes vanish on host builds (the "ISR" shim runs as a plain
 * function call; there is no flash cache to dodge).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once

#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif
