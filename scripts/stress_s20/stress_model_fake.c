/*
 * stress_model_fake.c — S20 stress harness app-model fake.
 *
 * A copy-adaptation of scripts/host_harness/ui_model_fake.c (which
 * this file replaces for the stress build) PLUS the cooperative-task
 * machinery that lets the REAL task code (alarm_engine.c 1 Hz loop,
 * audio_alarm.c executor loop, gltf_wallpaper.c 2 fps render loop) run
 * unmodified on the host:
 *
 *   - virtual esp_timer (driver-owned us counter; wp_render method)
 *   - xTaskCreate RECORDS entries; the driver runs them with a fuel
 *     budget; the blocking primitives (vTaskDelay /
 *     clock_time_wait_second / xQueueReceive-on-empty) longjmp back
 *   - a real byte-copied event queue
 *   - power-state recorders for every sensor_hal_* call power_modes.c
 *     makes (screen / LD2450 / LD6003 power, WS2812, SSD1306 on/off)
 *   - the audio + WS2812 sinks are the REAL sim_hw.c (compiled in) —
 *     sim_hw_audio_volume() is the same 5%->target formula as
 *     audio_hw.c, so ramp assertions cross-check the real arithmetic
 *   - gt911 sample API copied VERBATIM from the non-P4 branch of
 *     main/gt911_touch.c (the ONE shared mapping; the i2c-only parts
 *     of that file do not build on host)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "sdkconfig.h"
#include "clock_model.h"
#include "fake_idf/nvs.h"
#include "clock_app.h"
#include "power_modes.h"
#include "pps_time.h"
#include "sensor_hal.h"
#include "alarm_engine.h"
#include "bus_client.h"
#include "display.h"
#include "sim_hw.h"
#include "status_display.h"
#include "gt911.h"

#include <setjmp.h>
#include <freertos/task.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ================= the app object ================= */

/* REAL defaults (clock_settings_defaults in clock_app.c): 22:00 /
 * 07:00 / 5 lx / override on / 60% / 120 s / 10 min / wp on / 100%. */
static clock_app_t g_app = {
    .settings = {
        .night_start_hh = 22, .night_start_mm = 0,
        .day_start_hh = 7, .day_start_mm = 0,
        .night_lux_threshold = 5,
        .alarm_override_schedule = true,
        .alarm_volume_max = 60,
        .alarm_ramp_seconds = 120,
        .absence_timeout_min = 10,
        .wallpaper_on = true,
        .display_brightness = 100,
        .hardsw_period_min = 20,
    },
    /* statusbar inputs: a realistic mid-strength AP so line 2 reads
     * "C61:UP WIFI:84%" (status_display.c: 100*(rssi+100)/50, -58 ->
     * 84%) exactly like the visual-harness fixture. */
    .status = { .wifi_rssi = -58 },
};

clock_app_t *clock_app(void) { return &g_app; }
esp_err_t clock_app_init(void) { return ESP_OK; }

/* clock_mode_name — verbatim from clock_app.c (that file is not
 * compiled into the stress build; power_modes.c logs through it). */
static const char *const mode_names[CLOCK_MODE_COUNT] = {
    [CLOCK_MODE_ACTIVE]        = "ACTIVE",
    [CLOCK_MODE_DAY_IDLE]      = "DAY_IDLE",
    [CLOCK_MODE_NIGHT_STANDBY] = "NIGHT_STANDBY",
    [CLOCK_MODE_NIGHT_SLEEP]   = "NIGHT_SLEEP",
    [CLOCK_MODE_ALARM]         = "ALARM",
};
const char *clock_mode_name(clock_mode_t mode)
{
    if ((unsigned)mode < CLOCK_MODE_COUNT) {
        return mode_names[mode];
    }
    return "?";
}

void clock_settings_load(clock_settings_t *out) { *out = g_app.settings; }
void clock_settings_store(const clock_settings_t *in) { g_app.settings = *in; }
void clock_settings_defaults(clock_settings_t *s) { *s = g_app.settings; }

void clock_sensors_store(const clock_sensors_t *in) { g_app.sensors.data = *in; }
void clock_sensors_load(clock_sensors_t *out) { *out = g_app.sensors.data; }

size_t clock_row_cache_alarms(clock_alarm_t *out, size_t cap)
{
    size_t n = g_app.row_cache.alarm_count;
    if (n > cap) n = cap;
    memcpy(out, g_app.row_cache.alarms, n * sizeof(clock_alarm_t));
    return n;
}
void clock_row_cache_replace(const clock_alarm_t *alarms, size_t count)
{
    if (count > CLOCK_ALARM_MAX) count = CLOCK_ALARM_MAX;
    memcpy(g_app.row_cache.alarms, alarms, count * sizeof(clock_alarm_t));
    g_app.row_cache.alarm_count = count;
}
void clock_row_cache_set_last_fired(const char *alm_id, const char *date)
{
    for (size_t i = 0; i < g_app.row_cache.alarm_count; i++) {
        if (strcmp(g_app.row_cache.alarms[i].id, alm_id) == 0) {
            snprintf(g_app.row_cache.alarms[i].last_fired_date,
                     sizeof(g_app.row_cache.alarms[i].last_fired_date),
                     "%s", date);
        }
    }
}
esp_err_t clock_row_cache_restore_nvs(void) { return ESP_OK; }

/* in-memory NVS fake: blob store keyed by namespace+key (the
 * wakeword templates persist here on host). */

/* wake-word inject: the harness "speaks"; inmp441_read() (host branch)
 * plays it into the engine. One injection = one utterance, followed by
 * trailing silence (a real mic is continuous — the inter-word gap is
 * what flushes the live buffer between words). */
#include "inmp441.h"
#include "wake_word.h"
static int16_t s_inj[16000 + 8192];
static int s_inj_len, s_inj_pos;
void sensor_sim_wake_word_inject(ww_word_t word)
{
    s_inj_len = ww_sim_word_audio(word, s_inj,
                                  (int)(sizeof(s_inj) / sizeof(s_inj[0])));
    for (int i = s_inj_len; i < (int)(sizeof(s_inj) / sizeof(s_inj[0])); i++) {
        s_inj[i] = 0;   /* trailing silence */
    }
    s_inj_len = (int)(sizeof(s_inj) / sizeof(s_inj[0]));
    s_inj_pos = 0;
}
int inmp441_sim_pull(int16_t *out, int cap)
{
    int n = 0;
    while (n < cap && s_inj_pos < s_inj_len) {
        out[n++] = s_inj[s_inj_pos++];
    }
    return n;
}

esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    (void)ns; (void)mode;
    *h = 1;
    return ESP_OK;
}
static struct { char key[16]; uint8_t data[512]; size_t len; } g_nvs_blobs[8];
static size_t g_nvs_n;
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    for (size_t i = 0; i < g_nvs_n; i++) {
        if (strcmp(g_nvs_blobs[i].key, key) == 0) {
            if (*len < g_nvs_blobs[i].len) { return ESP_ERR_INVALID_SIZE; }
            memcpy(out, g_nvs_blobs[i].data, g_nvs_blobs[i].len);
            *len = g_nvs_blobs[i].len;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in, size_t len)
{
    (void)h;
    size_t i;
    for (i = 0; i < g_nvs_n; i++) {
        if (strcmp(g_nvs_blobs[i].key, key) == 0) { break; }
    }
    if (i == g_nvs_n) {
        if (i >= 8) { return ESP_ERR_NO_MEM; }
        snprintf(g_nvs_blobs[i].key, sizeof(g_nvs_blobs[i].key), "%s", key);
        g_nvs_n++;
    }
    if (len > sizeof(g_nvs_blobs[i].data)) { return ESP_ERR_INVALID_SIZE; }
    memcpy(g_nvs_blobs[i].data, in, len);
    g_nvs_blobs[i].len = len;
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    for (size_t i = 0; i < g_nvs_n; i++) {
        if (strcmp(g_nvs_blobs[i].key, key) == 0) {
            memmove(&g_nvs_blobs[i], &g_nvs_blobs[i + 1],
                    (g_nvs_n - i - 1) * sizeof(g_nvs_blobs[0]));
            g_nvs_n--;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }


/* fake calendar rows (verbatim from ui_model_fake.c — the calendar
 * view's data shape) */
static const clock_cal_bucket_t g_fake_cal[] = {
    { .events = {
        { .id = "d:11111111-1111-4111-8111-111111111111",
          .date_packed = (26u << 9) | (12u << 5) | 12u, .hh = 9, .mm = 30,
          .title = "Standup", .priority = 1 },
        { .id = "d:22222222-2222-4222-8222-222222222222",
          .date_packed = (26u << 9) | (12u << 5) | 12u, .hh = 18, .mm = 0,
          .title = "Dentist", .priority = 0 },
      }, .count = 2 },
    { .events = {
        { .id = "d:33333333-3333-4333-8333-333333333333",
          .date_packed = (26u << 9) | (12u << 5) | 14u, .hh = 7, .mm = 15,
          .title = "Flight to Tokyo", .priority = 2 },
      }, .count = 1 },
};
void clock_row_cache_cal(clock_cal_bucket_t *out, size_t *count_io)
{
    size_t n = g_app.row_cache.cal_bucket_count;
    if (n > *count_io) n = *count_io;
    memcpy(out, g_app.row_cache.cal_buckets, n * sizeof(clock_cal_bucket_t));
    *count_io = n;
}
void stress_seed_fake_cal(void)
{
    size_t n = sizeof(g_fake_cal) / sizeof(g_fake_cal[0]);
    memcpy(g_app.row_cache.cal_buckets, g_fake_cal, n * sizeof(clock_cal_bucket_t));
    g_app.row_cache.cal_bucket_count = n;
}
void harness_set_fake_cal(void) { stress_seed_fake_cal(); }

/* ================= virtual time ================= */

int64_t g_virt_us;                       /* driver-owned monotonic us */
int64_t esp_timer_get_time(void) { return g_virt_us; }

static time_t g_epoch;
static int32_t g_tz = 8 * 3600;

void clock_time_set_epoch(time_t t, int32_t tz)
{
    g_epoch = t;
    if (tz) g_tz = tz;
}
time_t clock_time_epoch(void) { return g_epoch; }
int32_t clock_time_tz_offset(void) { return g_tz; }
uint8_t clock_time_gps_signal(void) { return g_app.sensors.data.gps_signal; }
uint32_t clock_time_gps_uncertainty(void) { return g_app.sensors.data.gps_uncertainty; }
uint32_t pps_count(void) { return (uint32_t)(g_virt_us / 1000000LL); }
int64_t pps_last_offset_us(void) { return 0; }
int64_t pps_drift_usps(void) { return 0; }
esp_err_t pps_time_init(void) { return ESP_OK; }
/* sim_hw.c's pps_sim_edge() forwards here; on target this lives in
 * pps_time.c (the MCPWM capture ISR's bookkeeping). The real file
 * cannot build on host (driver/mcpwm_cap.h + esp_rom_sys.h), and this
 * harness OWNS time — the driver scripts the epoch directly through
 * clock_time_set_epoch(), so a PPS edge carries no information here:
 * pps_count() is derived from the virtual clock above. No-op. */
void pps_sim_mark_edge(void) { }

/* ================= cooperative fuel ================= */

jmp_buf g_task_jmp;
int g_task_fuel;
int g_task_yielded;            /* 1 when the last yield was a longjmp */

void stress_coop_yield(void)
{
    g_task_yielded = 1;
    longjmp(g_task_jmp, 1);
}

void clock_time_wait_second(void)
{
    /* the alarm engine's top-of-second block: one fuel per second */
    if (--g_task_fuel <= 0) {
        stress_coop_yield();
    }
}

/* ================= task registry ================= */

stress_task_rec_t g_task_reg[8];
int g_task_reg_n;

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       uint32_t stack_words, void *arg,
                       UBaseType_t prio, TaskHandle_t *out)
{
    (void)arg;
    if (g_task_reg_n >= 8) return pdFAIL;
    g_task_reg[g_task_reg_n++] = (stress_task_rec_t){ fn, name, stack_words, prio };
    if (out) *out = (TaskHandle_t)(intptr_t)(0x100 + g_task_reg_n);
    return pdPASS;
}

void vTaskDelay(TickType_t ticks)
{
    (void)ticks;                 /* cadence is virtual; count the block */
    if (--g_task_fuel <= 0) {
        stress_coop_yield();
    }
}

int stress_run_task(const char *name, int ticks)
{
    for (int i = 0; i < g_task_reg_n; i++) {
        if (strcmp(g_task_reg[i].name, name) == 0) {
            g_task_fuel = ticks;
            g_task_yielded = 0;
            if (setjmp(g_task_jmp) == 0) {
                g_task_reg[i].fn(NULL);
                return 1;       /* returned (should not happen: while(1)) */
            }
            return 0;           /* yielded via fuel longjmp */
        }
    }
    fprintf(stderr, "stress_run_task: no task '%s'\n", name);
    exit(2);
}

/* event tap (filled by xQueueSend; the driver drains it each second) */
struct {
    int kind;                    /* clock_alarm_event_kind_t */
    char alm[48];
} g_tap[64];
int g_tap_n;

/* ================= event queue ================= */

typedef struct {
    int depth, elem;
    uint8_t *buf;
    int head, count;
} fake_queue_t;

QueueHandle_t xQueueCreate(int depth, int elem_bytes)
{
    fake_queue_t *q = calloc(1, sizeof(fake_queue_t));
    q->depth = depth;
    q->elem = elem_bytes;
    q->buf = malloc((size_t)depth * (size_t)elem_bytes);
    return (QueueHandle_t)q;
}

BaseType_t xQueueSend(QueueHandle_t h, const void *item, TickType_t timeout)
{
    (void)timeout;
    fake_queue_t *q = (fake_queue_t *)h;
    if (q->count >= q->depth) return pdFAIL;
    memcpy(q->buf + (size_t)((q->head + q->count) % q->depth) * q->elem, item,
           (size_t)q->elem);
    q->count++;
    /* event tap: the harness observes what the REAL engine emits
     * (RING/SNOOZED/SILENCED/MISSED) so the run log can count fires. */
    if (q->elem == (int)sizeof(clock_alarm_event_t) && g_tap_n < 64) {
        const clock_alarm_event_t *ev = item;
        g_tap[g_tap_n].kind = ev->kind;
        snprintf(g_tap[g_tap_n].alm, sizeof(g_tap[0].alm), "%s",
                 ev->alarm.id);
        g_tap_n++;
    }
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t h, void *out, TickType_t timeout)
{
    (void)timeout;
    fake_queue_t *q = (fake_queue_t *)h;
    if (q->count == 0) {
        /* EMPTY: never pdFALSE (the real task would spin) — yield. */
        stress_coop_yield();
        return pdFALSE;         /* unreachable */
    }
    memcpy(out, q->buf + (size_t)q->head * q->elem, (size_t)q->elem);
    q->head = (q->head + 1) % q->depth;
    q->count--;
    return pdTRUE;
}

int stress_queue_count(QueueHandle_t h)
{
    return ((fake_queue_t *)h)->count;
}

/* ================= heap caps (PSRAM accounting) ================= */

static size_t s_psram_total, s_psram_peak;

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    s_psram_total += size;
    if (s_psram_total > s_psram_peak) s_psram_peak = s_psram_total;
    return malloc(size);
}
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps)
{
    (void)caps;
    s_psram_total += n * size;
    if (s_psram_total > s_psram_peak) s_psram_peak = s_psram_total;
    return calloc(n, size);
}
void *heap_caps_realloc(void *p, size_t size, uint32_t caps)
{
    (void)caps;
    return realloc(p, size);    /* accounting: coarse on purpose */
}
size_t stress_host_psram_total(void) { return s_psram_total; }
size_t stress_host_psram_peak(void) { return s_psram_peak; }

/* ================= log capture ================= */

char g_log_ring[64][200];
int g_log_ring_n;

void stress_log_capture(char level, const char *tag, const char *fmt, ...)
{
    char line[180];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("%c %s: %s\n", level, tag, line);
    if (g_log_ring_n < 64) {
        snprintf(g_log_ring[g_log_ring_n], sizeof(g_log_ring[0]),
                 "%c %s: %s", level, tag, line);
        g_log_ring_n++;
    }
}

bool stress_log_contains(const char *needle)
{
    for (int i = 0; i < g_log_ring_n; i++) {
        if (strstr(g_log_ring[i], needle)) return true;
    }
    return false;
}

/* ================= sensor_hal: power recorders + sinks ================= */

struct {
    int screen, ld2450, ld6003;        /* -1 unknown, 0 off, 1 on */
    int ssd1306_on;
    int screen_off_count, screen_on_count;
    int ld6003_off_count;
    int suspend_calls;     /* legacy direct-call wiring (pre-6e17932) */
    int telemetry_calls;   /* bus_client_telemetry() count (the current
                            * product wiring, power_modes.c:169) */
    int telemetry_night;   /* ...of which night-mode frames (the engine
                            * latches radios-suspended from these,
                            * bus_server.c:88) */
} g_pwr = {
    /* Boot state = the panel/radar hardware reset state, not -1: the
     * display driver leaves the panel ON after its init sequence and
     * the radar drivers raise EN at driver init (app_main boots in
     * ACTIVE and power_modes never re-applies ACTIVE, so no
     * apply_mode call flips them — the recorders would otherwise
     * read -1 "unknown" for the whole morning, which is not what the
     * hardware does). */
    .screen = 1, .ld2450 = 1, .ld6003 = 1, .ssd1306_on = 1,
};

void sensor_hal_ld2450_power(bool on) { g_pwr.ld2450 = on ? 1 : 0; }
void sensor_hal_ld6003_power(bool on)
{
    g_pwr.ld6003 = on ? 1 : 0;
    if (!on) g_pwr.ld6003_off_count++;
}
void sensor_hal_screen_power(bool on)
{
    g_pwr.screen = on ? 1 : 0;
    if (on) g_pwr.screen_on_count++; else g_pwr.screen_off_count++;
}
void sensor_hal_ssd1306_off(void) { g_pwr.ssd1306_on = 0; }
void sensor_hal_ssd1306_on(void) { g_pwr.ssd1306_on = 1; }

/* audio + LEDs: the REAL sim hardware sink (same ramp formula as
 * audio_hw.c; records the WS2812 pixels + volume envelope). */
void sensor_hal_alarm_ramp_start(int target_pct, int ramp_seconds)
{
    sim_hw_audio_ramp_start(target_pct, ramp_seconds);
}
void sensor_hal_alarm_ramp_stop(void) { sim_hw_audio_ramp_stop(); }
void sensor_hal_ws2812_flash(bool on) { sim_hw_ws2812_flash(on); }
void sensor_hal_ws2812_power(bool on) { sim_hw_ws2812_power(on); }
esp_err_t sensor_hal_audio_init(void) { return sim_hw_audio_init(); }
esp_err_t sensor_hal_ws2812_init(void) { return sim_hw_ws2812_init(); }
esp_err_t sensor_hal_ssd1306_init(void) { return ESP_OK; }

/* statusbar sink: the real render path into the driver's GDDRAM. */
void sensor_hal_ssd1306_statusbar(const clock_status_t *st,
                                  const clock_sensors_t *sn)
{
    status_display_render(st, sn);
}

void sensor_hal_poll_all(void) { /* the DRIVER applies the scripted snapshot */ }

/* Hard alarm toggle (S34): harness-flippable via the sim hook;
 * alarm_engine.c's interlock reads this. Default ON = old behavior. */
static bool s_alarm_sw = true;
bool sensor_hal_alarm_switch(void) { return s_alarm_sw; }
bool sensor_hal_alarm_switch_on(void) { return s_alarm_sw; }
void sensor_sim_alarm_switch_set(bool on) { s_alarm_sw = on; }
void sensor_hal_sim_alarm_switch_set(bool on) { s_alarm_sw = on; }

/* ================= bus client stubs ================= */

void bus_client_suspend_engine(bool suspend)
{
    g_pwr.suspend_calls++;
    g_app.status.c61_suspend = suspend;
}
void bus_client_send_exit_proof(const char *alm, const char *date)
{
    printf("BUS exit-proof %s %s\n", alm, date);
}
bool bus_client_engine_alive(void) { return true; }
void bus_client_telemetry(uint8_t clock_mode)   /* power_modes.c:169 */
{
    /* The current product wiring (6e17932): night radio-suspend travels
     * as TELEMETRY — bus_server.c latches radios_suspended from the
     * night modes it parses. Record the frames so the harness can prove
     * the signal actually leaves power_modes on every night entry. */
    g_pwr.telemetry_calls++;
    if (clock_mode == CLOCK_MODE_NIGHT_STANDBY ||
        clock_mode == CLOCK_MODE_NIGHT_SLEEP) {
        g_pwr.telemetry_night++;
    }
}

/* ================= display stubs ================= */

static int s_bl_pct = 100;
void display_set_backlight(uint8_t pct) { s_bl_pct = pct; }
int harness_backlight_pct(void) { return s_bl_pct; }
void display_backlight_user(void) {}

static int g_lock_depth;
void display_lock(void) { g_lock_depth++; }
void display_unlock(void) { g_lock_depth--; }
int stress_display_lock_depth(void) { return g_lock_depth; }
void display_power(bool on) { sensor_hal_screen_power(on); }

/* ================= alarm_opts (in-memory; from ui_model_fake.c) ===== */

#define FAKE_OPTS_MAX 16
static struct {
    char id[48];
    alarm_opts_t o;
    bool used;
} g_opts[FAKE_OPTS_MAX];

static int opts_slot(const char *id, bool create)
{
    int free_i = -1;
    for (int i = 0; i < FAKE_OPTS_MAX; i++) {
        if (g_opts[i].used && strcmp(g_opts[i].id, id) == 0) return i;
        if (!g_opts[i].used && free_i < 0) free_i = i;
    }
    if (create && free_i >= 0) {
        snprintf(g_opts[free_i].id, sizeof(g_opts[free_i].id), "%s", id);
        g_opts[free_i].used = true;
        return free_i;
    }
    return -1;
}

bool alarm_opts_load(const char *alm_id, alarm_opts_t *out)
{
    int i = opts_slot(alm_id, false);
    if (i < 0 || !(g_opts[i].o.flags & ALARM_OPT_ARMED)) return false;
    if (out) *out = g_opts[i].o;
    return true;
}
void alarm_opts_store(const char *alm_id, const alarm_opts_t *o)
{
    int i = opts_slot(alm_id, true);
    if (i >= 0) g_opts[i].o = *o;
}
void alarm_opts_clear(const char *alm_id)
{
    int i = opts_slot(alm_id, false);
    if (i >= 0) g_opts[i].used = false;
}

/* alarm_state (NVS on target): in-memory here; the engine only needs
 * suppression to survive a REBOOT, not a host run. */
static struct {
    char alm[48], date[11];
    bool used;
} g_state[16];
void alarm_state_save(const char *alm, const char *date)
{
    for (int i = 0; i < 16; i++) {
        if (g_state[i].used && strcmp(g_state[i].alm, alm) == 0) {
            snprintf(g_state[i].date, sizeof(g_state[i].date), "%s", date);
            return;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (!g_state[i].used) {
            g_state[i].used = true;
            snprintf(g_state[i].alm, sizeof(g_state[i].alm), "%s", alm);
            snprintf(g_state[i].date, sizeof(g_state[i].date), "%s", date);
            return;
        }
    }
}
void alarm_state_load_all(void) { /* nothing restored on a fresh run */ }

/* ================= GT911 sim (verbatim from gt911_touch.c) ============
 * copied from the non-P4 branch of main/gt911_touch.c — the ONE shared
 * raw->logical mapping + the inject/get sample pair the sim indev
 * (display.c sim_touch_indev_read) consumes. */
static portMUX_TYPE s_gt911_lock = portMUX_INITIALIZER_UNLOCKED;
static gt911_sample_t s_gt911_sample;

void gt911_touch_map(int32_t raw_x, int32_t raw_y,
                     int32_t *logical_x, int32_t *logical_y)
{
    int32_t lx = (GT911_LOGICAL_W - 1) - raw_y;
    int32_t ly = raw_x;
    if (lx < 0) lx = 0;
    if (lx > GT911_LOGICAL_W - 1) lx = GT911_LOGICAL_W - 1;
    if (ly < 0) ly = 0;
    if (ly > GT911_LOGICAL_H - 1) ly = GT911_LOGICAL_H - 1;
    *logical_x = lx;
    *logical_y = ly;
}

void gt911_get_sample(gt911_sample_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_gt911_lock);
    *out = s_gt911_sample;
    portEXIT_CRITICAL(&s_gt911_lock);
}

void gt911_inject_sample(const gt911_sample_t *in)
{
    if (!in) return;
    gt911_sample_t s = *in;
    if (s.x < 0) s.x = 0;
    if (s.x > GT911_LOGICAL_W - 1) s.x = GT911_LOGICAL_W - 1;
    if (s.y < 0) s.y = 0;
    if (s.y > GT911_LOGICAL_H - 1) s.y = GT911_LOGICAL_H - 1;
    portENTER_CRITICAL(&s_gt911_lock);
    s_gt911_sample = s;
    portEXIT_CRITICAL(&s_gt911_lock);
}

bool gt911_ready(void) { return false; }

/* harness helper kept from ui_model_fake.c (settings proofs use it) */
void harness_alarm_set(bool on) { (void)on; }
void harness_set_fake_sensors(void) {}
void harness_set_fake_alarms(void) {}


/* ---- added by the §8.5 session to keep this suite linkable -------
 * bus_client_send_sas_confirm: the v5.8 SAS UI hook — ui_settings.c's
 * MATCH/NO MATCH buttons (§8.5 step 3) call it through bus_client.h.
 * clock_row_cache_cal_events: the session-24 net-ingest stacked-day
 * read path ui_calendar.c grew; the fake serves it from the same
 * g_app.row_cache.cal_buckets mirror clock_row_cache_cal() reads
 * (flattening one packed date across buckets, like clock_app.c). */
void bus_client_send_sas_confirm(bool ok)
{
    printf("BUS sas-confirm %s\n", ok ? "match" : "mismatch");
}

size_t clock_row_cache_cal_events(uint16_t date_packed,
                                   clock_cal_event_t *out, size_t cap)
{
    size_t n = 0;
    for (size_t b = 0; b < g_app.row_cache.cal_bucket_count; b++) {
        const clock_cal_bucket_t *kb = &g_app.row_cache.cal_buckets[b];
        for (size_t e = 0; e < kb->count && n < cap; e++) {
            if (kb->events[e].date_packed == date_packed) {
                out[n++] = kb->events[e];
            }
        }
    }
    return n;
}
