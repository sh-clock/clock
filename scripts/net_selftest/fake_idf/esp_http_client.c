/* esp_http_client.c — the scripted server behind the shim header.
 * Pure host test infrastructure: no sockets, no TLS. */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "esp_http_client.h"

/* Route table cap: T5's oversized-manifest fixture serves 99 working-
 * set rows + 260 filler rows + the /rows manifest itself = 360 routes
 * (every run_sync() re-serves the whole table after a clear). 512
 * leaves headroom for the row-pool cap (ROW_POOL 400) plus paths. */
#define FAKE_MAX_ROUTES 512
#define FAKE_URL_MAX 128

struct route {
    char suffix[FAKE_URL_MAX];
    int status;
    const char *body;
    size_t body_len;
    int gets;
    int used;
};
static struct route s_routes[FAKE_MAX_ROUTES];
static int s_total_gets;

void fake_http_serve(const char *path_suffix, int status,
                     const char *body, size_t body_len)
{
    for (int i = 0; i < FAKE_MAX_ROUTES; i++) {
        if (!s_routes[i].used || strcmp(s_routes[i].suffix, path_suffix) == 0) {
            snprintf(s_routes[i].suffix, sizeof(s_routes[i].suffix), "%s",
                     path_suffix);
            s_routes[i].status = status;
            s_routes[i].body = body;
            s_routes[i].body_len = body_len;
            s_routes[i].used = 1;
            return;
        }
    }
    fprintf(stderr, "fake_http_serve: route table full\n");
    exit(1);
}

void fake_http_clear(void)
{
    memset(s_routes, 0, sizeof(s_routes));
    s_total_gets = 0;
}

int fake_http_get_count(const char *path_suffix)
{
    for (int i = 0; i < FAKE_MAX_ROUTES; i++) {
        if (s_routes[i].used && strcmp(s_routes[i].suffix, path_suffix) == 0) {
            return s_routes[i].gets;
        }
    }
    return 0;
}

int fake_http_total_gets(void)
{
    return s_total_gets;
}

static struct route *route_match(const char *url)
{
    size_t ul = strlen(url);
    struct route *best = NULL;
    size_t best_len = 0;
    for (int i = 0; i < FAKE_MAX_ROUTES; i++) {
        if (!s_routes[i].used) {
            continue;
        }
        size_t sl = strlen(s_routes[i].suffix);
        if (sl <= ul && memcmp(url + ul - sl, s_routes[i].suffix, sl) == 0) {
            /* longest suffix wins ("/rows" vs "/rows/{id}") */
            if (sl > best_len) {
                best = &s_routes[i];
                best_len = sl;
            }
        }
    }
    return best;
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    struct route *r = route_match(cfg->url);
    if (!r) {
        /* unknown path: empty 404 (§4 silent drop) */
        static esp_http_client_t notfound;
        memset(&notfound, 0, sizeof(notfound));
        notfound.status = 404;
        return &notfound;
    }
    r->gets++;
    s_total_gets++;
    static esp_http_client_t c[4];   /* net_client uses one at a time */
    static int idx;
    esp_http_client_t *h = &c[idx];
    idx = (idx + 1) % 4;
    memset(h, 0, sizeof(*h));
    h->status = r->status;
    h->body = r->body;
    h->body_len = r->body_len;
    return h;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c,
                                     const char *key, const char *value)
{
    (void)c; (void)key; (void)value;
    return ESP_OK;
}

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    (void)c; (void)write_len;
    return ESP_OK;
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    return (int64_t)c->body_len;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c)
{
    return c->status;
}

int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    if (len <= 0 || c->body_off >= c->body_len) {
        return 0;
    }
    size_t n = c->body_len - c->body_off;
    if ((size_t)len < n) {
        n = (size_t)len;
    }
    memcpy(buf, c->body + c->body_off, n);
    c->body_off += n;
    return (int)n;
}

esp_err_t esp_http_client_close(esp_http_client_handle_t c)
{
    (void)c;
    return ESP_OK;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c)
{
    (void)c;
    return ESP_OK;
}
