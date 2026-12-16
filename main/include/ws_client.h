#pragma once
/*
 * ws_client.h — WebSocket client (§10/§18.2).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ws_client_start(void);
void ws_client_queue_exit_proof(const char *alm, const char *date, const char *occ);

#ifdef __cplusplus
}
#endif
