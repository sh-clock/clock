/*
 * sensor_history.c — persistent sensor history store (the STORE half of
 * the "historical graph of the sensor readings" requirement).
 *
 * Layers:
 *   RAM ring     — one ring per sensor_hist_kind_t, minute samples,
 *                  CONFIG_CLOCK_SD_HISTORY_RAM_HOURS hours (default 48).
 *   CSV layer    — one line per minute, daily files <root>/YYYY-MM-DD.csv,
 *                  columns ts,co2,hr,temp,hum,lux (ts = unix minutes;
 *                  empty field = no valid reading that minute).
 *
 * Backends (same CSV format through the same POSIX/VFS file API, so
 * the graph UI is target-agnostic):
 *   P4    TF card on the WT9932P4-TINY [J5] slot — SDMMC slot 0, 4-bit,
 *         card power via the on-chip LDO VO4 (channel 4), FATFS at
 *         /sdcard (IDF sd_card example pattern, verbatim-style).
 *         Vendor user guide pin table (microSD slot pins 1..8):
 *         DAT2=IO41 DAT3=IO42 CMD=IO44 VDD=LDO_VO4 CLK=IO43
 *         VSS=GND  DAT0=IO39 DAT1=IO40 — the ESP32-P4 slot-0 fixed
 *         IOMUX pins, so SDMMC_SLOT_CONFIG_DEFAULT needs no remap.
 *   host  plain files under $SENSOR_HISTORY_DIR (default
 *         /tmp/clock_history) — for the graph-UI harness and selftest.
 *   off   CONFIG_CLOCK_SD_HISTORY=n: RAM window only, honest desc().
 *
 * Wear awareness: one line (~50 B) per minute, committed only every 64
 * lines or 5 minutes of uptime, whichever comes first (one write+fsync
 * per commit); daily rollover; daily files older than
 * CONFIG_CLOCK_SD_HISTORY_RETAIN_DAYS are pruned. Up to 64 lines / 5
 * minutes of the CSV tail may be lost on power cut (bounded window);
 * the RAM rings are never lost while powered.
 *
 * Clock honesty: timestamps come from clock_time_epoch(). Before the
 * first GPS fix that is the build-time fallback epoch; samples taken
 * then carry that (wrong) timestamp and age out of the query windows
 * once the clock is set — the store never blocks on time sync.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "sensor_history.h"
#include "pps_time.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ---- backend selection ------------------------------------------------ */

#define SENSOR_HIST_BACKEND_HOST  1   /* plain files on the host harness */
#define SENSOR_HIST_BACKEND_SDMMC 2   /* P4: TF card via SDMMC + FATFS   */
#define SENSOR_HIST_BACKEND_NONE  4   /* no persistent layer             */

#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__))
/* Host build (graph-UI harness / selftest): plain stdio file backend.
 * SENSOR_HISTORY_NO_STORAGE is a selftest hook to compile the
 * "persistent layer disabled" branch on host. */
#if defined(SENSOR_HISTORY_NO_STORAGE)
#define SENSOR_HIST_BACKEND SENSOR_HIST_BACKEND_NONE
#else
#define SENSOR_HIST_BACKEND SENSOR_HIST_BACKEND_HOST
#endif
#include "esp_log.h"
#include "esp_timer.h"
#include <pthread.h>
#else
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#if CONFIG_CLOCK_SD_HISTORY && CONFIG_IDF_TARGET_ESP32P4
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#define SENSOR_HIST_BACKEND SENSOR_HIST_BACKEND_SDMMC
#else
#define SENSOR_HIST_BACKEND SENSOR_HIST_BACKEND_NONE
#endif
#endif

#if SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_SDMMC && \
    CONFIG_SOC_SDMMC_IO_POWER_EXTERNAL
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#define SENSOR_HIST_PWR_LDO 1
#endif

static const char *TAG = "history";

/* ---- tunables ---------------------------------------------------------- */

#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__))
#define SENSOR_HIST_RAM_HOURS   48    /* host harness: fixed window */
#define SENSOR_HIST_RETAIN_DAYS 30
#else
#define SENSOR_HIST_RAM_HOURS   CONFIG_CLOCK_SD_HISTORY_RAM_HOURS
#define SENSOR_HIST_RETAIN_DAYS CONFIG_CLOCK_SD_HISTORY_RETAIN_DAYS
#endif
#define SENSOR_HIST_RAM_MINUTES ((SENSOR_HIST_RAM_HOURS) * 60)

#define HIST_FLUSH_LINES 64u          /* commit batch: max lines        */
#define HIST_FLUSH_SECS  300u         /* commit batch: max uptime (5 min) */
#define HIST_WBUF_SIZE   4096         /* pending CSV bytes               */
#define HIST_LINE_MAX    96

/* ---- lock (rings + minute state) --------------------------------------- */

#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__))
static pthread_mutex_t s_hist_lock = PTHREAD_MUTEX_INITIALIZER;
#define HIST_LOCK()   pthread_mutex_lock(&s_hist_lock)
#define HIST_UNLOCK() pthread_mutex_unlock(&s_hist_lock)
#else
static portMUX_TYPE s_hist_mux = portMUX_INITIALIZER_UNLOCKED;
#define HIST_LOCK()   portENTER_CRITICAL(&s_hist_mux)
#define HIST_UNLOCK() portEXIT_CRITICAL(&s_hist_mux)
#endif

/* ---- RAM rings ---------------------------------------------------------- */

typedef struct {
    uint32_t ts_min;    /* unix minutes */
    float val;
} hist_sample_t;

typedef struct {
    hist_sample_t buf[SENSOR_HIST_RAM_MINUTES];
    uint16_t head;      /* index of the NEXT write */
    uint16_t count;
} hist_ring_t;

#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY)
#include "esp_attr.h"
/* 113 KB of rings: internal SRAM is scarce; every PSRAM target moves
 * the rings to external RAM. */
#define HIST_RING_ATTR EXT_RAM_BSS_ATTR
#else
#define HIST_RING_ATTR
#endif
HIST_RING_ATTR static hist_ring_t s_ring[SENSOR_HIST_KIND_COUNT];
static uint32_t s_cur_min;    /* last minute recorded live (0 = none) */

/* ---- writer-section sequence counter (query-path seqlock) -----------
 * The rings are SINGLE-PRODUCER: every mutation happens inside a
 * HIST_LOCK()'d writer section (sensor_history_push on the sensor task,
 * hist_backfill at boot), samples are immutable once committed, and
 * apart from the newest-slot same-minute overwrite (reboot backfill +
 * push inside the same minute) only head/count ever advance. The
 * classic seqcount is adapted here to the existing lock: the WRITER
 * bumps this counter on both sides of every mutating section, and the
 * READER (sensor_history_query, the UI task) takes HIST_LOCK() only
 * for two O(1) snapshots — (seq, head, count) before the scan and
 * (seq) after — so the ring scan + sample copy (a PSRAM walk that
 * costs ~0.5-1 ms with IRQs masked) runs entirely
 * OUTSIDE the critical section. Plain static (NOT HIST_RING_ATTR): it
 * lives in internal SRAM even on PSRAM builds, so the locked
 * snapshots never touch external RAM. */
static uint32_t s_hist_seq;

/* Query-path diagnostics (harness-only observability: the selftest
 * asserts the optimistic path is actually exercised under concurrency —
 * a query that silently always fell back to the locked scan would pass
 * every tear check while proving nothing). Approximate (unlocked). */
static uint32_t s_q_optimistic;   /* returned first-try, seq stable   */
static uint32_t s_q_detects;      /* scan attempts discarded (tears)  */
static uint32_t s_q_locked;       /* bounded-retry fallbacks taken    */

void sensor_history_query_diag(uint32_t *optimistic, uint32_t *detects,
                               uint32_t *locked)
{
    if (optimistic) { *optimistic = s_q_optimistic; }
    if (detects)    { *detects = s_q_detects; }
    if (locked)     { *locked = s_q_locked; }
}

typedef struct {
    uint32_t ts_min;
    float val[SENSOR_HIST_KIND_COUNT];
    bool valid[SENSOR_HIST_KIND_COUNT];
} hist_row_t;

/* Ring insert, called under HIST_LOCK(). Keeps each ring time-ordered:
 * newer ts appends, same ts overwrites, older ts is dropped (clock
 * stepped back — do not rewind history). */
static void hist_ring_insert(int kind, uint32_t ts_min, float v)
{
    hist_ring_t *r = &s_ring[kind];
    if (r->count > 0) {
        uint16_t newest = (uint16_t)((r->head + SENSOR_HIST_RAM_MINUTES - 1) %
                                     SENSOR_HIST_RAM_MINUTES);
        if (ts_min < r->buf[newest].ts_min) {
            return;
        }
        if (ts_min == r->buf[newest].ts_min) {
            r->buf[newest].val = v;
            return;
        }
    }
    r->buf[r->head].ts_min = ts_min;
    r->buf[r->head].val = v;
    r->head = (uint16_t)((r->head + 1) % SENSOR_HIST_RAM_MINUTES);
    if (r->count < SENSOR_HIST_RAM_MINUTES) {
        r->count++;
    }
}

/* Wall-clock floor (2020-01-01, epoch minutes): below it the clock is
 * unset (cold boot pre-GPS-fix) — nothing may be recorded or backfilled. */
#define HIST_EPOCH_VALID_MIN (1577836800u / 60u)
#if SENSOR_HIST_BACKEND != SENSOR_HIST_BACKEND_NONE
static bool s_backfill_pending;   /* init pre-GPS-fix: backfill deferred */
#endif

static void hist_csv_append(const hist_row_t *row);
#if SENSOR_HIST_BACKEND != SENSOR_HIST_BACKEND_NONE
static void hist_backfill(uint32_t now_min);
#endif

static void hist_row_from_snap(const clock_sensors_t *snap, hist_row_t *row)
{
    memset(row, 0, sizeof *row);
    row->ts_min = (uint32_t)(clock_time_epoch() / 60);
    row->val[SENSOR_HIST_CO2] = snap->co2_ppm;
    row->valid[SENSOR_HIST_CO2] = snap->co2_valid;
    /* HR: 0 bpm means "not detectable" (clock_model.h) — a gap. */
    row->val[SENSOR_HIST_HR] = (float)snap->heart_rate_bpm;
    row->valid[SENSOR_HIST_HR] = snap->hr_valid && snap->heart_rate_bpm != 0;
    /* Temp/RH ride the SCD30 validity (same measurement). */
    row->val[SENSOR_HIST_TEMP] = snap->temperature_c;
    row->valid[SENSOR_HIST_TEMP] = snap->co2_valid;
    row->val[SENSOR_HIST_HUM] = snap->humidity_pct;
    row->valid[SENSOR_HIST_HUM] = snap->co2_valid;
    row->val[SENSOR_HIST_LUX] = snap->lux;
    row->valid[SENSOR_HIST_LUX] = snap->lux_valid;
}

void sensor_history_push(const clock_sensors_t *snap)
{
    if (!snap) {
        return;
    }
    hist_row_t row;
    hist_row_from_snap(snap, &row);
    if (row.ts_min < HIST_EPOCH_VALID_MIN) {
        return;   /* clock unset (pre-GPS fix): nothing to record yet */
    }
#if SENSOR_HIST_BACKEND != SENSOR_HIST_BACKEND_NONE
    if (s_backfill_pending) {
        /* Storage init ran before the clock was set: retry the boot
         * backfill now (single writer: the sensor task). */
        s_backfill_pending = false;
        hist_backfill(row.ts_min);
    }
#endif

    bool any = false;
    for (int k = 0; k < SENSOR_HIST_KIND_COUNT; k++) {
        any = any || row.valid[k];
    }
    if (!any) {
        return;   /* nothing valid this push: leave the minute unconsumed */
    }

    HIST_LOCK();
    if (row.ts_min < s_cur_min) {   /* clock stepped back: never rewind */
        HIST_UNLOCK();
        return;
    }
    if (row.ts_min == s_cur_min) {  /* minute already recorded */
        HIST_UNLOCK();
        return;
    }
    s_cur_min = row.ts_min;
    s_hist_seq++;               /* seqlock: writer section begins (odd) */
    for (int k = 0; k < SENSOR_HIST_KIND_COUNT; k++) {
        if (row.valid[k]) {
            hist_ring_insert(k, row.ts_min, row.val[k]);
        }
    }
    s_hist_seq++;               /* seqlock: writer section ends (even) */
    HIST_UNLOCK();

    hist_csv_append(&row);   /* no-op when storage is off/degraded */
}

/* Scan+copy the visible window of one ring, given a (head, count)
 * VIEW of it. Rings are time-ordered (hist_ring_insert appends newer
 * timestamps and drops older ones), so the window (cutoff, now_min] is
 * the contiguous tail: walk BACKWARDS from the newest sample until the
 * first out-of-window timestamp — this touches only the visible
 * window plus one sample, never the whole ring. Used by both query
 * paths (optimistic + locked fallback) so the windowing semantics
 * cannot drift between them.
 *
 * Returns the number of samples written; a counting query (max_n==0 /
 * NULL arrays) returns the total without writing anything. */
static size_t hist_query_window(const hist_ring_t *r, uint16_t head,
                                uint16_t count, uint32_t now_min,
                                uint64_t cutoff,
                                uint32_t *out_ts_min, float *out_val,
                                size_t max_n)
{
    if (count == 0) {
        return 0;
    }
    uint16_t newest = (uint16_t)((head + SENSOR_HIST_RAM_MINUTES - 1) %
                                 SENSOR_HIST_RAM_MINUTES);
    uint32_t total = 0;
    uint16_t oldest_win = 0;
    bool any = false;
    for (uint16_t i = 0; i < count; i++) {
        uint16_t idx = (uint16_t)((newest + SENSOR_HIST_RAM_MINUTES - i) %
                                  SENSOR_HIST_RAM_MINUTES);
        uint32_t ts = r->buf[idx].ts_min;
        if (ts <= cutoff) {
            break;              /* ordered: every older sample is out */
        }
        if (ts <= now_min) {    /* future samples (clock stepped back) */
            total++;
            oldest_win = idx;   /* newest-to-oldest: last hit = oldest */
            any = true;
        }
    }
    if (!any || max_n == 0 || !out_ts_min || !out_val) {
        return total;
    }
    size_t n = ((size_t)total < max_n) ? total : max_n;
    uint32_t skip = total - (uint32_t)n;   /* keep the NEWEST n */
    for (uint32_t i = 0; i < n; i++) {
        uint16_t idx = (uint16_t)((oldest_win + skip + i) %
                                  SENSOR_HIST_RAM_MINUTES);
        out_ts_min[i] = r->buf[idx].ts_min;
        out_val[i] = r->buf[idx].val;
    }
    return n;
}

/* Bounded optimistic attempts before the locked fallback. On target
 * the producer pushes once per minute, so a retry (a writer section
 * racing the scan) is essentially never needed; the bound only matters
 * under an artificial hammering producer (selftest), where falling
 * back beats unbounded starvation. */
#define HIST_QUERY_ATTEMPTS 8

size_t sensor_history_query(sensor_hist_kind_t kind, uint32_t hours,
                            uint32_t *out_ts_min, float *out_val,
                            size_t max_n)
{
    if ((int)kind < 0 || kind >= SENSOR_HIST_KIND_COUNT) {
        return 0;
    }
    uint32_t now_min = (uint32_t)(clock_time_epoch() / 60);
    /* Window: strictly newer than now - hours*3600, never in the
     * future. Samples are time-ordered, so the window is the
     * contiguous middle-to-newest part of the ring. Underflow guard
     * (wave-10 P3): hours*60 > now_min (boot before the first GPS fix,
     * epoch ~0) used to wrap the u64 cutoff to a huge value, making
     * the "newer than cutoff" test pass for EVERY sample; clamp to
     * "everything older than now" instead. */
    uint64_t cutoff = (uint64_t)hours * 60u >= (uint64_t)now_min
        ? 0
        : (uint64_t)now_min - (uint64_t)hours * 60u;

    /* ---- optimistic read (seqlock) --------------------------------
     * WHY A TORNED SAMPLE CANNOT BE RETURNED. Every ring mutation
     * happens inside a HIST_LOCK()'d writer section that first
     * increments s_hist_seq (before touching head/count/buf) and
     * increments it again when done; the reader brackets its scan
     * with two O(1) locked snapshots and retries whenever the counter
     * moved. The lock itself provides the ordering that makes the
     * validation airtight without any further barriers:
     *
     *  - A writer section that STARTED between the reader's two
     *    locked sections had already incremented the counter before
     *    its first mutation, under the lock; the reader's second
     *    locked read cannot miss that increment (the portENTER/pthread
     *    critical-section acquire orders it: the writer's release
     *    happens-before the reader's next acquire, on the target via
     *    the spinlock's atomic acquire/release + IRQ masking, on the
     *    host via the mutex). So "seq unchanged" implies NO writer
     *    section ran between the two snapshots — hence no mutation.
     *  - The ring payload loads sit between the two locked sections
     *    in program order and cannot be hoisted above / sunk below
     *    them by the compiler: HIST_LOCK/HIST_UNLOCK are opaque calls
     *    (portENTER_CRITICAL / pthread_mutex_lock) that may touch any
     *    memory. On the in-order ESP cores the payload loads have
     *    completed before the second critical section's atomic runs,
     *    so they saw the pre-writer state consistently; on the host
     *    glibc the mutex atomics are full fences for prior loads.
     *  - Therefore every payload word the reader copied belongs to
     *    ONE consistent ring state (the one whose head/count were
     *    snapshotted) — a mid-scan wrap/overwrite (which CAN produce
     *    a torn sample: a slot's ts from one minute paired with the
     *    next minute's val) is always accompanied by a counter change
     *    and the whole scan is discarded and retried.
     *
     * Why not compare head/count instead of a counter: a full ring
     * wrap advances head by exactly SENSOR_HIST_RAM_MINUTES with
     * count unchanged — head/count can return to their old values
     * while every slot was overwritten. The monotonic sequence
     * counter has no such blind spot.
     *
     * Why not validate only the first/last window samples: a torn
     * sample can sit anywhere the writer's wrap touched, including
     * between validated endpoints. Only a full-section check is
     * sound; this is the standard seqcount protocol (Linux kernel),
     * adapted to an existing lock that the writer already holds. */
    for (int attempt = 0; attempt < HIST_QUERY_ATTEMPTS; attempt++) {
        uint32_t seq0, head, count;
        HIST_LOCK();
        seq0 = s_hist_seq;
        head = s_ring[kind].head;
        count = s_ring[kind].count;
        HIST_UNLOCK();

        size_t n = hist_query_window(&s_ring[kind], head, count, now_min,
                                     cutoff, out_ts_min, out_val, max_n);

        HIST_LOCK();
        uint32_t seq1 = s_hist_seq;
        HIST_UNLOCK();
        if (seq1 == seq0) {
            if (attempt == 0) {
                s_q_optimistic++;
            }
            return n;      /* consistent snapshot: cannot be torn */
        }
        s_q_detects++;     /* writer raced the scan: discard, retry */
    }

    /* Sustained writer activity for HIST_QUERY_ATTEMPTS consecutive
     * attempts (reachable only under an artificial hammering producer;
     * the sensor task pushes once per minute on target): finish under
     * the lock. Mutual exclusion makes tearing impossible here by
     * construction; the worst case equals the pre-fix latency and only
     * under contention that does not occur in the deployed system. */
    s_q_locked++;
    HIST_LOCK();
    size_t n = hist_query_window(&s_ring[kind], s_ring[kind].head,
                                 s_ring[kind].count, now_min, cutoff,
                                 out_ts_min, out_val, max_n);
    HIST_UNLOCK();
    return n;
}

/* ---- persistent CSV layer ----------------------------------------------- */

static bool s_storage_ok;
static char s_desc[192];

static int s_file = -1;            /* fd of the open daily file */
static char s_day_file[11];         /* "YYYY-MM-DD" of the open file   */
static char s_wbuf[HIST_WBUF_SIZE]; /* pending (uncommitted) CSV bytes */
static size_t s_wlen;
static uint32_t s_pending_lines;
static uint32_t s_last_flush_s;     /* uptime seconds of last commit   */
static bool s_enospc_retried;       /* ENOSPC one-shot retry guard     */

#if SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_HOST
static char s_root_dir[128];
#elif SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_SDMMC
static sdmmc_card_t *s_card;
#endif

static uint32_t hist_uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

/* Root directory of the daily files. */
static const char *hist_root(void)
{
#if SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_HOST
    return s_root_dir;
#else
    return "/sdcard/history";
#endif
}

/* ---- civil-date helpers (no TZ database involvement) ------------------- */

static long hist_days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + (long)doe - 719468L;
}

static void hist_civil_from_days(long z, int *y, int *m, int *d)
{
    z += 719468L;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long yy = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp + (mp < 10 ? 3 : -9));
    *y = (int)(yy + (*m <= 2));
}

/* "YYYY-MM-DD" of a minute stamp in local time (epoch + home TZ). */
static void hist_day_of(char out[11], uint32_t ts_min)
{
    time_t local = (time_t)ts_min * 60 + clock_time_tz_offset();
    struct tm tm;
    gmtime_r(&local, &tm);
    strftime(out, 11, "%Y-%m-%d", &tm);
}

static void hist_path(char *out, size_t cap, const char *day)
{
    snprintf(out, cap, "%s/%s.csv", hist_root(), day);
}

/* Stop persisting: LOGW once, close the file, RAM window only. */
static void hist_degrade(const char *why)
{
    if (s_file >= 0) {
        close(s_file);
        s_file = -1;
    }
    s_wlen = 0;
    s_pending_lines = 0;
    if (s_storage_ok) {
        ESP_LOGW(TAG, "history storage failed (%s): continuing with the "
                 "in-RAM window only", why);
    }
    s_storage_ok = false;
    snprintf(s_desc, sizeof s_desc, "storage failed (%s) — in-RAM window only",
             why);
}

static void hist_prune_oldest(void);   /* fwd: defined below hist_prune */

/* Commit the pending CSV bytes (one write + fsync per batch).
 * Card-full (ENOSPC) is recoverable: the retention window is 30 days
 * but prune-on-rollover only fires daily — on a full card, free
 * space by deleting the oldest day files NOW and retry the write
 * once; degrade only if that also fails (true dead card). */
static bool hist_flush_write(void)
{
    const char *p = s_wbuf;
    while (s_wlen > 0) {
        ssize_t w = write(s_file, p, s_wlen);
        if (w <= 0) {
            if (errno == ENOSPC && !s_enospc_retried) {
                s_enospc_retried = true;
                hist_prune_oldest();
                continue;   /* retry the same chunk once */
            }
            hist_degrade(strerror(errno));
            return false;
        }
        p += w;
        s_wlen -= (size_t)w;
    }
    fsync(s_file);
    return true;
}

static void hist_flush(void)
{
    if (s_wlen == 0) {
        return;
    }
    if (s_file < 0) {
        hist_degrade("commit without an open file");
        return;
    }
    s_enospc_retried = false;
    if (!hist_flush_write()) {
        return;
    }
    s_pending_lines = 0;
    s_last_flush_s = hist_uptime_s();
}

/* Remove daily files older than SENSOR_HIST_RETAIN_DAYS (bounded: the
 * three dates behind the retention horizon; no directory scan). */
static void hist_prune(const char *today)
{
    int y, m, d;
    if (sscanf(today, "%d-%d-%d", &y, &m, &d) != 3) {
        return;
    }
    long z = hist_days_from_civil(y, m, d);
    for (long i = SENSOR_HIST_RETAIN_DAYS + 1;
         i <= SENSOR_HIST_RETAIN_DAYS + 3; i++) {
        int oy, om, od;
        hist_civil_from_days(z - i, &oy, &om, &od);
        char day[24];
        snprintf(day, sizeof day, "%04d-%02d-%02d", oy, om, od);
        char path[160];
        hist_path(path, sizeof path, day);
        remove(path);   /* absent files are fine */
    }
}

/* ENOSPC free-space path: same bounded set as hist_prune but from the
 * CURRENT open day (no date argument). Called from the one-retry in
 * hist_flush; deleting day files the retention window already
 * disclaims. Absent files are fine; a still-full card degrades. */
static void hist_prune_oldest(void)
{
    if (s_file < 0 || s_day_file[0] == 0) {
        return;
    }
    int y, m, d;
    if (sscanf(s_day_file, "%d-%d-%d", &y, &m, &d) != 3) {
        return;
    }
    long z = hist_days_from_civil(y, m, d);
    for (long i = SENSOR_HIST_RETAIN_DAYS + 1;
         i <= SENSOR_HIST_RETAIN_DAYS + 3; i++) {
        int oy, om, od;
        hist_civil_from_days(z - i, &oy, &om, &od);
        char day[24];
        snprintf(day, sizeof day, "%04d-%02d-%02d", oy, om, od);
        char path[160];
        hist_path(path, sizeof path, day);
        remove(path);
    }
}

static void hist_fmt_line(char *out, size_t cap, const hist_row_t *row)
{
    char co2[16] = "", hr[8] = "", temp[16] = "", hum[16] = "", lux[16] = "";
    if (row->valid[SENSOR_HIST_CO2]) {
        snprintf(co2, sizeof co2, "%.1f", row->val[SENSOR_HIST_CO2]);
    }
    if (row->valid[SENSOR_HIST_HR]) {
        snprintf(hr, sizeof hr, "%.0f", row->val[SENSOR_HIST_HR]);
    }
    if (row->valid[SENSOR_HIST_TEMP]) {
        snprintf(temp, sizeof temp, "%.2f", row->val[SENSOR_HIST_TEMP]);
    }
    if (row->valid[SENSOR_HIST_HUM]) {
        snprintf(hum, sizeof hum, "%.2f", row->val[SENSOR_HIST_HUM]);
    }
    if (row->valid[SENSOR_HIST_LUX]) {
        snprintf(lux, sizeof lux, "%.1f", row->val[SENSOR_HIST_LUX]);
    }
    snprintf(out, cap, "%lu,%s,%s,%s,%s,%s\n",
             (unsigned long)row->ts_min, co2, hr, temp, hum, lux);
}

static void hist_csv_append(const hist_row_t *row)
{
    if (SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_NONE) {
        return;
    }
    if (!s_storage_ok) {
        return;
    }
    char day[11];
    hist_day_of(day, row->ts_min);
    if (s_file < 0 || strcmp(day, s_day_file) != 0) {
        /* Day rollover (or first line after init): commit the old day,
         * close it, prune, open the new one. */
        hist_flush();
        if (s_file >= 0) {
            close(s_file);
            s_file = -1;
        }
        hist_prune(day);
        char path[160];
        hist_path(path, sizeof path, day);
        s_file = open(path, O_RDWR | O_CREAT | O_APPEND, 0666);
        if (s_file < 0) {
            hist_degrade(strerror(errno));
            return;
        }
        struct stat st;
        if (fstat(s_file, &st) == 0 && st.st_size > 0) {
            /* Power loss can leave a torn trailing line; O_APPEND alone
             * would fuse the next batch onto it (silent corruption:
             * plausible-looking merged fields). Terminate the fragment —
             * the backfill parser then drops it as malformed. */
            char last = 0;
            if (pread(s_file, &last, 1, st.st_size - 1) == 1 && last != '\n') {
                ssize_t w = write(s_file, "\n", 1);
                (void)w;
            }
        }
        if (fstat(s_file, &st) == 0 && st.st_size == 0) {
            static const char hdr[] = "ts,co2,hr,temp,hum,lux\n";
            ssize_t w = write(s_file, hdr, sizeof hdr - 1);
            (void)w;   /* header loss is cosmetic; data still appends */
        }
        strcpy(s_day_file, day);
    }

    char line[HIST_LINE_MAX];
    hist_fmt_line(line, sizeof line, row);
    size_t len = strlen(line);
    if (s_wlen + len > sizeof s_wbuf) {
        hist_flush();   /* defensive: line never crosses a batch */
    }
    memcpy(s_wbuf + s_wlen, line, len);
    s_wlen += len;
    s_pending_lines++;

    if (s_pending_lines >= HIST_FLUSH_LINES ||
        (hist_uptime_s() - s_last_flush_s) >= HIST_FLUSH_SECS) {
        hist_flush();
    }
}

/* ---- boot backfill: newest daily files -> RAM rings --------------------- */

#if SENSOR_HIST_BACKEND != SENSOR_HIST_BACKEND_NONE   /* no files: no backfill */

/* Parse one CSV line ("ts,co2,hr,temp,hum,lux", empty field = gap).
 * Returns false on malformed lines (header included). */
static bool hist_parse_line(const char *line, hist_row_t *row)
{
    memset(row, 0, sizeof *row);
    char *end;
    unsigned long ts = strtoul(line, &end, 10);
    if (end == line || *end != ',' || ts == 0 || ts > 0xFFFFFFFFUL) {
        return false;
    }
    row->ts_min = (uint32_t)ts;
    const char *p = end + 1;
    for (int k = 0; k < SENSOR_HIST_KIND_COUNT; k++) {
        char *e;
        float v = strtof(p, &e);
        if (e != p) {
            row->val[k] = v;
            row->valid[k] = true;
            p = e;
        }
        if (*p == ',') {
            p++;
        }
    }
    return true;
}

/* Read today + the two previous daily files into the rings, oldest
 * first, so the RAM window is warm right after boot. */
static void hist_backfill(uint32_t now_min)
{
    if (now_min < HIST_EPOCH_VALID_MIN) {
        /* Clock unset at boot (no GPS fix yet): defer to the first
         * valid-time push instead of naming 1970 files. */
        s_backfill_pending = true;
        return;
    }
    uint32_t loaded = 0;
    for (int back = 2; back >= 0; back--) {
        char day[11];
        hist_day_of(day, now_min - (uint32_t)back * 1440u);
        char path[160];
        hist_path(path, sizeof path, day);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            continue;   /* no file for that day (normal) */
        }
        char line[HIST_LINE_MAX];
        size_t llen = 0;
        char rbuf[1024];
        uint32_t lines = 0;
        ssize_t r;
        while ((r = read(fd, rbuf, sizeof rbuf)) > 0 &&
               lines < 3 * 1440u + 64u) {
            for (ssize_t i = 0; i < r; i++) {
                if (rbuf[i] == '\n') {
                    line[llen] = '\0';
                    hist_row_t row;
                    if (hist_parse_line(line, &row)) {
                        HIST_LOCK();
                        s_hist_seq++;   /* seqlock: writer section begins */
                        for (int k = 0; k < SENSOR_HIST_KIND_COUNT; k++) {
                            if (row.valid[k]) {
                                hist_ring_insert(k, row.ts_min, row.val[k]);
                            }
                        }
                        s_hist_seq++;   /* seqlock: writer section ends */
                        HIST_UNLOCK();
                        loaded++;
                    }
                    lines++;
                    llen = 0;
                } else if (llen + 1 < sizeof line) {
                    line[llen++] = rbuf[i];
                } else {
                    llen = 0;   /* over-long line: drop it */
                }
            }
        }
        close(fd);
    }
    if (loaded) {
        ESP_LOGI(TAG, "history: %lu minute rows restored from storage",
                 (unsigned long)loaded);
    }
}
#endif   /* SENSOR_HIST_BACKEND != SENSOR_HIST_BACKEND_NONE */

/* ---- storage init / status ---------------------------------------------- */

esp_err_t sensor_history_storage_init(void)
{
#if SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_NONE
    s_storage_ok = false;
    snprintf(s_desc, sizeof s_desc,
             "no persistent layer (CONFIG_CLOCK_SD_HISTORY off) — "
             "in-RAM window only");
    ESP_LOGI(TAG, "history: %s", s_desc);
    return ESP_ERR_NOT_SUPPORTED;

#elif SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_HOST
    const char *dir = getenv("SENSOR_HISTORY_DIR");
    if (!dir || !*dir) {
        dir = "/tmp/clock_history";
    }
    snprintf(s_root_dir, sizeof s_root_dir, "%s", dir);
    if (mkdir(s_root_dir, 0777) != 0 && errno != EEXIST) {
        hist_degrade(strerror(errno));
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(s_root_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        hist_degrade("root is not a directory");
        return ESP_FAIL;
    }
    s_storage_ok = true;
    snprintf(s_desc, sizeof s_desc, "host file store %s (RAM window %dh)",
             s_root_dir, SENSOR_HIST_RAM_HOURS);
    hist_backfill((uint32_t)(clock_time_epoch() / 60));
    ESP_LOGI(TAG, "history: %s", s_desc);
    return ESP_OK;

#elif SENSOR_HIST_BACKEND == SENSOR_HIST_BACKEND_SDMMC
    /* WT9932P4-TINY TF slot ([J5], 4-wire SDIO): native SDMMC slot 0
     * pins (D0=39 D1=40 D2=41 D3=42 CMD=44 CLK=43) + card power from
     * the on-chip LDO VO4 — the vendor user guide's wiring, same as
     * the ESP32-P4 slot-0 defaults, so SDMMC_SLOT_CONFIG_DEFAULT() is
     * used without remapping. */
    esp_err_t ret;
#if defined(SENSOR_HIST_PWR_LDO)
    sd_pwr_ctrl_handle_t pwr_ctrl = NULL;
    sd_pwr_ctrl_ldo_config_t ldo_config = {
        .ldo_chan_id = 4,    /* LDO_VO4 powers the card + the SD IO lines */
    };
    ret = sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &pwr_ctrl);
    if (ret != ESP_OK) {
        s_storage_ok = false;
        snprintf(s_desc, sizeof s_desc,
                 "TF card power-up failed (%s) — in-RAM window only",
                 esp_err_to_name(ret));
        ESP_LOGW(TAG, "history: %s", s_desc);
        return ret;
    }
#endif
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    /* WT9932P4-TINY TF slot = P4 FIXED slot-0 pins (IO39-44). The
     * DEFAULT macro picks slot 1 (GPIO-matrix) — wrong board. */
    host.slot = SDMMC_HOST_SLOT_0;
#if defined(SENSOR_HIST_PWR_LDO)
    host.pwr_ctrl_handle = pwr_ctrl;
#endif
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 4;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,   /* never format the user's card */
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    ret = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot_config,
                                  &mount_config, &s_card);
    if (ret != ESP_OK) {
        s_storage_ok = false;
        snprintf(s_desc, sizeof s_desc,
                 "TF card absent/mount failed (%s) — in-RAM window only",
                 esp_err_to_name(ret));
        ESP_LOGW(TAG, "history: %s", s_desc);
        return ret;
    }
    mkdir("/sdcard/history", 0777);   /* EEXIST is fine */
    s_storage_ok = true;
    snprintf(s_desc, sizeof s_desc, "TF card /sdcard (SDMMC 4-bit, "
             "RAM window %dh)", SENSOR_HIST_RAM_HOURS);
    hist_backfill((uint32_t)(clock_time_epoch() / 60));
    ESP_LOGI(TAG, "history: %s", s_desc);
    return ESP_OK;
#endif
}

bool sensor_history_storage_ok(void)
{
    return s_storage_ok;
}

const char *sensor_history_storage_desc(void)
{
    if (s_desc[0] == '\0') {
        return "not initialised — in-RAM window only";
    }
    return s_desc;
}
