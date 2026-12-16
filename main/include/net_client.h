#pragma once
/*
 * net_client.h — C61 network client API.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t net_client_start(void);
esp_err_t net_get(const char *path, char *buf, size_t cap, size_t *out_len);

#ifdef __cplusplus
}
#endif
