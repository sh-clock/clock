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
void bus_server_config_ver(uint32_t ep);
void bus_server_time(uint32_t epoch, int32_t tz_off);
void bus_server_rows_batch(const uint8_t *body, uint16_t len);
bool bus_server_radios_suspended(void);

#ifdef __cplusplus
}
#endif
void bus_server_event(uint8_t kind, const char *alm, const char *date,
                      const char *occ, uint32_t ts);
