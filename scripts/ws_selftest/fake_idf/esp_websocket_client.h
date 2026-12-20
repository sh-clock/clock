/* esp_websocket_client.h — POSIX-socket fake of the v1.2.0 component
 * for the host selftest. Matches the real API subset ws_client.c uses
 * (config fields, events, functions). The transport is a length-prefixed
 * record protocol over a loopback TCP socket owned by the test:
 *   [u8 rectype][u32be len][payload]  (0x02=bin frame, 0x09=ping)
 * The client state + attempt log are exposed for assertions. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_event.h"
#define WEBSOCKET_EVENT_ANY -1
typedef enum {
    WEBSOCKET_EVENT_ERROR = 0,
    WEBSOCKET_EVENT_CONNECTED,
    WEBSOCKET_EVENT_DISCONNECTED,
    WEBSOCKET_EVENT_DATA,
    WEBSOCKET_EVENT_CLOSED,
} esp_websocket_event_id_t;
typedef struct {
    const char *data_ptr;
    int data_len;
    bool fin;
    uint8_t op_code;
    void *user_context;
    int payload_len;
    int payload_offset;
} esp_websocket_event_data_t;
typedef struct esp_websocket_client_s esp_websocket_client_t;
typedef esp_websocket_client_t *esp_websocket_client_handle_t;
typedef struct {
    const char *uri;
    const char *headers;
    int buffer_size;
    esp_err_t (*crt_bundle_attach)(void *conf);
    size_t ping_interval_sec;
    bool disable_auto_reconnect;
    int reconnect_timeout_ms;
    int network_timeout_ms;
} esp_websocket_client_config_t;
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t c);
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t c);
bool esp_websocket_client_is_connected(esp_websocket_client_handle_t c);
int esp_websocket_client_send_bin(esp_websocket_client_handle_t c, const char *data, int len, int timeout);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t c, int event,
                                        esp_event_handler_t h, void *arg);
esp_err_t esp_websocket_client_set_ping_interval_sec(esp_websocket_client_handle_t c, size_t s);
/* fake extras */
void wsfake_set_port(int port);              /* test sets before start */
int wsfake_connect_attempts(void);
uint64_t wsfake_attempt_ms(int i);
const char *wsfake_last_headers(void);       /* bearer header check */
uint64_t wsfake_ping_count(void);
