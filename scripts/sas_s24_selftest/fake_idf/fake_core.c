/* fake_core.c — virtual-clock FreeRTOS + NVS + rand for the §8.5
 * selftest. The clock only moves via vTaskDelay/fake_ms_advance, so
 * the 60 s SETUP_WINDOW is testable in milliseconds of real time. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static pthread_mutex_t g_clk = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_nvs_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_ms;

int64_t esp_timer_get_time(void)
{
    pthread_mutex_lock(&g_clk);
    int64_t us = (int64_t)g_ms * 1000;
    pthread_mutex_unlock(&g_clk);
    return us;
}
uint64_t fake_ms_now(void)
{
    pthread_mutex_lock(&g_clk);
    uint64_t v = g_ms;
    pthread_mutex_unlock(&g_clk);
    return v;
}
void fake_ms_advance(uint64_t ms)
{
    pthread_mutex_lock(&g_clk);
    g_ms += ms;
    pthread_mutex_unlock(&g_clk);
}

void vTaskDelay(TickType_t ticks)
{
    fake_ms_advance(ticks);
    usleep(200);
}

/* Trampoline so no function-pointer cast is needed (a direct cast
 * void(*)(void*) -> void*(*)(void*) trips -Wcast-function-type under
 * -Wextra; firmware tasks also never return — they vTaskDelete out,
 * which pthread_exits this thread — so the spawn record is copied +
 * freed BEFORE fn runs, leak-free on every exit path). */
typedef struct { void (*fn)(void *); void *arg; } fake_spawn_t;
static void *task_trampoline(void *p)
{
    fake_spawn_t s = *(fake_spawn_t *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

BaseType_t xTaskCreate(void (*fn)(void *), const char *name, int stack,
                       void *arg, int prio, TaskHandle_t *h)
{
    (void)name; (void)stack; (void)prio;
    fake_spawn_t *s = malloc(sizeof(*s));
    if (!s) {
        return pdFALSE;
    }
    s->fn = fn;
    s->arg = arg;
    pthread_t t;
    if (pthread_create(&t, NULL, task_trampoline, s) != 0) {
        free(s);
        return pdFALSE;
    }
    pthread_detach(t);
    if (h) { *h = (TaskHandle_t)t; }
    return pdPASS;
}

void vTaskDelete(TaskHandle_t h)
{
    (void)h;
    pthread_exit(NULL);
}

typedef struct { pthread_mutex_t m; } fake_mutex_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    fake_mutex_t *m = calloc(1, sizeof(*m));
    pthread_mutex_init(&m->m, NULL);
    return (SemaphoreHandle_t)m;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t to)
{
    (void)to;
    pthread_mutex_lock(&((fake_mutex_t *)m)->m);
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m)
{
    pthread_mutex_unlock(&((fake_mutex_t *)m)->m);
    return pdTRUE;
}
void vSemaphoreDelete(SemaphoreHandle_t m)
{
    fake_mutex_t *fm = (fake_mutex_t *)m;
    pthread_mutex_destroy(&fm->m);
    free(fm);
}

static uint32_t g_seed = 0xC0FFEE;
uint32_t esp_random(void)
{
    pthread_mutex_lock(&g_clk);
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    uint32_t r = g_seed;
    pthread_mutex_unlock(&g_clk);
    return r;
}
void esp_fill_random(void *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ((uint8_t *)buf)[i] = (uint8_t)esp_random();
    }
}

/* ---- namespace-aware in-RAM NVS ---------------------------------------- */
#define NVS_MAX 64
#define KEY_MAX 16
static struct {
    char ns[16]; char key[KEY_MAX];
    uint8_t val[300]; size_t len; int used;
} g_nvs[NVS_MAX];

int nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    (void)ns; (void)mode;
    *h = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }

static int nvs_find(const char *ns, const char *key)
{
    for (int i = 0; i < NVS_MAX; i++) {
        if (g_nvs[i].used && strcmp(g_nvs[i].ns, ns) == 0 &&
            strcmp(g_nvs[i].key, key) == 0) {
            return i;
        }
    }
    return -1;
}

int nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    pthread_mutex_lock(&g_nvs_lock);
    int i = nvs_find("clock", key);
    int r = ESP_ERR_NVS_NOT_FOUND;
    if (i >= 0) {
        if (*len >= g_nvs[i].len) {
            memcpy(out, g_nvs[i].val, g_nvs[i].len);
            *len = g_nvs[i].len;
            r = ESP_OK;
        } else {
            r = ESP_ERR_NVS_NOT_FOUND;
        }
    }
    pthread_mutex_unlock(&g_nvs_lock);
    return r;
}

int nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    size_t l = *len;
    int r = nvs_get_blob(h, key, out, &l);
    if (r == ESP_OK) {
        *len = l;
    }
    return r;
}

int nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *v)
{
    size_t l = 4;
    return nvs_get_blob(h, key, v, &l) == ESP_OK && l == 4
               ? ESP_OK
               : ESP_ERR_NVS_NOT_FOUND;
}

int nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len)
{
    (void)h;
    if (strlen(key) >= KEY_MAX || len > sizeof(g_nvs[0].val)) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    pthread_mutex_lock(&g_nvs_lock);
    int i = nvs_find("clock", key);
    if (i < 0) {
        for (int j = 0; j < NVS_MAX; j++) {
            if (!g_nvs[j].used) { i = j; break; }
        }
        if (i < 0) {
            pthread_mutex_unlock(&g_nvs_lock);
            return ESP_ERR_NO_MEM;
        }
        g_nvs[i].used = 1;
        strncpy(g_nvs[i].ns, "clock", 15);
        strncpy(g_nvs[i].key, key, KEY_MAX - 1);
    }
    memcpy(g_nvs[i].val, v, len);
    g_nvs[i].len = len;
    pthread_mutex_unlock(&g_nvs_lock);
    return ESP_OK;
}

int nvs_set_str(nvs_handle_t h, const char *key, const char *v)
{
    return nvs_set_blob(h, key, v, strlen(v) + 1);
}

int nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v)
{
    return nvs_set_blob(h, key, &v, 4);
}

int nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

int fake_nvs_read(const char *ns, const char *key, void *out, size_t cap,
                  size_t *len)
{
    pthread_mutex_lock(&g_nvs_lock);
    int i = nvs_find(ns, key);
    int r = ESP_ERR_NVS_NOT_FOUND;
    if (i >= 0 && cap >= g_nvs[i].len) {
        memcpy(out, g_nvs[i].val, g_nvs[i].len);
        *len = g_nvs[i].len;
        r = ESP_OK;
    }
    pthread_mutex_unlock(&g_nvs_lock);
    return r;
}
