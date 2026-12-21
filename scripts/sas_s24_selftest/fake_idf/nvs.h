#pragma once
/* in-memory, namespace-aware NVS shim (fake_core.c). Error code 0x1102
 * mirrors the real NVS_NOT_FOUND used by the ws_selftest shim. */
#include <stddef.h>
#include <stdint.h>
typedef int nvs_handle_t;
#define NVS_READWRITE 1
#define NVS_READONLY 0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
int nvs_open(const char *ns, int mode, nvs_handle_t *h);
void nvs_close(nvs_handle_t h);
int nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
int nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len);
int nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
int nvs_set_str(nvs_handle_t h, const char *key, const char *v);
int nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *v);
int nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v);
int nvs_commit(nvs_handle_t h);
/* test introspection */
int fake_nvs_read(const char *ns, const char *key, void *out, size_t cap,
                  size_t *len);
