#pragma once
/* esp_http_client shim — LIVE variant for scripts/live_e2e: the same
 * API subset net_client.c uses (see the net_selftest scripted fake),
 * but every request is a REAL HTTPS round trip to the deployed Worker
 * via OpenSSL (system CA bundle, hostname verification). The engine's
 * net_get() therefore exercises the genuine product HTTP path against
 * production bytes.
 *
 * Harness extras: live_https_request() (generic method+bearer, used
 * for the UI-class PUT/DELETE the clock never issues by design §0)
 * and live_http_get_count() (the §9a R1 bandwidth-skip oracle). */
#include "esp_err.h"
#include <stdint.h>
#include <stddef.h>

typedef struct esp_http_client {
    int status;
    char *body;          /* malloc'd response body */
    size_t body_len;
    size_t body_off;
    char url[512];
    char auth[192];      /* "Bearer <hex64>" value */
} esp_http_client_t;

typedef struct esp_http_client *esp_http_client_handle_t;

typedef struct {
    const char *url;
    esp_err_t (*crt_bundle_attach)(void *conf);
    int timeout_ms;
    int buffer_size;
} esp_http_client_config_t;

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c,
                                     const char *key, const char *value);
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c);
int esp_http_client_get_status_code(esp_http_client_handle_t c);
int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len);
esp_err_t esp_http_client_close(esp_http_client_handle_t c);

/* ---- harness-only API (not in the real IDF header) ---- */

/* One full HTTPS round trip against the live Worker. `path` is
 * appended to the compiled-in API base. auth_value is the full header
 * VALUE ("Bearer <hex>") or NULL for none. Returns the HTTP status
 * (>=100), or -1 on transport failure (no route / TLS / timeout). */
int live_https_request(const char *method, const char *path,
                       const char *auth_value, const char *content_type,
                       const char *body, size_t body_len,
                       char *resp, size_t cap, size_t *out_len);

/* GETs counted whose full URL contains `needle` (suffix or path
 * substring — the §9a R1 "unchanged rows are not re-fetched" oracle). */
int live_http_get_count(const char *needle);
