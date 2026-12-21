#pragma once
/* in-memory NVS shim — declarations; implemented in fake_impl.c.
 * Covers exactly the API the compiled sources use (crypto_engine.c,
 * net_client.c, net_rows.c, clock_app.c). */
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1

esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h);
void nvs_close(nvs_handle_t h);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *v);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len);
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v);
esp_err_t nvs_commit(nvs_handle_t h);

/* test hook: pre-seed a key (before crypto_engine_init) */
void nvs_test_put(const char *ns, const char *key, const void *v, size_t len);
/* test hook: wipe the whole store between scenarios */
void nvs_test_wipe(void);
