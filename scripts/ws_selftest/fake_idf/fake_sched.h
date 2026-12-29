/* fake_sched.h — virtual-time FreeRTOS/NVS core for the ws selftest
 * (single implementation in fake_impl.c; see run.sh). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
void fs_init(void);
uint64_t fs_now_ms(void);
void fs_stop_all(void);
/* test driver: advance virtual time to the earliest pending deadline,
 * fire due timers, run poll hooks — until real_deadline_us (CLOCK_REALTIME). */
void fs_pump(uint64_t real_deadline_us);
/* run ONLY the poll hooks until real_deadline_us — virtual time frozen
 * (settle rx/tx without racing the keepalive clock; see fake_impl.c) */
void fs_poll_only(uint64_t real_deadline_us);
/* virtual timer (fired from fs_pump under the global lock) */
typedef struct fs_timer fs_timer_t;
fs_timer_t *fs_timer_arm(uint64_t at_ms, void (*fn)(void *), void *arg);
void fs_timer_disarm(fs_timer_t *t);
/* queues (virtual-time timeouts) */
typedef struct fs_queue fs_queue_t;
fs_queue_t *fs_queue_create(int item_size, int cap);
int fs_queue_send(fs_queue_t *q, const void *item);
int fs_queue_try_recv(fs_queue_t *q, void *out, uint32_t timeout_ms);
/* mutex */
typedef struct fs_mutex fs_mutex_t;
fs_mutex_t *fs_mutex_create(void);
void fs_mutex_take(fs_mutex_t *m);
void fs_mutex_give(fs_mutex_t *m);
/* deterministic rand (jitter windows, not values, are asserted) */
uint32_t fs_rand(void);
/* reseed the deterministic rand with real entropy: the LIVE e2e
 * harness (scripts/live_e2e) uses fs_rand for GCM nonces and WS
 * frame masks — the fixed 0xC0FFEE seed would repeat nonces under
 * the same key on every run. Pure shim convenience; the virtual-
 * time selftests keep the fixed seed (their reproducibility
 * depends on it). */
void fs_rand_seed(uint32_t seed);
/* poll hooks run inside fs_pump between virtual advances */
void fs_poll_hook(void (*fn)(void *));
/* in-memory NVS */
typedef int nvs_handle_t;
#define NVS_READWRITE 1
#define NVS_READONLY 0
typedef struct { int dummy; } nvs_handle_dummy_t;
int nvs_open(const char *ns, int mode, nvs_handle_t *h);
void nvs_close(nvs_handle_t h);
int nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
int nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *v);
int nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len);
int nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v);
int nvs_commit(nvs_handle_t h);
/* test-only provisioning */
void nvs_test_put(const char *ns, const char *key, const void *v, size_t len);
void fs_lock(void);
void fs_unlock(void);

/* ---- NVS extras the P4-side sources use (p4_selftest, session 30) ---- */
#define ESP_ERR_NVS_NOT_FOUND 0x1102
int nvs_set_str(nvs_handle_t h, const char *key, const char *str);
int nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
int nvs_erase_key(nvs_handle_t h, const char *key);
