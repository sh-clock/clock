#pragma once
/* esp_http_client shim — a SCRIPTED SERVER (see esp_http_client.c).
 * net_get() talks to this instead of TLS: every init() matches the
 * URL's path against the served table, serves the recorded status and
 * body, and counts the GET per path (the "fetched exactly once"
 * oracle for the manifest-walk regression). */
#include "esp_err.h"
#include <stdint.h>
#include <stddef.h>

typedef struct esp_http_client {
    const char *body;    /* served body (may be NULL for empty) */
    size_t body_len;
    size_t body_off;
    int status;
} esp_http_client_t;

typedef struct esp_http_client *esp_http_client_handle_t;

typedef struct {
    const char *url;
    void (*crt_bundle_attach)(void);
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
/* Serve `status`/`body` for every GET whose URL ends with path_suffix
 * (e.g. "/rows", "/rows/cal:20261225"). */
void fake_http_serve(const char *path_suffix, int status,
                     const char *body, size_t body_len);
/* Drop all served entries and reset the GET counters. */
void fake_http_clear(void);
/* GETs counted for URLs ending with path_suffix (0 = none). */
int fake_http_get_count(const char *path_suffix);
/* Total GETs across all paths. */
int fake_http_total_gets(void);
