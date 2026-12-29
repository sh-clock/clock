/* esp_http_client.c — LIVE HTTPS shim (see the header). One shared
 * core: real DNS + TCP + TLS (OpenSSL, system CAs, SNI + hostname
 * verification), HTTP/1.1 with Connection: close, chunked decoding
 * when the server chooses it. The net_selftest fake's API is
 * re-implemented on top so main/net_client.c links unchanged. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netdb.h>

#include <openssl/ssl.h>
#include <openssl/err.h>

#include "esp_http_client.h"

#ifndef LIVE_API_BASE
#define LIVE_API_BASE "https://api.sh-clock.workers.dev"
#endif

#define LIVE_HTTP_MAX (96 * 1024)

struct txn {
    char method[8];
    char url[512];
    char auth[192];
    char ctype[48];
    const char *body;
    size_t body_len;
    int status;
    char *resp;         /* malloc'd: headers + body, de-chunked body follows hdr_end */
    size_t resp_len;
    size_t hdr_end;     /* body starts here */
    size_t body_len_out;
};

/* GET counters (§9a R1 oracle) */
static struct { char needle[96]; int count; } g_gets[32];
static int g_ngets;

static void count_get(const char *url)
{
    for (int i = 0; i < g_ngets; i++) {
        if (strstr(url, g_gets[i].needle)) {
            g_gets[i].count++;
        }
    }
}

int live_http_get_count(const char *needle)
{
    for (int i = 0; i < g_ngets; i++) {
        if (strcmp(g_gets[i].needle, needle) == 0) {
            return g_gets[i].count;
        }
    }
    /* register on first ask (counts from zero onward) */
    if (g_ngets < 32) {
        snprintf(g_gets[g_ngets].needle, sizeof(g_gets[0].needle), "%s", needle);
        g_gets[g_ngets].count = 0;
        g_ngets++;
    }
    return 0;
}

/* ---- one round trip ------------------------------------------------------- */

static int https_txn(struct txn *t)
{
    const char *base = getenv("LIVE_E2E_API");
    if (!base || !base[0]) {
        base = LIVE_API_BASE;
    }
    char full[768];
    snprintf(full, sizeof(full), "%s%s", base, t->url);

    if (strncmp(full, "https://", 8) != 0) {
        return -1;
    }
    const char *hp = full + 8;
    const char *slash = strchr(hp, '/');
    char host[192];
    size_t hn = slash ? (size_t)(slash - hp) : strlen(hp);
    if (hn == 0 || hn >= sizeof(host)) {
        return -1;
    }
    memcpy(host, hp, hn);
    host[hn] = 0;
    const char *req_path = slash ? slash : "/";

    char nport[16];
    const char *colon = strchr(host, ':');
    int port = 443;
    if (colon) {
        port = atoi(colon + 1);
        if (port <= 0) {
            return -1;
        }
        host[(size_t)(colon - host)] = 0;
    }
    snprintf(nport, sizeof(nport), "%d", port);

    if (strcmp(t->method, "GET") == 0) {
        count_get(full);
    }

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, nport, &hints, &res) != 0 || !res) {
        fprintf(stderr, "LIVE-HTTP: cannot resolve %s\n", host);
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd p = { .fd = fd, .events = POLLOUT };
            if (poll(&p, 1, 8000) == 1 && (p.revents & POLLOUT)) {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 &&
                    soerr == 0) {
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "LIVE-HTTP: no route to %s:%d\n", host, port);
        return -1;
    }
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL *ssl = NULL;
    if (!ctx) {
        close(fd);
        return -1;
    }
    SSL_CTX_set_default_verify_paths(ctx);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    ssl = SSL_new(ctx);
    if (!ssl || SSL_set1_host(ssl, host) != 1 ||
        SSL_set_tlsext_host_name(ssl, host) != 1) {   /* SNI: CF rejects without */
        goto fail;
    }
    SSL_set_fd(ssl, fd);
    if (SSL_connect(ssl) != 1) {
        unsigned long e = ERR_get_error();
        fprintf(stderr, "LIVE-HTTP: TLS handshake failed: %s\n",
                e ? ERR_error_string(e, NULL) : "unknown");
        goto fail;
    }

    char req[1400];
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Connection: close\r\n",
                     t->method, req_path, host);
    if (n < 0 || (size_t)n >= sizeof(req)) {
        goto fail;
    }
    if (t->auth[0]) {
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Authorization: %s\r\n", t->auth);
    }
    if (t->ctype[0]) {
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Content-Type: %s\r\n", t->ctype);
    }
    if (t->body_len) {
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Content-Length: %zu\r\n", t->body_len);
    }
    n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (n < 0 || (size_t)n >= sizeof(req) ||
        (t->body_len && t->body_len > sizeof(req) - (size_t)n - 1)) {
        goto fail;
    }
    size_t off = (size_t)n;
    if (t->body_len) {
        memcpy(req + off, t->body, t->body_len);
        off += t->body_len;
    }
    if (getenv("LIVE_E2E_DUMP")) {
        FILE *df = fopen(getenv("LIVE_E2E_DUMP"), "ab");
        if (df) {
            fprintf(df, "===== %s =====\n", t->method);
            fwrite(req, 1, off, df);
            fprintf(df, "\n===== end =====\n");
            fclose(df);
        }
    }
    size_t woff = 0;
    while (woff < off) {
        int r = SSL_write(ssl, req + woff, (int)(off - woff));
        if (r <= 0) {
            goto fail;
        }
        woff += (size_t)r;
    }

    /* read to EOF (Connection: close) */
    t->resp = malloc(LIVE_HTTP_MAX);
    if (!t->resp) {
        goto fail;
    }
    size_t got = 0;
    for (;;) {
        if (got >= LIVE_HTTP_MAX - 1) {
            break;
        }
        int r = SSL_read(ssl, t->resp + got, (int)(LIVE_HTTP_MAX - 1 - got));
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        int err = SSL_get_error(ssl, r);
        if (err == SSL_ERROR_ZERO_RETURN ||
            (err == SSL_ERROR_SYSCALL && errno == 0)) {
            break;   /* clean EOF */
        }
        if (err == SSL_ERROR_WANT_READ) {
            struct pollfd p = { .fd = fd, .events = POLLIN };
            if (poll(&p, 1, 10000) == 0) {
                break;   /* idle timeout */
            }
            continue;
        }
        break;
    }
    t->resp[got] = 0;
    t->resp_len = got;
    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);

    if (got < 12 || strncmp(t->resp, "HTTP/1.1 ", 9) != 0) {
        free(t->resp);
        t->resp = NULL;
        return -1;
    }
    t->status = atoi(t->resp + 9);
    char *hdr_end = memmem(t->resp, got, "\r\n\r\n", 4);
    if (!hdr_end) {
        free(t->resp);
        t->resp = NULL;
        return -1;
    }
    size_t body_off = (size_t)(hdr_end - t->resp) + 4;
    size_t body_len = got - body_off;

    /* chunked transfer-encoding: decode in place */
    if (memmem(t->resp, body_off, "chunked", 7) &&
        body_off + 7 < got) {
        /* crude but sufficient: memmem above may match inside the body;
         * confirm it is inside the header block */
        if (!memmem(t->resp, body_off, "\r\nTransfer-Encoding: chunked", 28) &&
            !memmem(t->resp, body_off, "\r\ntransfer-encoding: chunked", 28) &&
            memcmp(t->resp, "Transfer-Encoding: chunked", 26) != 0) {
            goto plain;
        }
        uint8_t *out = (uint8_t *)t->resp + body_off;
        const uint8_t *in = out;
        const uint8_t *end = (const uint8_t *)t->resp + got;
        size_t olen = 0;
        for (;;) {
            char *eol = memchr(in, '\r', (size_t)(end - in));
            if (!eol || (const uint8_t *)eol + 1 >= end || eol[1] != '\n') {
                break;
            }
            size_t sz = strtoul((const char *)in, NULL, 16);
            in = (const uint8_t *)eol + 2;
            if (sz == 0) {
                break;
            }
            if (in + sz > end) {
                break;
            }
            memmove(out + olen, in, sz);
            olen += sz;
            in += sz;
            if (in + 2 <= end && in[0] == '\r' && in[1] == '\n') {
                in += 2;
            } else {
                break;
            }
            if (olen > LIVE_HTTP_MAX - body_off) {
                break;
            }
        }
        body_len = olen;
    }
plain:
    t->hdr_end = body_off;
    t->body_len_out = body_len;
    return t->status;

fail:
    if (ssl) {
        SSL_free(ssl);
    }
    SSL_CTX_free(ctx);
    close(fd);
    return -1;
}

int live_https_request(const char *method, const char *path,
                       const char *auth_value, const char *content_type,
                       const char *body, size_t body_len,
                       char *resp, size_t cap, size_t *out_len)
{
    struct txn t = { 0 };
    snprintf(t.method, sizeof(t.method), "%s", method);
    snprintf(t.url, sizeof(t.url), "%s", path);
    if (auth_value) {
        snprintf(t.auth, sizeof(t.auth), "%s", auth_value);
    }
    if (content_type) {
        snprintf(t.ctype, sizeof(t.ctype), "%s", content_type);
    }
    t.body = body;
    t.body_len = body_len;
    int st = https_txn(&t);
    if (st < 0) {
        return st;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (t.resp && t.body_len_out) {
        size_t n = t.body_len_out < cap ? t.body_len_out : cap;
        if (n && resp) {
            memcpy(resp, t.resp + t.hdr_end, n);
        }
        if (out_len) {
            *out_len = n;
        }
        if (cap > 0 && resp && n < cap) {
            resp[n] = 0;
        }
    }
    free(t.resp);
    return st;
}

/* ---- net_selftest-compatible API (net_client.c) --------------------------- */

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    if (!cfg || !cfg->url) {
        return NULL;
    }
    esp_http_client_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return NULL;
    }
    snprintf(c->url, sizeof(c->url), "%s", cfg->url);
    return c;
}

esp_err_t esp_http_client_set_header(esp_http_client_handle_t c,
                                     const char *key, const char *value)
{
    if (!c || !key || !value) {
        return -1;
    }
    if (strcmp(key, "Authorization") == 0) {
        snprintf(c->auth, sizeof(c->auth), "%s", value);
        return 0;
    }
    return 0;   /* other headers: the engine sends none */
}

esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    (void)write_len;
    if (!c) {
        return -1;
    }
    struct txn t = { 0 };
    snprintf(t.method, sizeof(t.method), "GET");
    /* cfg->url is the product's full URL (base+path): reduce it to the
     * path so https_txn re-prefixes the (possibly env-overridden) base */
    const char *path = c->url;
    if (strncmp(path, "https://", 8) == 0) {
        const char *s = strchr(path + 8, '/');
        path = s ? s : "/";
    }
    snprintf(t.url, sizeof(t.url), "%s", path);
    snprintf(t.auth, sizeof(t.auth), "%s", c->auth);
    int st = https_txn(&t);
    if (st < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    c->status = st;
    /* keep the whole buffer alive; body_off is the read cursor and
     * body_len the END offset (headers + de-chunked body) */
    c->body = t.resp;
    c->body_off = t.hdr_end;
    c->body_len = t.hdr_end + t.body_len_out;
    return ESP_OK;
}

int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    if (!c) {
        return -1;
    }
    return (int64_t)c->body_len;
}

int esp_http_client_get_status_code(esp_http_client_handle_t c)
{
    return c ? c->status : 0;
}

int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    if (!c || !c->body || len <= 0) {
        return -1;
    }
    if (c->body_off >= c->body_len) {
        return 0;   /* EOF */
    }
    size_t n = c->body_len - c->body_off;
    if (n > (size_t)len) {
        n = (size_t)len;
    }
    memcpy(buf, c->body + c->body_off, n);
    c->body_off += n;
    return (int)n;
}

esp_err_t esp_http_client_close(esp_http_client_handle_t c)
{
    (void)c;
    return 0;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c)
{
    if (!c) {
        return -1;
    }
    free(c->body);
    free(c);
    return 0;
}
