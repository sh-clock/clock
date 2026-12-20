/* esp_websocket_client.c — POSIX-socket fake of the v1.2.0 component
 * (see the header). The connect()/send() paths run in the caller's
 * thread; incoming records are polled by fs_pump() via the hook and
 * dispatched from there. Pings fire as virtual timers. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "fake_sched.h"
#include "esp_websocket_client.h"

struct esp_websocket_client_s {
    int fd;
    bool connected;
    bool ever_started;
    esp_event_handler_t handler;
    void *handler_arg;
    size_t ping_interval;
    size_t ping_pending;
    fs_timer_t *ping_timer;
    pthread_mutex_t m;
    uint8_t rx[4096]; size_t rx_len;
};

static int g_port;
static uint64_t g_attempts[64]; static int g_nattempts;
static char g_headers[256];
static uint64_t g_pings_sent;
static int g_hook_installed;

static void dispatch(esp_websocket_client_t *c, int id,
                     const char *data, int len, uint8_t op)
{
    if (!c->handler) return;
    esp_websocket_event_data_t e = { 0 };
    e.data_ptr = data; e.data_len = len; e.op_code = op; e.payload_len = len;
    c->handler(c->handler_arg, "WS", id, &e);
}

static int try_connect(esp_websocket_client_t *c)
{
    (void)c;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)g_port);
    a.sin_addr.s_addr = htonl(0x7F000001);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { close(fd); return -1; }
    int fl = fcntl(fd, F_GETFL, 0); fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    return fd;
}

static void ping_fire(void *arg)
{
    esp_websocket_client_t *c = arg;
    pthread_mutex_lock(&c->m);
    if (c->connected) {
        uint8_t hdr[5] = { 0x09, 0, 0, 0, 0 };
        if (write(c->fd, hdr, 5) == 5) g_pings_sent++;
        c->ping_interval = c->ping_pending;
        c->ping_timer = fs_timer_arm(fs_now_ms() + c->ping_interval * 1000ULL, ping_fire, c);
    } else {
        c->ping_timer = NULL;
    }
    pthread_mutex_unlock(&c->m);
}

static void poll_hook(void *unused)
{
    (void)unused;
    /* single shared instance for this selftest */
    extern esp_websocket_client_handle_t wsfake_current(void);
    esp_websocket_client_t *c = (esp_websocket_client_t *)wsfake_current();
    if (!c || !c->connected || c->fd < 0) return;
    pthread_mutex_lock(&c->m);
    for (;;) {
        if (c->rx_len > sizeof(c->rx) - 1) break;
        ssize_t r = read(c->fd, c->rx + c->rx_len, sizeof(c->rx) - c->rx_len);
        if (r > 0) { c->rx_len += (size_t)r; continue; }
        break;
    }
    /* parse complete records: [type u8][len u32be][payload] */
    while (c->rx_len >= 5) {
        uint32_t len = ((uint32_t)c->rx[1] << 24) | ((uint32_t)c->rx[2] << 16) |
                       ((uint32_t)c->rx[3] << 8) | c->rx[4];
        if (c->rx_len < 5 + (size_t)len) break;
        if (c->rx[0] == 0x02) {
            pthread_mutex_unlock(&c->m);
            dispatch(c, WEBSOCKET_EVENT_DATA, (const char *)(c->rx + 5), (int)len, 0x02);
            pthread_mutex_lock(&c->m);
        }
        memmove(c->rx, c->rx + 5 + len, c->rx_len - 5 - len);
        c->rx_len -= 5 + len;
    }
    pthread_mutex_unlock(&c->m);
}

static esp_websocket_client_t *g_client;
esp_websocket_client_handle_t wsfake_current(void) { return g_client; }

esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg)
{
    esp_websocket_client_t *c = calloc(1, sizeof(*c));
    c->fd = -1;
    c->ping_interval = cfg->ping_interval_sec ? cfg->ping_interval_sec : 10;
    c->ping_pending = c->ping_interval;
    pthread_mutex_init(&c->m, NULL);
    if (cfg->headers) snprintf(g_headers, sizeof(g_headers), "%s", cfg->headers);
    if (!g_hook_installed) { fs_poll_hook(poll_hook); g_hook_installed = 1; }
    g_client = c;
    return c;
}

esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t c)
{
    if (!c) return -1;
    pthread_mutex_lock(&c->m);
    if (g_nattempts < 64) g_attempts[g_nattempts++] = fs_now_ms();
    int fd = try_connect(c);
    if (fd < 0) {
        c->connected = false;
        pthread_mutex_unlock(&c->m);
        dispatch(c, WEBSOCKET_EVENT_ERROR, NULL, 0, 0);
        dispatch(c, WEBSOCKET_EVENT_DISCONNECTED, NULL, 0, 0);
        return -1;
    }
    c->fd = fd;
    c->connected = true;
    c->rx_len = 0;
    c->ping_timer = fs_timer_arm(fs_now_ms() + c->ping_interval * 1000ULL, ping_fire, c);
    pthread_mutex_unlock(&c->m);
    dispatch(c, WEBSOCKET_EVENT_CONNECTED, NULL, 0, 0);
    return 0;
}

esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t c)
{
    if (!c) return -1;
    pthread_mutex_lock(&c->m);
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
    c->connected = false;
    if (c->ping_timer) { fs_timer_disarm(c->ping_timer); c->ping_timer = NULL; }
    pthread_mutex_unlock(&c->m);
    return 0;
}

bool esp_websocket_client_is_connected(esp_websocket_client_handle_t c)
{
    return c && c->connected;
}

int esp_websocket_client_send_bin(esp_websocket_client_handle_t c, const char *data, int len, int timeout)
{
    (void)timeout;
    pthread_mutex_lock(&c->m);
    if (!c->connected || len < 0) { pthread_mutex_unlock(&c->m); return -1; }
    uint8_t hdr[5] = { 0x02, (uint8_t)((uint32_t)len >> 24), (uint8_t)((uint32_t)len >> 16),
                       (uint8_t)((uint32_t)len >> 8), (uint8_t)len };
    int ok = write(c->fd, hdr, 5) == 5 && write(c->fd, data, len) == len;
    pthread_mutex_unlock(&c->m);
    return ok ? len : -1;
}

esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t c, int event,
                                        esp_event_handler_t h, void *arg)
{
    (void)event;
    c->handler = h; c->handler_arg = arg;
    return 0;
}

esp_err_t esp_websocket_client_set_ping_interval_sec(esp_websocket_client_handle_t c, size_t s)
{
    pthread_mutex_lock(&c->m);
    c->ping_pending = s ? s : 10;
    if (!c->ping_timer && c->connected) {
        c->ping_interval = c->ping_pending;
        c->ping_timer = fs_timer_arm(fs_now_ms() + c->ping_interval * 1000ULL, ping_fire, c);
    }
    pthread_mutex_unlock(&c->m);
    return 0;
}

void wsfake_set_port(int port) { g_port = port; }
int wsfake_connect_attempts(void) { return g_nattempts; }
uint64_t wsfake_attempt_ms(int i) { return (i >= 0 && i < g_nattempts) ? g_attempts[i] : 0; }
const char *wsfake_last_headers(void) { return g_headers; }
uint64_t wsfake_ping_count(void) { return g_pings_sent; }
