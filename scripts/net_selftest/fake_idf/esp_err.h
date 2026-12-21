/* fake_idf headers for the net/row ingest selftest (scripts/net_selftest).
 * Mirrors the ws_selftest fake_idf approach: the REAL engine sources
 * (main/net_client.c, net_rows.c, crypto_engine.c, bus_proto.c) and the
 * REAL app row-ingest sources (row_json.c, clock_app.c) compile against
 * these shims on host gcc. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NVS_NOT_FOUND 0x1102

static inline const char *esp_err_to_name(esp_err_t e)
{
    (void)e;
    return "ESP_ERR";
}
