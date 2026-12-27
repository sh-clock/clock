/*
 * history_selftest.c — host selftest for main/sensor_history.c (the
 * graph-UI data store), run via scripts/history_selftest/run.sh.
 *
 * The same main/sensor_history.c is compiled here with the file backend
 * (SENSOR_HISTORY_DIR) and the test-controlled clocks below; time and
 * fsync are the only interposed seams (the "VFS-less host fake" path).
 * Modes (argv[1]): live | backfill | rollover | timedflush | degrade |
 * prune — each in its own process so statics are fresh; `live` writes a
 * 48 h dataset that `backfill` re-reads from the same directory.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <errno.h>
#include <sys/syscall.h>

#include "sensor_history.h"
#include "clock_model.h"
#include "esp_timer.h"

/* ---- test seams -------------------------------------------------------- */

time_t clock_time_epoch(void);        /* defined here, test-controlled */
int32_t clock_time_tz_offset(void) { return 0; }   /* UTC for determinism */

/* _Atomic so the concurrency mode can advance the epoch on the producer
 * thread while the reader (and sensor_history_query itself) loads it —
 * plain assignment/loads on _Atomic are seq_cst, so the other single-
 * threaded modes are unaffected. */
static _Atomic time_t g_epoch;
int64_t g_hist_uptime_us;
time_t clock_time_epoch(void) { return atomic_load(&g_epoch); }

static int g_fsync_calls;
int fsync(int fd) { (void)fd; g_fsync_calls++; return 0; }  /* interposed */

/* write() interpose: ENOSPC fault injection for the card-full test
 * (S47). g_enospc_left > 0 = fail with ENOSPC until exhausted
 * (simulated full card); 0 = real write. */
static int g_enospc_left;
ssize_t real_write(int fd, const void *buf, size_t n)
{
    return syscall(SYS_write, fd, buf, n);   /* libc bypass of our interpose */
}
ssize_t write(int fd, const void *buf, size_t n)
{
    if (g_enospc_left > 0) {
        g_enospc_left--;
        errno = ENOSPC;
        return -1;
    }
    return real_write(fd, buf, n);
}

/* ---- harness-only diagnostics of the query path (main/sensor_history.c;
 * NOT part of the pinned API — declared here on purpose) --------------- */
void sensor_history_query_diag(uint32_t *optimistic, uint32_t *detects,
                               uint32_t *locked);

/* ---- helpers ------------------------------------------------------------ */

static int g_fail;
#define CHECK(cond, ...) do { \
    if (!(cond)) { g_fail++; printf("FAIL %d: ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static long count_lines(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    long n = 0;
    char buf[256];
    while (fgets(buf, sizeof buf, f)) {
        n++;
    }
    fclose(f);
    return n;
}

static int file_exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static clock_sensors_t mk_snap(float co2, int hr, float temp, float hum,
                               float lux, bool lux_ok)
{
    clock_sensors_t s;
    memset(&s, 0, sizeof s);
    s.co2_ppm = co2;
    s.temperature_c = temp;
    s.humidity_pct = hum;
    s.co2_valid = true;
    s.hr_valid = true;
    s.heart_rate_bpm = (uint8_t)hr;
    s.lux = lux;
    s.lux_valid = lux_ok;
    return s;
}

/* 2026-06-01 12:00:00 UTC — the 48 h run spans two midnights. */
static time_t day_base(void)
{
    struct tm tm = { .tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 1,
                    .tm_hour = 12 };
    return timegm(&tm);
}

/* ---- modes --------------------------------------------------------------- */

static int mode_live(const char *dir)
{
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    CHECK(sensor_history_storage_init() == ESP_OK, "init");
    CHECK(sensor_history_storage_ok(), "storage ok");
    CHECK(sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 0,
          "empty before pushes");

    time_t base = day_base();
    for (int m = 0; m < 2880; m++) {
        g_epoch = base + (time_t)m * 60;
        g_hist_uptime_us += 1000;   /* uptime frozen: only the 64-line
                                        rule + rollovers flush */
        clock_sensors_t s = mk_snap(400.0f + m * 0.05f, 60 + (m % 40),
                                    20.0f + m * 0.01f, 45.0f + (m % 20),
                                    m * 1.5f, (m % 2) == 0);
        sensor_history_push(&s);
    }
    uint32_t now_min = (uint32_t)((base + 2879 * 60) / 60);

    /* query correctness: count, ordering, values */
    uint32_t ts[3000];
    float val[3000];
    size_t n;
    for (int k = 0; k < SENSOR_HIST_KIND_COUNT; k++) {
        size_t want = (k == SENSOR_HIST_LUX) ? 1440 : 2880;
        CHECK(sensor_history_query((sensor_hist_kind_t)k, 48, NULL, NULL, 0)
              == want, "count kind %d", k);
    }
    n = sensor_history_query(SENSOR_HIST_CO2, 48, ts, val, 3000);
    CHECK(n == 2880, "co2 full window n=%zu", n);
    CHECK(ts[0] == (uint32_t)(base / 60), "oldest ts");
    bool asc = true;
    for (size_t i = 0; i < n; i++) {
        if (i && ts[i - 1] >= ts[i]) { asc = false; }
        if (val[i] != 400.0f + (float)i * 0.05f) { asc = false; }
    }
    CHECK(asc, "ascending ts + exact values");

    /* window clipping: last 24 h */
    n = sensor_history_query(SENSOR_HIST_CO2, 24, ts, val, 3000);
    CHECK(n == 1440, "24h n=%zu", n);
    CHECK(ts[0] == (uint32_t)(base / 60) + 1440, "24h first ts");

    /* max_n clipping: 10 newest, oldest-first */
    n = sensor_history_query(SENSOR_HIST_CO2, 48, ts, val, 10);
    CHECK(n == 10, "clip n=%zu", n);
    CHECK(ts[0] == now_min - 9 && ts[9] == now_min, "clip newest window");

    /* hours=0: strictly empty */
    CHECK(sensor_history_query(SENSOR_HIST_CO2, 0, ts, val, 10) == 0, "h=0");

    /* daily files on disk (line counts include the header line) */
    char p[256];
    snprintf(p, sizeof p, "%s/2026-06-01.csv", dir);
    CHECK(count_lines(p) == 721, "day1 lines=%ld", count_lines(p));
    snprintf(p, sizeof p, "%s/2026-06-02.csv", dir);
    CHECK(count_lines(p) == 1441, "day2 lines=%ld", count_lines(p));
    snprintf(p, sizeof p, "%s/2026-06-03.csv", dir);
    /* the last <=64 lines sit in the in-RAM commit buffer by design */
    CHECK(count_lines(p) == 705, "day3 lines=%ld", count_lines(p));

    /* flush batching: 2880 lines committed in ~46 fsyncs, never 2880
     * (45 x 64-line flushes + 2 rollover flushes with pending bytes) */
    printf("  fsync calls after 2880 minute lines: %d\n", g_fsync_calls);
    CHECK(g_fsync_calls >= 45 && g_fsync_calls <= 47, "batched flushes %d",
          g_fsync_calls);
    return g_fail;
}

static int mode_backfill(const char *dir)
{
    /* fresh process: init re-reads the newest daily files into the
     * rings BEFORE any push (warm start after reboot) */
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    time_t base = day_base();
    /* Reboot 30 s after the live run's LAST sample — still inside its
     * minute, so the strict 48 h window (cutoff = now_min - 2880) still
     * covers the first on-disk row; one minute later it would age out. */
    g_epoch = base + 2879 * 60 + 30;
    CHECK(sensor_history_storage_init() == ESP_OK, "init");
    CHECK(sensor_history_storage_ok(), "storage ok");

    /* 2864 rows are on disk (2880 minus the unflushed tail) */
    CHECK(sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 2864,
          "backfilled co2");
    CHECK(sensor_history_query(SENSOR_HIST_HUM, 48, NULL, NULL, 0) == 2864,
          "backfilled hum");
    CHECK(sensor_history_query(SENSOR_HIST_LUX, 48, NULL, NULL, 0) == 1432,
          "backfilled lux (gaps preserved)");

    uint32_t ts[3000];
    float val[3000];
    size_t n = sensor_history_query(SENSOR_HIST_TEMP, 48, ts, val, 3000);
    CHECK(n == 2864, "temp n=%zu", n);
    CHECK(ts[0] == (uint32_t)(base / 60), "backfill oldest");
    CHECK(ts[n - 1] == (uint32_t)(base / 60) + 2863, "backfill newest");
    for (size_t i = 1; i < n; i++) {
        CHECK(ts[i - 1] < ts[i], "backfill order at %zu", i);
    }
    /* values round-trip through the CSV text precision */
    for (size_t i = 0; i < n; i += 717) {
        char buf[32];
        snprintf(buf, sizeof buf, "%.2f", 20.0f + (float)i * 0.01f);
        CHECK(fabsf(val[i] - strtof(buf, NULL)) < 0.001f,
              "csv roundtrip i=%zu val=%f", i, (double)val[i]);
    }
    return g_fail;
}

static int mode_rollover(const char *dir)
{
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    struct tm tm = { .tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 1,
                    .tm_hour = 23, .tm_min = 50 };
    time_t base = timegm(&tm);
    g_epoch = base;
    CHECK(sensor_history_storage_init() == ESP_OK, "init");

    for (int m = 0; m < 10; m++) {           /* 23:50 .. 23:59 */
        clock_sensors_t s = mk_snap(500 + m, 60, 21, 40, 10, true);
        sensor_history_push(&s);
        g_epoch += 60;
        g_hist_uptime_us += 1000;
    }
    for (int m = 0; m < 20; m++) {           /* day 2, 00:00 .. 00:19 */
        clock_sensors_t s = mk_snap(600 + m, 61, 22, 41, 11, true);
        sensor_history_push(&s);
        g_epoch += 60;
        g_hist_uptime_us += 1000;
    }
    char p[256];
    snprintf(p, sizeof p, "%s/2026-06-01.csv", dir);
    CHECK(count_lines(p) == 11, "day1 (header+10) lines=%ld", count_lines(p));
    snprintf(p, sizeof p, "%s/2026-06-02.csv", dir);
    CHECK(count_lines(p) == 1, "day2 header-only (20 lines still buffered)");
    CHECK(g_fsync_calls == 1, "rollover commit fsync=%d", g_fsync_calls);

    /* fill the day-2 batch to 64 lines -> exactly one more commit */
    for (int m = 20; m < 64; m++) {
        clock_sensors_t s = mk_snap(600 + m, 61, 22, 41, 11, true);
        sensor_history_push(&s);
        g_epoch += 60;
        g_hist_uptime_us += 1000;
    }
    snprintf(p, sizeof p, "%s/2026-06-02.csv", dir);
    CHECK(count_lines(p) == 65, "day2 (header+64) lines=%ld", count_lines(p));
    CHECK(g_fsync_calls == 2, "64-line commit fsync=%d", g_fsync_calls);
    return g_fail;
}

static int mode_timedflush(const char *dir)
{
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    struct tm tm = { .tm_year = 2026 - 1900, .tm_mon = 5, .tm_mday = 1,
                    .tm_hour = 0, .tm_min = 1 };
    time_t base = timegm(&tm);
    g_epoch = base;
    CHECK(sensor_history_storage_init() == ESP_OK, "init");
    for (int m = 0; m < 5; m++) {
        clock_sensors_t s = mk_snap(700 + m, 60, 20, 40, 5, true);
        sensor_history_push(&s);
        g_hist_uptime_us += 1000000;   /* +1 s per push */
        g_epoch += 60;
    }
    CHECK(g_fsync_calls == 0, "no commit before 5 min fsync=%d", g_fsync_calls);
    g_hist_uptime_us += 301LL * 1000000;   /* cross the 5-minute bound */
    clock_sensors_t s = mk_snap(706, 60, 20, 40, 5, true);
    sensor_history_push(&s);
    g_epoch += 60;
    CHECK(g_fsync_calls == 1, "time-based commit fsync=%d", g_fsync_calls);
    char p[256];
    snprintf(p, sizeof p, "%s/2026-06-01.csv", dir);
    CHECK(count_lines(p) == 7, "6 data lines + header, got %ld",
          count_lines(p));
    return g_fail;
}

static int mode_degrade(const char *dir)
{
    char sub[300];
    /* 1) uncreatable root: init fails honestly, ring still records */
    setenv("SENSOR_HISTORY_DIR", "/proc/nonexistent-hist/x", 1);
    g_epoch = day_base();
    CHECK(sensor_history_storage_init() != ESP_OK, "init fails");
    CHECK(!sensor_history_storage_ok(), "not ok");
    CHECK(strstr(sensor_history_storage_desc(), "only") != NULL,
          "desc explains: %s", sensor_history_storage_desc());
    for (int m = 0; m < 10; m++) {
        clock_sensors_t s = mk_snap(410, 62, 21, 41, 9, true);
        sensor_history_push(&s);
        g_epoch += 60;
    }
    CHECK(sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 10,
          "ram window keeps recording");
    CHECK(g_fsync_calls == 0, "no fsync without storage");

    /* 2) init ok, then the write fails at runtime (read-only dir) */
    snprintf(sub, sizeof sub, "%s/ro", dir);
    mkdir(sub, 0700);
    setenv("SENSOR_HISTORY_DIR", sub, 1);
    CHECK(sensor_history_storage_init() == ESP_OK, "ro init");
    CHECK(sensor_history_storage_ok(), "ro ok before first line");
    chmod(sub, 0500);
    for (int m = 0; m < 3; m++) {
        clock_sensors_t s = mk_snap(420, 62, 21, 41, 9, true);
        sensor_history_push(&s);
        g_epoch += 60;
    }
    CHECK(!sensor_history_storage_ok(), "runtime write failure degrades");
    CHECK(strstr(sensor_history_storage_desc(), "failed") != NULL,
          "desc explains: %s", sensor_history_storage_desc());
    CHECK(sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 13,
          "ring survived both degradations");
    chmod(sub, 0700);
    return g_fail;
}

static int mode_prune(const char *dir)
{
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    struct tm tm = { .tm_year = 2026 - 1900, .tm_mon = 0, .tm_mday = 1,
                    .tm_hour = 0, .tm_min = 0 };
    time_t base = timegm(&tm);
    g_epoch = base;
    CHECK(sensor_history_storage_init() == ESP_OK, "init");
    for (int m = 0; m < 32 * 1440; m++) {   /* Jan 1 00:00 .. Feb 1 23:59:
                                               exactly 32 calendar days */
        clock_sensors_t s = mk_snap(400 + (m % 100), 60, 20, 40, 5, true);
        sensor_history_push(&s);
        g_epoch += 60;
        g_hist_uptime_us += 1000;
    }
    /* 30-day retention: day 0 gone, days 1..31 kept (31 files) */
    char p[256];
    snprintf(p, sizeof p, "%s/2026-01-01.csv", dir);
    CHECK(!file_exists(p), "day0 pruned");
    snprintf(p, sizeof p, "%s/2026-01-02.csv", dir);
    CHECK(file_exists(p), "day1 kept");
    int csv_files = 0;
    DIR *d = opendir(dir);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strstr(e->d_name, ".csv")) {
            csv_files++;
        }
    }
    closedir(d);
    CHECK(csv_files == 31, "31 files kept, got %d", csv_files);
    return g_fail;
}

/* Only meaningful for the -DSENSOR_HISTORY_NO_STORAGE build: the whole
 * persistent layer compiled out, RAM window still records. */
static int mode_none(const char *dir)
{
    (void)dir;
    setenv("SENSOR_HISTORY_DIR", "/tmp/hist-none-should-not-exist", 1);
    g_epoch = day_base();
    CHECK(sensor_history_storage_init() != ESP_OK, "init reports disabled");
    CHECK(!sensor_history_storage_ok(), "not ok");
    const char *d = sensor_history_storage_desc();
    CHECK(strstr(d, "off") != NULL, "desc explains: %s", d);
    for (int m = 0; m < 5; m++) {
        clock_sensors_t s = mk_snap(430, 60, 20, 40, 5, true);
        sensor_history_push(&s);
        g_epoch += 60;
    }
    CHECK(sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 5,
          "ram window records");
    CHECK(g_fsync_calls == 0, "no fsync without a backend");
    return g_fail;
}

/* ---- mode: concurrency (the seqlock proof) -------------------------------
 *
 * A producer thread hammers sensor_history_push (fresh minute every
 * push, deterministic value per minute, enough pushes to wrap the
 * 48 h ring ~40 times) while the main thread queries concurrently.
 * Every returned sample must be an EXACT (ts, val) pair of one pushed
 * minute — a torn sample (ts of one slot + val of an overwritten one,
 * possible when the writer wraps the ring mid-scan) shows up as a
 * value mismatch. Counts must be exactly hours*60 (or one less: the
 * producer sets the epoch one push ahead, so the query's now-filter
 * can cut the newest minute — both bounds are asserted, nothing else
 * is acceptable).
 *
 * Storage stays un-initialised on purpose: this mode races the RAM
 * rings (the locked critical sections under test); the CSV layer is
 * single-writer by construction (only push writes it) and is covered
 * by the other modes. */
#define CONC_PUSHES   120000
#define CONC_HOURS    24u
#define CONC_WARMUP   3000     /* strict checks start after this minute */

static time_t conc_base;                 /* base epoch (day_base()) */
static _Atomic long g_pub_min;           /* last COMPLETED push (-1 = none) */
static _Atomic int g_producer_done;

static float conc_val(long m)
{
    /* (m % 97) * 1.25 + 400: every intermediate is exactly
     * representable in float, so a mismatch is unambiguous. */
    return 400.0f + (float)(m % 97) * 1.25f;
}

static clock_sensors_t conc_snap(long m)
{
    clock_sensors_t s = mk_snap(conc_val(m), 60 + (int)(m % 40),
                                20.0f + (float)(m % 90) * 0.25f,
                                45.0f + (float)(m % 20),
                                conc_val(m) + 3.0f, (m % 2) == 0);
    return s;
}

static void *conc_producer(void *arg)
{
    (void)arg;
    for (long m = 0; m < CONC_PUSHES; m++) {
        /* epoch FIRST, push second: the reader's window proof below
         * relies on the producer being at most ONE minute ahead of
         * the pushed set. */
        atomic_store(&g_epoch, (time_t)(conc_base + m * 60));
        clock_sensors_t s = conc_snap(m);
        sensor_history_push(&s);
        atomic_store(&g_pub_min, m);
        sched_yield();
    }
    atomic_store(&g_producer_done, 1);
    return NULL;
}


static int mode_enospc(const char *dir)
{
    /* S47 card-full recovery: (a) ONE ENOSPC then space (prune freed
     * it): the store must recover and keep persisting; (b) persistent
     * ENOSPC (dead card): degrade honestly, ring survives. */
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    g_epoch = day_base();
    CHECK(sensor_history_storage_init() == ESP_OK, "init");

    /* (a) single transient ENOSPC on the first flush write */
    g_enospc_left = 1;
    clock_sensors_t s = mk_snap(500, 62, 21, 41, 9, true);
    for (int m = 0; m < 70; m++) {   /* 64-line batch + margin */
        sensor_history_push(&s);
        g_epoch += 60;
        g_hist_uptime_us += 1000;
    }
    CHECK(sensor_history_storage_ok(), "recovered after one ENOSPC (prune freed space)");
    CHECK(g_enospc_left == 0, "fault was consumed");

    /* data really persisted after recovery */
    uint32_t ts[96];
    float vals[96];
    size_t n = sensor_history_query(SENSOR_HIST_CO2, 48, ts, vals, 96);
    CHECK(n >= 1, "post-recovery rows queryable: %zu", n);

    /* (b) persistent ENOSPC = true dead card -> honest degrade */
    g_enospc_left = 1000;
    for (int m = 0; m < 70; m++) {
        sensor_history_push(&s);
        g_epoch += 60;
        g_hist_uptime_us += 1000;
    }
    g_enospc_left = 0;   /* stop injecting before asserts */
    CHECK(!sensor_history_storage_ok(), "persistent ENOSPC degrades");
    CHECK(strstr(sensor_history_storage_desc(), "failed") != NULL,
          "desc explains: %s", sensor_history_storage_desc());
    return g_fail;
}

static int mode_concurrency(const char *dir)
{
    (void)dir;   /* RAM rings only — see the mode comment */
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    conc_base = day_base();
    atomic_store(&g_epoch, (time_t)conc_base);
    atomic_store(&g_pub_min, -1);
    atomic_store(&g_producer_done, 0);

    uint32_t ts[1500];
    float val[1500];

    pthread_t th;
    CHECK(pthread_create(&th, NULL, conc_producer, NULL) == 0, "pthread");

    /* warm-up: no assertions until the ring is deep (window full and
     * wrapping has begun) — the early minutes legitimately return
     * fewer samples. */
    while (atomic_load(&g_pub_min) < CONC_WARMUP &&
           !atomic_load(&g_producer_done)) {
        sched_yield();
    }
    CHECK(atomic_load(&g_pub_min) >= CONC_WARMUP, "producer reached warmup");

    long iter = 0;
    while (!atomic_load(&g_producer_done) || iter < 500) {
        bool lux = (iter & 1) != 0;   /* alternate: dense + gap-y ring */
        sensor_hist_kind_t k = lux ? SENSOR_HIST_LUX : SENSOR_HIST_CO2;
        long base_min = (long)(conc_base / 60);
        time_t e0 = atomic_load(&g_epoch);
        long p0 = (long)((e0 - conc_base) / 60);
        size_t n = sensor_history_query(k, CONC_HOURS, ts, val, 1500);
        time_t e1 = atomic_load(&g_epoch);
        long p1 = (long)((e1 - conc_base) / 60);

        /* EXACT count bounds under a racing producer. The query's
         * `now` is read once at entry; every push that lands before
         * the ring snapshot can only SHRINK the visible window by
         * that many minutes (d = now - ring_newest <= pushes during
         * the query, and the observable epoch advance e1-e0 bounds
         * exactly those pushes). So:
         *   n <= want                (window is fixed by `now`)
         *   n >= want - 1 - (e1-e0)  (anything smaller = LOST sample)
         * CO2 is valid every minute; LUX only even minutes (parity
         * costs at most one more). n == 0 is the legitimate extreme:
         * under flat-out hammering the producer can wrap the whole
         * 48 h ring past the query's window mid-flight — the data is
         * genuinely aged out, and the settled checks below pin the
         * exact content once the producer has joined. */
        size_t want = (size_t)(CONC_HOURS * 60u) - (lux ? 720u : 0u);
        long adv = p1 - p0;    /* producer minutes during this query */
        CHECK(n <= want, "iter %ld kind %d n=%zu > want %zu",
              iter, (int)k, n, want);
        CHECK((long)n + adv >= (long)want - 1 - (lux ? 1 : 0),
              "iter %ld kind %d LOST samples: n=%zu adv=%ld want=%zu",
              iter, (int)k, n, adv, want);
        if (n > 0) {
            /* no sample the producer never pushed (no fabrication) */
            CHECK(ts[n - 1] <= (uint32_t)(base_min + p1),
                  "iter %ld newest %u > p1 %ld", iter, ts[n - 1], p1);
            /* newest is at most one minute behind the reader's epoch
             * load (two for LUX: the epoch can lead by one AND the
             * newest LUX sample is the last EVEN minute) */
            CHECK(ts[n - 1] >= (uint32_t)(base_min + p0 - 1 - (lux ? 1 : 0)),
                  "iter %ld newest %u < p0-1 %ld", iter, ts[n - 1], p0 - 1);
            /* oldest consistent with the window start */
            CHECK(ts[0] >= (uint32_t)(base_min + p0 - (long)(CONC_HOURS * 60u)),
                  "iter %ld oldest %u", iter, ts[0]);
        }
        long step = lux ? 2 : 1;
        for (size_t i = 0; i < n; i++) {
            if (i > 0) {
                CHECK((long)ts[i] - (long)ts[i - 1] == step,
                      "iter %ld gap at %zu: %u -> %u", iter, i,
                      ts[i - 1], ts[i]);
            }
            /* THE tear check: every val must match the deterministic
             * value of ITS OWN minute exactly. LUX carries val+3 (a
             * distinct curve from CO2 — a ts/val pair from two
             * different kinds' rings can never alias). */
            long m = (long)ts[i] - base_min;
            float want_v = conc_val(m) + (lux ? 3.0f : 0.0f);
            CHECK(val[i] == want_v,
                  "iter %ld TORN sample i=%zu ts=%u val=%.3f want=%.3f",
                  iter, i, ts[i], (double)val[i], (double)want_v);
        }
        iter++;
    }
    CHECK(pthread_join(th, NULL) == 0, "join");
    printf("  concurrency: %ld strict queries, %ld pushes\n", iter,
           (long)CONC_PUSHES);

    /* settled store: exact full-window content after the join (24 h
     * window: fits the 1500-slot arrays with all 1440 minutes present) */
    long last = CONC_PUSHES - 1;
    long base_min = (long)(conc_base / 60);
    size_t n = sensor_history_query(SENSOR_HIST_CO2, 24, ts, val, 1500);
    CHECK(n == 1440, "settled co2 n=%zu", n);
    for (size_t i = 0; i < n; i++) {
        long m = (long)ts[i] - base_min;
        CHECK(m == last - 1439 + (long)i, "settled ts at %zu", i);
        CHECK(val[i] == conc_val(m), "settled val at %zu", i);
    }
    n = sensor_history_query(SENSOR_HIST_LUX, 24, NULL, NULL, 0);
    CHECK(n == 720, "settled lux count n=%zu", n);

    /* path diagnostics: the optimistic path must have been EXERCISED
     * (a silent always-locked fallback would pass every check above
     * while proving nothing), and the seqlock must have DETECTED real
     * concurrent writers (each detection = one potentially torn scan
     * discarded). */
    uint32_t opt = 0, det = 0, lck = 0;
    sensor_history_query_diag(&opt, &det, &lck);
    printf("  query paths: optimistic=%u detects=%u locked=%u\n", opt, det,
           lck);
    CHECK(opt > 0, "optimistic path never completed a query");
    CHECK(det > 0, "seqlock never detected a concurrent writer (the "
          "tear-avoidance path was not exercised)");
    return g_fail;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <mode> <dir>\nmodes: live backfill "
                "rollover timedflush degrade prune concurrency none\n",
                argv[0]);
        return 2;
    }
    int rc;
    if (!strcmp(argv[1], "live"))         { rc = mode_live(argv[2]); }
    else if (!strcmp(argv[1], "backfill")) { rc = mode_backfill(argv[2]); }
    else if (!strcmp(argv[1], "rollover")) { rc = mode_rollover(argv[2]); }
    else if (!strcmp(argv[1], "timedflush")) { rc = mode_timedflush(argv[2]); }
    else if (!strcmp(argv[1], "degrade")) { rc = mode_degrade(argv[2]); }
    else if (!strcmp(argv[1], "prune"))   { rc = mode_prune(argv[2]); }
    else if (!strcmp(argv[1], "enospc"))  { rc = mode_enospc(argv[2]); }
    else if (!strcmp(argv[1], "concurrency")) { rc = mode_concurrency(argv[2]); }
    else if (!strcmp(argv[1], "none"))    { rc = mode_none(argv[2]); }
    else { fprintf(stderr, "unknown mode %s\n", argv[1]); return 2; }
    printf("MODE %-12s: %s (failures: %d)\n", argv[1], rc ? "FAIL" : "PASS",
           rc);
    return rc ? 1 : 0;
}
