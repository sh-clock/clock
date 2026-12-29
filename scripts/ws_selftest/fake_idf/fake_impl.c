/* fake_impl.c — virtual-time scheduler + queues/mutexes/timers + NVS
 * for the ws selftest (see fake_sched.h). One global lock; the test's
 * fs_pump() is the only clock advancer. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "fake_sched.h"
#include "freertos/semphr.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_now_ms;
static int g_stop;

#define MAX_SLEEPERS 64
static uint64_t g_sleeper_dl[MAX_SLEEPERS]; static int g_sleeper_used[MAX_SLEEPERS];
#define MAX_TIMERS 16
struct fs_timer { uint64_t at; void (*fn)(void *); void *arg; int armed; };
static struct fs_timer g_timers[MAX_TIMERS];
#define MAX_HOOKS 4
static void (*g_hooks[MAX_HOOKS])(void *); static int g_nhooks;

void fs_lock(void) { pthread_mutex_lock(&g_lock); }
void fs_unlock(void) { pthread_mutex_unlock(&g_lock); }
uint64_t fs_now_ms(void) { return g_now_ms; }
void fs_init(void) { g_now_ms = 1740000000000ULL; g_stop = 0; }
void fs_stop_all(void) { g_stop = 1; pthread_cond_broadcast(&g_cond); }

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (uint64_t)t.tv_sec * 1000000ULL + t.tv_nsec / 1000; }

static int claim_sleeper(uint64_t dl)
{
    for (int i = 0; i < MAX_SLEEPERS; i++) if (!g_sleeper_used[i]) { g_sleeper_used[i] = 1; g_sleeper_dl[i] = dl; return i; }
    return -1;
}
static uint64_t min_deadline(void)
{
    uint64_t d = 0;
    for (int i = 0; i < MAX_SLEEPERS; i++) if (g_sleeper_used[i] && (d == 0 || g_sleeper_dl[i] < d)) d = g_sleeper_dl[i];
    for (int i = 0; i < MAX_TIMERS; i++) if (g_timers[i].armed && (d == 0 || g_timers[i].at < d)) d = g_timers[i].at;
    return d;
}
/* wait until virtual `dl` passes; wakes early on broadcast */
static void sleep_until(uint64_t dl)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 2 * 1000 * 1000;   /* 2 ms real step */
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    int slot = claim_sleeper(dl);
    while (g_now_ms < dl && !g_stop) {
        pthread_cond_timedwait(&g_cond, &g_lock, &ts);
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 2 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    }
    if (slot >= 0) g_sleeper_used[slot] = 0;
}
void vTaskDelayPublic(uint64_t ms) { fs_lock(); sleep_until(g_now_ms + ms); fs_unlock(); }

fs_timer_t *fs_timer_arm(uint64_t at_ms, void (*fn)(void *), void *arg)
{
    fs_lock();
    fs_timer_t *t = NULL;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!g_timers[i].armed) { g_timers[i].armed = 1; g_timers[i].at = at_ms; g_timers[i].fn = fn; g_timers[i].arg = arg; t = &g_timers[i]; break; }
    }
    fs_unlock();
    return t;
}
void fs_timer_disarm(fs_timer_t *t) { if (t) { fs_lock(); t->armed = 0; fs_unlock(); } }
void fs_poll_hook(void (*fn)(void *)) { if (g_nhooks < MAX_HOOKS) g_hooks[g_nhooks++] = fn; }

void fs_pump(uint64_t real_deadline_us)
{
    while (!g_stop) {
        void (*fns[MAX_TIMERS])(void *); void *args[MAX_TIMERS];
        int nf = 0;
        fs_lock();
        uint64_t d = min_deadline();
        if (d && d > g_now_ms) { g_now_ms = d; }
        /* fire due timers — snapshots only; the callbacks run OUTSIDE
         * g_lock (they re-arm via fs_timer_arm, which takes the lock) */
        for (int i = 0; i < MAX_TIMERS; i++) {
            if (g_timers[i].armed && g_timers[i].at <= g_now_ms) {
                g_timers[i].armed = 0;
                fns[nf] = g_timers[i].fn; args[nf] = g_timers[i].arg; nf++;
            }
        }
        pthread_cond_broadcast(&g_cond);
        fs_unlock();
        for (int j = 0; j < nf; j++) if (fns[j]) fns[j](args[j]);
        for (int i = 0; i < g_nhooks; i++) g_hooks[i](NULL);
        if (now_us() >= real_deadline_us) return;
        usleep(1000);
    }
}

/* Settle I/O WITHOUT advancing virtual time: run the poll hooks only.
 * Used between scripted interactions whose frames carry wall-clock ts
 * — a full fs_pump would race the clock through one keepalive tick per
 * iteration (~300 s virtual per ms) and every |now - ts| window check
 * would see stale frames. */
void fs_poll_only(uint64_t real_deadline_us)
{
    while (!g_stop) {
        for (int i = 0; i < g_nhooks; i++) g_hooks[i](NULL);
        if (now_us() >= real_deadline_us) return;
        usleep(1000);
    }
}

/* ---- queues / mutexes ---------------------------------------------------- */
struct fs_queue { int item, cap, head, count; char *buf; pthread_mutex_t m; };
fs_queue_t *fs_queue_create(int item_size, int cap)
{
    fs_queue_t *q = calloc(1, sizeof(*q));
    q->item = item_size; q->cap = cap; q->buf = malloc((size_t)item_size * cap);
    pthread_mutex_init(&q->m, NULL);
    return q;
}
int fs_queue_send(fs_queue_t *q, const void *item)
{
    pthread_mutex_lock(&q->m);
    if (q->count >= q->cap) { pthread_mutex_unlock(&q->m); return 0; }
    int tail = (q->head + q->count) % q->cap;
    memcpy(q->buf + (size_t)tail * q->item, item, (size_t)q->item);
    q->count++;
    pthread_mutex_unlock(&q->m);
    fs_lock(); pthread_cond_broadcast(&g_cond); fs_unlock();
    return 1;
}
/* Real xQueueReceive semantics: a send wakes a blocked receiver
 * IMMEDIATELY — waiting for the virtual deadline would only re-check
 * the queue when the pump advances time (and a message queued "now"
 * would look hours stale once the clock raced ahead). So the queue is
 * re-checked after EVERY wake, including each 2 ms real-time step. */
int fs_queue_try_recv(fs_queue_t *q, void *out, uint32_t timeout_ms)
{
    struct timespec ts;
    int slot = -1;
    uint64_t dl = 0;
    fs_lock();
    if (timeout_ms != 0xFFFFFFFFu) {
        slot = claim_sleeper(g_now_ms + timeout_ms);   /* pump advances us */
        dl = slot >= 0 ? g_sleeper_dl[slot] : g_now_ms + timeout_ms;
    }
    for (;;) {
        pthread_mutex_lock(&q->m);
        if (q->count > 0) {
            memcpy(out, q->buf + (size_t)q->head * q->item, (size_t)q->item);
            q->head = (q->head + 1) % q->cap; q->count--;
            pthread_mutex_unlock(&q->m);
            if (slot >= 0) g_sleeper_used[slot] = 0;
            fs_unlock();
            return 1;
        }
        pthread_mutex_unlock(&q->m);
        if ((dl && g_now_ms >= dl) || g_stop) {
            int dying = g_stop;
            if (slot >= 0) g_sleeper_used[slot] = 0;
            fs_unlock();
            if (dying) {
                /* fs_stop_all() fired: the process is on its way out.
                 * Returning instantly makes the caller (the ws task) hot-
                 * loop — timeout -> keepalive tick -> send/log attempts
                 * racing exit() teardown (observed SIGSEGV / ASan
                 * double-free in stdio, ~hundreds of noise log lines).
                 * Park 100 ms per wake so the dying task stops spinning
                 * against process exit. */
                usleep(100000);
            }
            return 0;
        }
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 2 * 1000 * 1000;   /* 2 ms real step */
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_cond, &g_lock, &ts);
    }
}
struct fs_mutex { pthread_mutex_t m; };
fs_mutex_t *fs_mutex_create(void) { fs_mutex_t *m = calloc(1, sizeof(*m)); pthread_mutex_init(&m->m, NULL); return m; }
void fs_mutex_take(fs_mutex_t *m) { pthread_mutex_lock(&m->m); }
void fs_mutex_give(fs_mutex_t *m) { pthread_mutex_unlock(&m->m); }

/* ---- deterministic rand -------------------------------------------------- */
static uint32_t g_seed = 0xC0FFEE;
uint32_t fs_rand(void) { fs_lock(); g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; uint32_t r = g_seed; fs_unlock(); return r; }
void fs_rand_seed(uint32_t seed) { fs_lock(); g_seed = seed; fs_unlock(); }
uint32_t esp_random(void) { return fs_rand(); }
void esp_fill_random(void *buf, size_t len) { for (size_t i = 0; i < len; i++) ((uint8_t *)buf)[i] = (uint8_t)fs_rand(); }

/* ---- FreeRTOS surface ---------------------------------------------------- */
typedef void (*task_fn_t)(void *);
/* pthread_t registry — no heap: the handle the caller may keep points
 * into this array (vTaskDelete is not used by this harness; the task
 * list is bounded and tiny). Keeps LeakSanitizer clean. */
#define MAX_TASKS 8
static pthread_t g_tasks[MAX_TASKS]; static int g_ntasks;
int xTaskCreatePub(task_fn_t fn, const char *name, int stack, void *arg, int prio, void **h)
{
    (void)name; (void)stack; (void)prio;
    if (g_ntasks >= MAX_TASKS) return 0;
    if (pthread_create(&g_tasks[g_ntasks], NULL, (void *(*)(void *))fn, arg) != 0) return 0;
    if (h) *h = &g_tasks[g_ntasks];
    g_ntasks++;
    return 1;
}
void vTaskDelayPub(uint32_t ms) { vTaskDelayPublic(ms); }

/* ---- NVS ------------------------------------------------------------------ */
/* val sized for the P4-side row-cache mirror blob (up to 12
 * clock_alarm_t ≈ 1680 B, clock_app.c clock_row_cache_save_nvs) — the
 * p4_selftest drives the real clock_app.c path; 256 B (the original
 * size) silently overflowed on every replace. */
#define NVS_VAL_MAX 2048
#define NVS_MAX 32
static struct { char ns[16]; char key[16]; uint8_t val[NVS_VAL_MAX]; size_t len; int used; } g_nvs[NVS_MAX];
int nvs_open(const char *ns, int mode, nvs_handle_t *h) { (void)ns; (void)mode; *h = 1; return 0; }
void nvs_close(nvs_handle_t h) { (void)h; }
int nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{ (void)h; for (int i = 0; i < NVS_MAX; i++) if (g_nvs[i].used && strcmp(g_nvs[i].key, key) == 0) { if (*len < g_nvs[i].len) return 0x1102; memcpy(out, g_nvs[i].val, g_nvs[i].len); *len = g_nvs[i].len; return 0; } return 0x1102; }
int nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *v)
{ size_t l = 4; uint32_t tmp; int r = nvs_get_blob(h, key, &tmp, &l); if (r == 0 && l == 4) { *v = tmp; return 0; } return 0x1102; }
int nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len)
{ (void)h; if (len > NVS_VAL_MAX) return 0x1102; int slot = -1; for (int i = 0; i < NVS_MAX; i++) { if (g_nvs[i].used && strcmp(g_nvs[i].key, key) == 0) { slot = i; break; } if (!g_nvs[i].used && slot < 0) slot = i; } if (slot < 0) return 0x1102; g_nvs[slot].used = 1; strncpy(g_nvs[slot].key, key, 15); memcpy(g_nvs[slot].val, v, len); g_nvs[slot].len = len; return 0; }
int nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v) { return nvs_set_blob(h, key, &v, 4); }
int nvs_commit(nvs_handle_t h) { (void)h; return 0; }
void nvs_test_put(const char *ns, const char *key, const void *v, size_t len)
{ nvs_handle_t h; nvs_open(ns, 0, &h); strncpy(g_nvs[0].ns, ns, 15); nvs_set_blob(h, key, v, len); }

/* public wrappers used by the freertos header macros */
int xTaskCreatePubImpl(void (*fn)(void *), const char *name, int stack, void *arg, int prio, void **h)
{ return xTaskCreatePub(fn, name, stack, arg, prio, h); }

fs_queue_t *xQueueCreatePubImpl(int cap, int item) { return fs_queue_create(item, cap); }
int xQueueSendPubImpl(fs_queue_t *q, const void *item) { return fs_queue_send(q, item); }
int xQueueRecvPubImpl(fs_queue_t *q, void *out, uint32_t ms) { return fs_queue_try_recv(q, out, ms); }
void *xSemaphoreCreateMutexPubImpl(void) { return fs_mutex_create(); }
int xSemaphoreTakePubImpl(void *m, uint32_t to) { (void)to; fs_mutex_take(m); return 1; }
int xSemaphoreGivePubImpl(void *m) { fs_mutex_give(m); return 1; }
void vTaskDelay(uint32_t ms) { vTaskDelayPublic(ms); }

/* ---- NVS extras (p4_selftest): string values + erase ----------------------- */
int nvs_set_str(nvs_handle_t h, const char *key, const char *str)
{
    return nvs_set_blob(h, key, str, strlen(str) + 1);
}
int nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    size_t l = *len;
    int r = nvs_get_blob(h, key, out, &l);
    if (r == 0 && l >= 1) {
        out[l - 1] = 0;   /* tolerate a stored non-NUL blob */
        *len = l;
    }
    return r;
}
int nvs_erase_key(nvs_handle_t h, const char *key)
{
    for (int i = 0; i < NVS_MAX; i++) {
        if (g_nvs[i].used && strcmp(g_nvs[i].key, key) == 0) {
            g_nvs[i].used = 0;
            return 0;
        }
    }
    return 0x1102;   /* ESP_ERR_NVS_NOT_FOUND */
}
void vSemaphoreDelete(SemaphoreHandle_t m) { (void)m; /* leak-by-design: bounded test lifetimes */ }

/* Hard alarm switch stubs (S38): the REAL alarm_engine.c now reads the
 * physical ALM_SW GPIO (S34). On the ws P4-hop host build there is no
 * GPIO — the switch is a static the p4_selftest can flip via the
 * *_set hook to script switch-on/off scenarios. */
static bool ws_alarm_sw_on = true;
bool sensor_hal_alarm_switch(void) { return ws_alarm_sw_on; }
bool sensor_hal_alarm_switch_on(void) { return ws_alarm_sw_on; }
void ws_fake_alarm_switch_set(bool on) { ws_alarm_sw_on = on; }
