/* esp_websocket_client.c — LIVE transport shim for scripts/live_e2e.
 *
 * Same API surface as the ws_selftest fake (the header is shared via
 * the -I path), but the transport is a REAL RFC 6455 client over REAL
 * TLS to the deployed Worker (wss://), so the product sources
 * (main/ws_client.c, main/ws_frame.c, main/crypto_engine.c,
 * main/bus_proto.c) run unchanged against production bytes:
 *   - OpenSSL SSL_connect (SNI + hostname verify, system CA bundle)
 *   - HTTP/1.1 Upgrade handshake; the Sec-WebSocket-Accept reply is
 *     VERIFIED (b64(SHA1(key + RFC 6455 GUID)))
 *   - client->server frames MASKED per RFC 6455 (binary + ping)
 *   - server frames parsed (fragmentation, ping->pong, close)
 *   - connect()/send() run in the caller's thread (the product's
 *     esp_websocket_client_start contract); RX is polled from the
 *     fake_sched poll hook, non-blocking
 *   - pings fire on the REAL clock (the §10 cadence is 300 s — under
 *     the harness's frozen virtual time a virtual timer would never
 *     fire, and under fs_pump it would fire thousands of times per
 *     real second)
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>

#include "fake_sched.h"
#include "esp_websocket_client.h"

#define LIVE_WS_RX_MAX 16384
#define LIVE_WS_HANDSHAKE_MAX 4096

struct esp_websocket_client_s {
    pthread_mutex_t m;
    SSL *ssl;
    SSL_CTX *ssl_ctx;
    int fd;
    bool connected;
    esp_event_handler_t handler;
    void *handler_arg;
    const char *cfg_uri;
    const char *cfg_headers;
    size_t ping_interval;         /* seconds, REAL clock */
    uint64_t last_ping_ms;        /* monotonic */
    uint8_t rx[LIVE_WS_RX_MAX];
    size_t rx_len;
    /* RFC 6455 fragmentation (control frames never fragment) */
    uint8_t frag[LIVE_WS_RX_MAX];
    size_t frag_len;
    bool fragging;
    uint8_t frag_op;
};

/* ---- harness extras (live_e2e.c) ---------------------------------------- */

static uint64_t g_tx_frames;      /* binary frames the engine sent (WS TX) */

bool live_ws_connected(void)
{
    extern esp_websocket_client_handle_t wsfake_current(void);
    esp_websocket_client_t *c = wsfake_current();
    return c && c->connected;
}

uint64_t live_ws_tx_frames(void) { return g_tx_frames; }

static uint64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ULL + (uint64_t)t.tv_nsec / 1000000ULL;
}

static void dispatch(esp_websocket_client_t *c, int id,
                     const char *data, int len, uint8_t op)
{
    if (!c->handler) {
        return;
    }
    esp_websocket_event_data_t e = { 0 };
    e.data_ptr = data;
    e.data_len = len;
    e.op_code = op;
    e.payload_len = len;
    c->handler(c->handler_arg, "WS", id, &e);
}

/* ---- small helpers -------------------------------------------------------- */

static int b64encode(const uint8_t *in, size_t n, char *out)
{
    static const char t[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? t[v & 63] : '=';
    }
    out[o] = 0;
    return (int)o;
}

/* write the whole buffer, honoring the non-blocking socket */
static bool ssl_write_all(esp_websocket_client_t *c, const uint8_t *b, size_t n)
{
    size_t off = 0;
    uint64_t deadline = mono_ms() + 3000;   /* the product's send timeout */
    while (off < n) {
        int r = SSL_write(c->ssl, b + off, (int)(n - off));
        if (r > 0) {
            off += (size_t)r;
            continue;
        }
        int err = SSL_get_error(c->ssl, r);
        if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ ||
            (err == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            if (mono_ms() > deadline) {
                return false;
            }
            struct pollfd p = { .fd = c->fd,
                                .events = (err == SSL_ERROR_WANT_READ)
                                          ? POLLIN : POLLOUT };
            poll(&p, 1, 50);
            continue;
        }
        return false;
    }
    return true;
}

/* one masked client frame (RFC 6455 §5.3: client->server MUST mask) */
static bool ws_send_frame(esp_websocket_client_t *c, uint8_t op,
                          const uint8_t *payload, size_t len)
{
    if (!c->connected || !c->ssl) {
        return false;
    }
    uint8_t hdr[14];
    size_t h = 0;
    hdr[h++] = (uint8_t)(0x80 | op);   /* FIN + opcode */
    uint8_t mask[4] = { (uint8_t)fs_rand(), (uint8_t)fs_rand(),
                        (uint8_t)fs_rand(), (uint8_t)fs_rand() };
    if (len < 126) {
        hdr[h++] = (uint8_t)(0x80 | len);
    } else if (len <= 0xFFFF) {
        hdr[h++] = 0x80 | 126;
        hdr[h++] = (uint8_t)(len >> 8);
        hdr[h++] = (uint8_t)len;
    } else {
        hdr[h++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) {
            hdr[h + (7 - i)] = (uint8_t)((uint64_t)len >> (8 * i));
        }
        h += 8;
    }
    memcpy(hdr + h, mask, 4);
    h += 4;

    uint8_t *masked = malloc(len ? len : 1);
    if (!masked) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        masked[i] = payload[i] ^ mask[i & 3];
    }
    bool ok = ssl_write_all(c, hdr, h) &&
              (len == 0 || ssl_write_all(c, masked, len));
    free(masked);
    return ok;
}

/* ---- RX: non-blocking SSL pull + RFC 6455 parse (poll hook) ---------------- */

/* dispatch runs outside c->m (the handler may queue/kick) — payloads
 * are copied out because the rx buffer shifts underneath */
static uint8_t g_dispatch_buf[LIVE_WS_RX_MAX];

static void deliver(esp_websocket_client_t *c, uint8_t op,
                    const uint8_t *payload, size_t len)
{
    dispatch(c, WEBSOCKET_EVENT_DATA, (const char *)g_dispatch_buf,
             (int)len, op);
    (void)payload;
}

static void handle_control(esp_websocket_client_t *c, uint8_t op,
                           const uint8_t *payload, size_t len)
{
    switch (op) {
    case 0x9:   /* PING -> PONG (masked, same payload) */
        ws_send_frame(c, 0x8A, payload, len);
        break;
    case 0xA:   /* PONG: keepalive evidence, nothing to do */
        break;
    case 0x8:   /* CLOSE: echo + drop the link */
        ws_send_frame(c, 0x88, NULL, 0);
        c->connected = false;
        pthread_mutex_unlock(&c->m);
        dispatch(c, WEBSOCKET_EVENT_DISCONNECTED, NULL, 0, 0);
        pthread_mutex_lock(&c->m);
        break;
    default:
        break;
    }
}

/* parse as many complete frames as the buffer holds; returns false on
 * a fatal protocol error (caller drops the link) */
static bool ws_parse(esp_websocket_client_t *c)
{
    size_t off = 0;
    while (off + 2 <= c->rx_len) {
        bool fin = (c->rx[off] & 0x80) != 0;
        uint8_t op = c->rx[off] & 0x0F;
        bool masked = (c->rx[off + 1] & 0x80) != 0;
        uint64_t len = c->rx[off + 1] & 0x7F;
        size_t p = off + 2;
        if (len == 126) {
            if (c->rx_len < p + 2) return true;
            len = ((uint64_t)c->rx[p] << 8) | c->rx[p + 1];
            p += 2;
        } else if (len == 127) {
            if (c->rx_len < p + 8) return true;
            len = 0;
            for (int i = 0; i < 8; i++) len = (len << 8) | c->rx[p + i];
            p += 8;
        }
        if (len > LIVE_WS_RX_MAX) {
            return false;   /* no §10/§6 frame is anywhere near this big */
        }
        uint8_t mask[4] = { 0 };
        if (masked) {
            if (c->rx_len < p + 4) return true;
            memcpy(mask, c->rx + p, 4);
            p += 4;
        }
        if (c->rx_len < p + len) {
            return true;   /* wait for the rest of the record */
        }
        uint8_t *pl = c->rx + p;
        if (masked) {
            for (uint64_t i = 0; i < len; i++) {
                pl[i] ^= mask[i & 3];
            }
        }
        if (op >= 0x8) {           /* control: never fragmented, <= 125 */
            if (!fin || len > 125) {
                return false;
            }
            handle_control(c, op, pl, (size_t)len);
        } else if (op == 0x0) {    /* continuation */
            if (!c->fragging || c->frag_len + len > sizeof(c->frag)) {
                return false;
            }
            memcpy(c->frag + c->frag_len, pl, (size_t)len);
            c->frag_len += (size_t)len;
            if (fin) {
                c->fragging = false;
                if (c->frag_op == 0x01 || c->frag_op == 0x02) {
                    memcpy(g_dispatch_buf, c->frag, c->frag_len);
                    deliver(c, c->frag_op, g_dispatch_buf, c->frag_len);
                }
            }
        } else if (op == 0x1 || op == 0x2) {   /* text / binary */
            if (fin) {
                memcpy(g_dispatch_buf, pl, (size_t)len);
                deliver(c, op, g_dispatch_buf, (size_t)len);
            } else {
                if (len > sizeof(c->frag)) {
                    return false;
                }
                memcpy(c->frag, pl, (size_t)len);
                c->frag_len = (size_t)len;
                c->fragging = true;
                c->frag_op = op;
            }
        }
        /* unknown data opcodes: skip (forward compat) */
        off = p + (size_t)len;
    }
    if (off) {
        memmove(c->rx, c->rx + off, c->rx_len - off);
        c->rx_len -= off;
    }
    return true;
}

static void poll_hook(void *unused)
{
    (void)unused;
    extern esp_websocket_client_handle_t wsfake_current(void);
    esp_websocket_client_t *c = wsfake_current();
    if (!c) {
        return;
    }
    pthread_mutex_lock(&c->m);
    if (!c->connected || c->fd < 0 || !c->ssl) {
        pthread_mutex_unlock(&c->m);
        return;
    }
    /* §10 ping cadence on the REAL clock */
    if (c->ping_interval &&
        mono_ms() - c->last_ping_ms >= c->ping_interval * 1000ULL) {
        c->last_ping_ms = mono_ms();
        ws_send_frame(c, 0x9, NULL, 0);
    }
    bool dead = false;
    for (;;) {
        if (c->rx_len >= sizeof(c->rx)) {
            break;
        }
        int r = SSL_read(c->ssl, c->rx + c->rx_len,
                         (int)(sizeof(c->rx) - c->rx_len));
        if (r > 0) {
            c->rx_len += (size_t)r;
            continue;
        }
        int err = SSL_get_error(c->ssl, r);
        if (err == SSL_ERROR_WANT_READ ||
            (err == SSL_ERROR_SYSCALL &&
             (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))) {
            break;   /* nothing more right now */
        }
        dead = true;   /* ZERO_RETURN / fatal: peer closed or broke TLS */
        break;
    }
    bool proto_bad = !dead && !ws_parse(c);
    if (dead || proto_bad) {
        c->connected = false;
    }
    pthread_mutex_unlock(&c->m);
    if (dead || proto_bad) {
        dispatch(c, WEBSOCKET_EVENT_DISCONNECTED, NULL, 0, 0);
    }
}

static esp_websocket_client_t *g_client;
esp_websocket_client_handle_t wsfake_current(void) { return g_client; }

static int g_hook_installed;

/* ---- TLS + HTTP upgrade ----------------------------------------------------- */

static bool verify_accept(const char *key_b64, const char *resp, size_t resp_len)
{
    static const char *keys[] = {
        "Sec-WebSocket-Accept:", "sec-websocket-accept:",
        "Sec-websocket-accept:", NULL
    };
    const char *acc = NULL;
    for (int k = 0; keys[k] && !acc; k++) {
        char *p = memmem(resp, resp_len, keys[k], strlen(keys[k]));
        if (p) {
            const char *q = p + strlen(keys[k]);
            while (q < resp + resp_len && (*q == ' ' || *q == '\t')) {
                q++;
            }
            acc = q;
        }
    }
    if (!acc) {
        return false;
    }
    const char *eol = memchr(acc, '\r', (size_t)(resp + resp_len - acc));
    if (!eol) {
        return false;
    }
    char msg[128];
    int n = snprintf(msg, sizeof(msg), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
                     key_b64);
    uint8_t sha[20];
    unsigned int sl = 0;
    if (EVP_Digest(msg, (size_t)n, sha, &sl, EVP_sha1(), NULL) != 1) {
        return false;
    }
    char want[64];
    b64encode(sha, 20, want);
    size_t wl = strlen(want);
    return (size_t)(eol - acc) == wl && memcmp(acc, want, wl) == 0;
}

static int live_connect(esp_websocket_client_t *c, const char *uri)
{
    /* wss://host[:port]/path */
    if (strncmp(uri, "wss://", 6) != 0) {
        return -1;
    }
    const char *hp = uri + 6;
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

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, nport, &hints, &res) != 0 || !res) {
        fprintf(stderr, "LIVE-WS: cannot resolve %s\n", host);
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        /* non-blocking connect with a bounded wait (a dead network must
         * fail in seconds, not the kernel's SYN timeout) */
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
        fprintf(stderr, "LIVE-WS: no route to %s:%d\n", host, port);
        return -1;
    }

    /* bounded blocking I/O for the handshake phase */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);

    c->ssl_ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ssl_ctx) {
        close(fd);
        return -1;
    }
    SSL_CTX_set_default_verify_paths(c->ssl_ctx);
    SSL_CTX_set_verify(c->ssl_ctx, SSL_VERIFY_PEER, NULL);
    c->ssl = SSL_new(c->ssl_ctx);
    if (!c->ssl || SSL_set1_host(c->ssl, host) != 1 ||
        SSL_set_tlsext_host_name(c->ssl, host) != 1) {   /* SNI: CF rejects without */
        goto fail;
    }
    SSL_set_fd(c->ssl, fd);
    if (SSL_connect(c->ssl) != 1) {
        unsigned long e = ERR_get_error();
        fprintf(stderr, "LIVE-WS: TLS handshake failed: %s\n",
                e ? ERR_error_string(e, NULL) : "unknown");
        goto fail;
    }

    /* --- HTTP/1.1 upgrade (Authorization rides cfg->headers) --- */
    uint8_t kb[16];
    for (int i = 0; i < 16; i++) {
        kb[i] = (uint8_t)fs_rand();
    }
    char key_b64[32];
    b64encode(kb, 16, key_b64);
    char req[768];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "%s"
                     "\r\n",
                     req_path, host, key_b64,
                     c->cfg_headers ? c->cfg_headers : "");
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        goto fail;
    }
    if (!ssl_write_all(c, (const uint8_t *)req, (size_t)n)) {
        goto fail;
    }

    char resp[LIVE_WS_HANDSHAKE_MAX];
    size_t got = 0;
    while (got < sizeof(resp) - 1) {
        int r = SSL_read(c->ssl, resp + got, (int)(sizeof(resp) - 1 - got));
        if (r <= 0) {
            goto fail;
        }
        got += (size_t)r;
        resp[got] = 0;
        if (memmem(resp, got, "\r\n\r\n", 4)) {
            break;
        }
    }
    if (got < 12 || strncmp(resp, "HTTP/1.1 101", 12) != 0) {
        fprintf(stderr, "LIVE-WS: upgrade rejected: %.60s\n", resp);
        goto fail;
    }
    if (!verify_accept(key_b64, resp, got)) {
        fprintf(stderr, "LIVE-WS: Sec-WebSocket-Accept mismatch\n");
        goto fail;
    }

    /* RX switches to non-blocking poll-hook mode */
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;

fail:
    SSL_free(c->ssl);
    c->ssl = NULL;
    SSL_CTX_free(c->ssl_ctx);
    c->ssl_ctx = NULL;
    close(fd);
    return -1;
}

/* ---- public API (ws_selftest-compatible surface) --------------------------- */

static char g_headers[512];

esp_websocket_client_handle_t esp_websocket_client_init(
    const esp_websocket_client_config_t *cfg)
{
    esp_websocket_client_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return NULL;
    }
    c->fd = -1;
    c->ping_interval = cfg->ping_interval_sec ? cfg->ping_interval_sec : 10;
    pthread_mutex_init(&c->m, NULL);
    c->cfg_uri = cfg->uri;
    if (cfg->headers) {
        snprintf(g_headers, sizeof(g_headers), "%s", cfg->headers);
        c->cfg_headers = g_headers;
    }
    if (!g_hook_installed) {
        fs_poll_hook(poll_hook);
        g_hook_installed = 1;
    }
    g_client = c;
    return c;
}

esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t c)
{
    if (!c) {
        return -1;
    }
    pthread_mutex_lock(&c->m);
    if (c->fd >= 0) {   /* already up */
        pthread_mutex_unlock(&c->m);
        return 0;
    }
    int fd = live_connect(c, c->cfg_uri ? c->cfg_uri : "wss://localhost/ws");
    if (fd < 0) {
        pthread_mutex_unlock(&c->m);
        dispatch(c, WEBSOCKET_EVENT_ERROR, NULL, 0, 0);
        dispatch(c, WEBSOCKET_EVENT_DISCONNECTED, NULL, 0, 0);
        return -1;
    }
    c->fd = fd;
    c->connected = true;
    c->rx_len = 0;
    c->fragging = false;
    c->last_ping_ms = mono_ms();
    pthread_mutex_unlock(&c->m);
    dispatch(c, WEBSOCKET_EVENT_CONNECTED, NULL, 0, 0);
    return 0;
}

esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t c)
{
    if (!c) {
        return -1;
    }
    pthread_mutex_lock(&c->m);
    if (c->ssl) {
        SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
        c->ssl = NULL;
    }
    if (c->ssl_ctx) {
        SSL_CTX_free(c->ssl_ctx);
        c->ssl_ctx = NULL;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->connected = false;
    pthread_mutex_unlock(&c->m);
    return 0;
}

bool esp_websocket_client_is_connected(esp_websocket_client_handle_t c)
{
    return c && c->connected;
}

int esp_websocket_client_send_bin(esp_websocket_client_handle_t c,
                                  const char *data, int len, int timeout)
{
    (void)timeout;
    pthread_mutex_lock(&c->m);
    if (!c->connected || len < 0 || !c->ssl) {
        pthread_mutex_unlock(&c->m);
        return -1;
    }
    bool ok = ws_send_frame(c, 0x02, (const uint8_t *)data, (size_t)len);
    if (ok) {
        g_tx_frames++;
    }
    pthread_mutex_unlock(&c->m);
    return ok ? len : -1;
}

esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t c, int event,
                                        esp_event_handler_t h, void *arg)
{
    (void)event;
    c->handler = h;
    c->handler_arg = arg;
    return 0;
}

esp_err_t esp_websocket_client_set_ping_interval_sec(
    esp_websocket_client_handle_t c, size_t s)
{
    pthread_mutex_lock(&c->m);
    c->ping_interval = s ? s : 10;
    pthread_mutex_unlock(&c->m);
    return 0;
}
