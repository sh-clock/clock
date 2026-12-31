/* fake_impl.c — freertos mutexes/event groups (real pthread), the
 * in-memory NVS, the platform stubs (wifi/event/netif/sntp) and the
 * base64 decoder for the net selftest. Task functions are no-ops:
 * this selftest drives sync_rows()/rows_batch_apply() directly. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "mbedtls/base64.h"
#include "lwip/apps/sntp.h"
#include "fake_time.h"

/* ---- compat: IDF's strlcpy (glibc has none) --------------------------- */
size_t strlcpy(char *dst, const char *src, size_t size)
{
    size_t sl = strlen(src);
    if (size) {
        size_t n = sl < size - 1 ? sl : size - 1;
        memcpy(dst, src, n);
        dst[n] = 0;
    }
    return sl;
}

/* ---- virtual time (net_task loop test; see fake_time.h) ---------------- */
static bool g_vtime;
static uint64_t g_vtime_us;
uint32_t fake_delay_calls;
uint32_t fake_last_delay_ticks;

void fake_time_enable(void)
{
    g_vtime = true;
}
void fake_time_advance_ms(uint32_t ms)
{
    if (g_vtime) {
        g_vtime_us += (uint64_t)ms * 1000u;
    }
}
uint64_t fake_time_now_us(void)
{
    return g_vtime ? g_vtime_us : 0;
}

int64_t esp_timer_get_time(void)
{
    if (g_vtime) {
        return (int64_t)g_vtime_us;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* ---- mutexes ------------------------------------------------------------ */
struct fs_mutex { pthread_mutex_t m; };
void vSemaphoreDelete(SemaphoreHandle_t m)
{
    pthread_mutex_destroy(&m->m);
    free(m);
}
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    struct fs_mutex *m = calloc(1, sizeof(*m));
    pthread_mutex_init(&m->m, NULL);
    return m;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t timeout)
{
    (void)timeout;   /* portMAX_DELAY -> plain lock (the code under test
                      * never uses a bounded timeout on these paths) */
    return pthread_mutex_lock(&m->m) == 0;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m)
{
    return pthread_mutex_unlock(&m->m) == 0;
}

/* ---- event groups (never actually waited on in this selftest) --------- */
struct fs_event_group { pthread_mutex_t m; EventBits_t bits; };
EventGroupHandle_t xEventGroupCreate(void)
{
    struct fs_event_group *g = calloc(1, sizeof(*g));
    pthread_mutex_init(&g->m, NULL);
    return g;
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits)
{
    pthread_mutex_lock(&g->m);
    g->bits |= bits;
    EventBits_t b = g->bits;
    pthread_mutex_unlock(&g->m);
    return b;
}
void xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits)
{
    pthread_mutex_lock(&g->m);
    g->bits &= ~bits;
    pthread_mutex_unlock(&g->m);
}
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
                                BaseType_t clear_on_exit, BaseType_t wait_all,
                                TickType_t ticks)
{
    if (g_vtime) {
        /* virtual time: never block for real. A hit returns at once;
         * a miss consumes the timeout on the virtual clock and returns
         * 0 (the net_task down-heartbeat path). */
        pthread_mutex_lock(&g->m);
        EventBits_t hit = g->bits & bits;
        if (hit && (!wait_all || hit == bits)) {
            if (clear_on_exit) {
                g->bits &= ~bits;
            }
            pthread_mutex_unlock(&g->m);
            return hit;
        }
        pthread_mutex_unlock(&g->m);
        g_vtime_us += (uint64_t)ticks * 1000u;
        return 0;
    }
    TickType_t waited = 0;
    for (;;) {
        pthread_mutex_lock(&g->m);
        EventBits_t hit = g->bits & bits;
        if (hit && (!wait_all || hit == bits)) {
            if (clear_on_exit) {
                g->bits &= ~bits;
            }
            pthread_mutex_unlock(&g->m);
            return hit;
        }
        pthread_mutex_unlock(&g->m);
        if (waited >= ticks) {
            return 0;
        }
        usleep(1000);
        waited += 1;
    }
}

/* ---- tasks (net_selftest steps net_task_step() directly; the create
 * shim only has to satisfy the linker for net_client_start) ------------ */
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, int stack,
                       void *arg, UBaseType_t prio, TaskHandle_t *h)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio;
    if (h) {
        *h = NULL;
    }
    return pdPASS;   /* pretend; nothing reads the handle */
}
void vTaskDelete(TaskHandle_t h) { (void)h; }
void vTaskDelay(TickType_t ticks)
{
    if (g_vtime) {
        fake_delay_calls++;
        fake_last_delay_ticks = (uint32_t)ticks;
        g_vtime_us += (uint64_t)ticks * 1000u;   /* time passes, no sleep */
        return;
    }
    (void)ticks;
}

/* ---- deterministic rand ------------------------------------------------ */
static uint32_t g_seed = 0x1234ABCD;
uint32_t esp_random(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}
void esp_fill_random(void *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ((uint8_t *)buf)[i] = (uint8_t)esp_random();
    }
}

/* ---- wifi / event / netif / sntp stubs ---------------------------------- */
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) { (void)mode; return ESP_OK; }
esp_err_t esp_wifi_set_config(wifi_interface_t iface, wifi_config_t *cfg)
{
    (void)iface; (void)cfg;
    return ESP_OK;
}
esp_err_t esp_wifi_start(void) { return ESP_OK; }
esp_err_t esp_wifi_stop(void) { return ESP_OK; }
esp_err_t esp_wifi_connect(void) { return ESP_OK; }
esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
                                     esp_event_handler_t h, void *arg)
{
    (void)base; (void)id; (void)h; (void)arg;
    return ESP_OK;
}
esp_err_t esp_netif_init(void) { return ESP_OK; }
void esp_netif_create_default_wifi_sta(void) {}
/* SNTP stubs COUNT calls: the net_task weekly-duty test observes the
 * duty without any real server. */
int fake_sntp_init_calls;
int fake_sntp_stop_calls;
void sntp_stop(void) { fake_sntp_stop_calls++; }
void sntp_init(void) { fake_sntp_init_calls++; }
void sntp_setservername(unsigned int idx, const char *server)
{
    (void)idx; (void)server;
}

/* ---- in-memory NVS ------------------------------------------------------ */
#define NVS_MAX 64
typedef struct {
    char ns[16];
    char key[16];
    uint8_t val[512];
    size_t len;
    int used;
} nvs_ent_t;
static nvs_ent_t g_nvs[NVS_MAX];

void nvs_test_wipe(void)
{
    memset(g_nvs, 0, sizeof(g_nvs));
}

void nvs_test_put(const char *ns, const char *key, const void *v, size_t len)
{
    for (int i = 0; i < NVS_MAX; i++) {
        if (!g_nvs[i].used ||
            (strcmp(g_nvs[i].ns, ns) == 0 && strcmp(g_nvs[i].key, key) == 0)) {
            snprintf(g_nvs[i].ns, sizeof(g_nvs[i].ns), "%s", ns);
            snprintf(g_nvs[i].key, sizeof(g_nvs[i].key), "%s", key);
            memcpy(g_nvs[i].val, v, len);
            g_nvs[i].len = len;
            g_nvs[i].used = 1;
            return;
        }
    }
    fprintf(stderr, "nvs_test_put: full\n");
    exit(1);
}

esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    (void)ns; (void)mode;
    *h = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }

static nvs_ent_t *nvs_find(const char *key)
{
    for (int i = 0; i < NVS_MAX; i++) {
        if (g_nvs[i].used && strcmp(g_nvs[i].key, key) == 0) {
            return &g_nvs[i];
        }
    }
    return NULL;
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    nvs_ent_t *e = nvs_find(key);
    if (!e) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (out == NULL) {
        /* real IDF (nvs_api.cpp nvs_get_str_or_blob): a NULL out is a
         * SIZE PROBE — writes the required size and returns ESP_OK.
         * The old fake returned ESP_ERR_INVALID_SIZE here, so
         * clock_row_cache_restore_nvs's two-step read never restored
         * anything under the harness (S52 T27 models the boot path). */
        *len = e->len;
        return ESP_OK;
    }
    if (*len < e->len) {
        *len = e->len;
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(out, e->val, e->len);
    *len = e->len;
    return ESP_OK;
}

esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *v)
{
    size_t l = 4;
    return nvs_get_blob(h, key, v, &l);
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    return nvs_get_blob(h, key, out, len);
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len)
{
    (void)h;
    if (len > 512) {
        return ESP_ERR_INVALID_SIZE;
    }
    nvs_test_put("", key, v, len);
    return ESP_OK;
}

esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v)
{
    return nvs_set_blob(h, key, &v, 4);
}

esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

/* ---- base64 decode (standard, mbedtls-compatible) ----------------------- */
static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int mbedtls_base64_decode(unsigned char *dst, size_t dlen, size_t *olen,
                         const unsigned char *src, size_t slen)
{
    size_t n = 0;
    /* strip padding into an effective length check */
    while (slen > 0 && (src[slen - 1] == '\n' || src[slen - 1] == '\r' ||
                        src[slen - 1] == ' ' || src[slen - 1] == '\t')) {
        slen--;
    }
    for (size_t i = 0; i < slen; i++) {
        if (src[i] == '\n' || src[i] == '\r' || src[i] == ' ' ||
            src[i] == '\t') {
            continue;
        }
        if (src[i] == '=') {
            break;   /* padding starts */
        }
        if (b64_val((char)src[i]) < 0) {
            return MBEDTLS_ERR_BASE64_INVALID_CHARACTER;
        }
        n++;
    }
    size_t need = (n / 4) * 3 + (n % 4 == 0 ? 0 : (n % 4) - 1);
    if (dlen < need) {
        *olen = need;
        return MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL;
    }
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < slen; i++) {
        if (src[i] == '\n' || src[i] == '\r' || src[i] == ' ' ||
            src[i] == '\t') {
            continue;
        }
        if (src[i] == '=') {
            break;
        }
        acc = (acc << 6) | (uint32_t)b64_val((char)src[i]);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            dst[o++] = (unsigned char)((acc >> bits) & 0xFF);
        }
    }
    *olen = o;
    return 0;
}

/* ---- esp_crt_bundle stub (referenced as a config value) ------------------ */
#include "esp_crt_bundle.h"
void esp_crt_bundle_attach(void) {}
