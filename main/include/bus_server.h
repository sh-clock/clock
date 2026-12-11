#pragma once
/*
 * bus_server.h — C61-side bus endpoint.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t bus_server_start(void);
void bus_server_net_state(bool up, int8_t rssi);

#ifdef __cplusplus
}
#endif
