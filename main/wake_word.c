/*
 * wake_word.c — template-matched wake words (S35). Pure math (mel
 * envelopes + full-path DTW + a deterministic word synthesizer) is
 * shared by the target engine, the sim inject path and the host unit
 * test; the app glue (NVS templates, power-mode routing) lives in the
 * WAKE_WORD_NO_APP-guarded half.
 *
 * FEATURES: 13 mel bands, 25 ms hop, log-compressed, per-band
 * mean-removed, row L2-normalized. MATCH: full-path DTW (symmetric
 * steps), Euclidean frame distance normalized by path length. Honest
 * scope: TEMPLATE matching, not a neural KWS; the user retrains.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <math.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>

#include "clock_model.h"
#include "clock_app.h"
#include "power_modes.h"
#include "wake_word.h"

static const char *TAG = "wakeword";

#define WW_PI 3.14159265358979323846f

/* ---------------- mel filterbank ---------------- */

static float s_mel_lo[WW_BANDS], s_mel_hi[WW_BANDS], s_mel_ctr[WW_BANDS];
static bool s_mel_init;

static float hz_to_mel(float f) { return 1127.0f * logf(1.0f + f / 700.0f); }
static float mel_to_hz(float m) { return 700.0f * (expf(m / 1127.0f) - 1.0f); }

static void mel_init(void)
{
    if (s_mel_init) {
        return;
    }
    float mlo = hz_to_mel(80.0f), mhi = hz_to_mel(4000.0f);
    for (int b = 0; b < WW_BANDS; b++) {
        float c0 = mlo + (mhi - mlo) * (b) / (WW_BANDS + 1);
        float c1 = mlo + (mhi - mlo) * (b + 1) / (WW_BANDS + 1);
        float c2 = mlo + (mhi - mlo) * (b + 2) / (WW_BANDS + 1);
        s_mel_lo[b] = mel_to_hz(c0);
        s_mel_ctr[b] = mel_to_hz(c1);
        s_mel_hi[b] = mel_to_hz(c2);
    }
    s_mel_init = true;
}

/* Radix-2 iterative FFT (real input, zero imag). */
static void fft_radix2(float *re, float *im, int N)
{
    for (int i = 1, j = 0; i < N; i++) {
        int bit = N >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= N; len <<= 1) {
        float ang = -2.0f * WW_PI / (float)len;
        for (int i = 0; i < N; i += len) {
            for (int k = 0; k < len / 2; k++) {
                float w = ang * (float)k;
                float wr = cosf(w), wi = sinf(w);
                float ur = re[i + k], ui = im[i + k];
                float vr = re[i + k + len / 2] * wr - im[i + k + len / 2] * wi;
                float vi = re[i + k + len / 2] * wi + im[i + k + len / 2] * wr;
                re[i + k]           = ur + vr;
                im[i + k]           = ui + vi;
                re[i + k + len / 2] = ur - vr;
                im[i + k + len / 2] = ui - vi;
            }
        }
    }
}

/* One 25 ms frame -> 13 log mel energies. */
void ww_mel_frame(const int16_t *pcm, int n, float out[WW_BANDS])
{
    mel_init();
    const int N = 512;
    float re[512], im[512];
    if (n > N) {
        n = N;
    }
    float mean = 0.0f;
    for (int i = 0; i < n; i++) {
        mean += (float)pcm[i];
    }
    mean = n ? mean / n : 0.0f;
    for (int i = 0; i < N; i++) {
        float w = (i < n && n > 1)
            ? 0.5f * (1.0f - cosf(2.0f * WW_PI * (float)i / (float)(n - 1)))
            : 0.0f;
        re[i] = i < n ? ((float)pcm[i] - mean) * w : 0.0f;
        im[i] = 0.0f;
    }
    fft_radix2(re, im, N);

    const float bin_hz = 16000.0f / (float)N;
    for (int b = 0; b < WW_BANDS; b++) {
        float acc = 0.0f;
        float lo = s_mel_lo[b], ctr = s_mel_ctr[b], hi = s_mel_hi[b];
        int k0 = (int)(lo / bin_hz), k1 = (int)(hi / bin_hz);
        if (k0 < 1) {
            k0 = 1;   /* skip DC */
        }
        if (k1 > N / 2) {
            k1 = N / 2;
        }
        for (int k = k0; k <= k1; k++) {
            float f = (float)k * bin_hz;
            float wgt = 0.0f;
            if (f <= ctr) {
                wgt = (ctr > lo) ? (f - lo) / (ctr - lo) : 0.0f;
            } else {
                wgt = (hi > ctr) ? (hi - f) / (hi - ctr) : 0.0f;
            }
            if (wgt < 0.0f) {
                wgt = 0.0f;
            }
            acc += wgt * (re[k] * re[k] + im[k] * im[k]);
        }
        out[b] = acc > 1e-10f ? logf(acc) : -23.0f;
    }
}

/* Per-band mean removal + row L2 normalization. */
static void env_normalize(float env[WW_FRAMES][WW_BANDS], int frames)
{
    for (int b = 0; b < WW_BANDS; b++) {
        float mean = 0.0f;
        for (int t = 0; t < frames; t++) {
            mean += env[t][b];
        }
        mean = frames ? mean / frames : 0.0f;
        for (int t = 0; t < frames; t++) {
            env[t][b] -= mean;
        }
    }
    for (int t = 0; t < frames; t++) {
        float nrm = 0.0f;
        for (int b = 0; b < WW_BANDS; b++) {
            nrm += env[t][b] * env[t][b];
        }
        nrm = sqrtf(nrm);
        if (nrm > 1e-6f) {
            for (int b = 0; b < WW_BANDS; b++) {
                env[t][b] /= nrm;
            }
        }
    }
}

/* Envelope + VAD trim (frames under 1% peak RMS dropped front/back). */
void ww_extract_envelope(const int16_t *pcm, int n,
                         float out[WW_FRAMES][WW_BANDS], int *out_n)
{
    const int hop = 400;
    *out_n = 0;
    if (n < hop) {
        return;
    }
    /* Trim FIRST over the full span, THEN resample the voiced region
     * into <= WW_FRAMES frames. (The old cap-then-trim order let the
     * 30-frame cap silently drop the tail of a long utterance, so
     * template and live envelopes covered different word segments.) */
    int total = n / hop;
    if (total > 512) {
        total = 512;
    }
    float peak = 0.0f;
    for (int i = 0; i < n; i++) {
        float a = fabsf((float)pcm[i]);
        if (a > peak) {
            peak = a;
        }
    }
    float thr = 0.01f * peak;
    int first = 0, last = total - 1;
    while (first < total) {
        float rms = 0.0f;
        for (int i = first * hop; i < first * hop + hop && i < n; i++) {
            rms += (float)pcm[i] * pcm[i];
        }
        if (sqrtf(rms / hop) > thr) {
            break;
        }
        first++;
    }
    while (last > first) {
        float rms = 0.0f;
        for (int i = last * hop; i < last * hop + hop && i < n; i++) {
            rms += (float)pcm[i] * pcm[i];
        }
        if (sqrtf(rms / hop) > thr) {
            break;
        }
        last--;
    }
    int used = last - first + 1;
    if (used < 1) {
        return;
    }
    /* voiced mel frames, evenly resampled over the voiced span */
    int out_frames = used < WW_FRAMES ? used : WW_FRAMES;
    for (int t = 0; t < out_frames; t++) {
        int src = first + (int)((long)t * used / out_frames);
        ww_mel_frame(pcm + src * hop, hop, out[t]);
    }
    env_normalize(out, out_frames);
    *out_n = out_frames;
}

/* Utterances -> one template (length-normalized frame-wise mean). */
void ww_train_template(const float envs[WW_UTTS][WW_FRAMES][WW_BANDS],
                       const int lens[WW_UTTS], ww_template_t *tpl)
{
    memset(tpl->env, 0, sizeof(tpl->env));
    int len = 0;
    for (int u = 0; u < WW_UTTS; u++) {
        len += lens[u] > 0 ? lens[u] : 0;
    }
    len = len / WW_UTTS;
    if (len < 1) {
        len = 1;
    }
    if (len > WW_FRAMES) {
        len = WW_FRAMES;
    }
    for (int u = 0; u < WW_UTTS; u++) {
        int lu = lens[u] < 1 ? 1 : lens[u];
        for (int t = 0; t < len; t++) {
            int src = (int)((long)t * lu / len);
            if (src > lu - 1) {
                src = lu - 1;
            }
            for (int b = 0; b < WW_BANDS; b++) {
                tpl->env[t][b] += envs[u][src][b] / (float)WW_UTTS;
            }
        }
    }
    tpl->frames = (uint8_t)len;
    env_normalize(tpl->env, tpl->frames);
}

/* Full-path DTW; distance normalized by path length.
 *
 * NOT REENTRANT (wave-10 P2-6): the cost matrix below is a shared
 * static — callers must serialize. The two live callers run on
 * different tasks (the sensor task's classify path and the LVGL
 * task's wake_word_test via ui_settings); the app-half lock
 * (s_ww_lock, taken by wake_word_feed/wake_word_test) serializes
 * them. A stack matrix was rejected on size: (30+1)^2 floats =
 * 3844 B against a 4 KB sensor-task stack. */
float ww_dtw_distance(const float env[WW_FRAMES][WW_BANDS], int env_n,
                      const ww_template_t *tpl)
{
    if (!tpl || tpl->frames < 1 || env_n < 1) {
        return 1e9f;
    }
    int n = env_n, m = tpl->frames;
    static float cost[WW_FRAMES + 1][WW_FRAMES + 1];
    for (int i = 0; i <= n; i++) {
        for (int j = 0; j <= m; j++) {
            cost[i][j] = 1e30f;
        }
    }
    cost[0][0] = 0.0f;
    for (int i = 1; i <= n; i++) {
        for (int j = 1; j <= m; j++) {
            float d = 0.0f;
            for (int b = 0; b < WW_BANDS; b++) {
                float df = env[i - 1][b] - tpl->env[j - 1][b];
                d += df * df;
            }
            d = sqrtf(d);
            float best = cost[i - 1][j - 1];
            if (cost[i - 1][j] < best) {
                best = cost[i - 1][j];
            }
            if (cost[i][j - 1] < best) {
                best = cost[i][j - 1];
            }
            cost[i][j] = d + best;
        }
    }
    return cost[n][m] / (float)(n + m);
}

/* ---------------- deterministic word synthesizer ----------------
 * Distinct mel envelopes: ON = rising chirp 300->1500 Hz, OFF =
 * falling chirp 1500->300 Hz, 0.55 s, amplitude-blurred. Shared by
 * the sim inject path and the host unit test. */
int ww_sim_word_audio(ww_word_t word, int16_t *out, int cap)
{
    const int lead = 7200;          /* 0.45 s leading silence */
    const int n = lead + 8800;      /* 1 s total: silence + word */
    if (cap < n || !out) {
        return 0;
    }
    memset(out, 0, (size_t)lead * sizeof(out[0]));
    const int wn = 8800;           /* 0.55 s @16 kHz */
    float f0 = (word == WW_WORD_ON) ? 300.0f : 1500.0f;
    float f1 = (word == WW_WORD_ON) ? 1500.0f : 300.0f;
    float phase = 0.0f;
    for (int i = 0; i < wn; i++) {
        float t = (float)i / (float)(wn - 1);
        float f = f0 + (f1 - f0) * t;
        phase += 2.0f * WW_PI * f / 16000.0f;
        float env = 0.6f * (0.35f + 0.65f * sinf(WW_PI * t));
        out[lead + i] = (int16_t)(env * 8000.0f * sinf(phase));
    }
    return n;
}

/* ================= app-side engine ================= */

#ifndef WAKE_WORD_NO_APP

static bool s_tpl_ok[WW_WORD_COUNT];
static ww_template_t s_tpl[WW_WORD_COUNT];

/* wave-10 P2-6: this module's live state (s_rec, s_live, the shared
 * DTW cost matrix inside ww_dtw_distance) is touched from BOTH the
 * sensor task (wake_word_feed -> ww_classify) and the LVGL task
 * (wake_word_test via ui_settings.c) — concurrent entry corrupted the
 * DTW matrix and both tasks' results. One lock serializes the two
 * entry points. Created in wake_word_start() (single-threaded boot,
 * before any task that calls in); callers no-op if it is absent. */
static SemaphoreHandle_t s_ww_lock;

static void ww_lock(void)
{
    if (s_ww_lock) {
        xSemaphoreTake(s_ww_lock, portMAX_DELAY);
    }
}

static void ww_unlock(void)
{
    if (s_ww_lock) {
        xSemaphoreGive(s_ww_lock);
    }
}

static void tpl_load(void)
{
    for (int w = 0; w < WW_WORD_COUNT; w++) {
        s_tpl_ok[w] = false;
    }
    nvs_handle_t h;
    if (nvs_open("wakeword", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    static const char *keys[WW_WORD_COUNT] = { "on", "off" };
    for (int w = 0; w < WW_WORD_COUNT; w++) {
        ww_template_t t;
        size_t len = sizeof(t);
        if (nvs_get_blob(h, keys[w], &t, &len) == ESP_OK &&
            len == sizeof(t) && t.frames >= 1 && t.frames <= WW_FRAMES) {
            s_tpl[w] = t;
            s_tpl_ok[w] = true;
        }
    }
    nvs_close(h);
}

static void tpl_store(ww_word_t word)
{
    nvs_handle_t h;
    if (nvs_open("wakeword", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs open failed (wakeword)");
        return;
    }
    nvs_set_blob(h, word == WW_WORD_ON ? "on" : "off",
                 &s_tpl[word], sizeof(s_tpl[word]));
    nvs_commit(h);
    nvs_close(h);
}

bool wake_word_has_template(ww_word_t word)
{
    return s_tpl_ok[word];
}

void wake_word_clear(ww_word_t word)
{
    s_tpl_ok[word] = false;
    nvs_handle_t h;
    if (nvs_open("wakeword", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, word == WW_WORD_ON ? "on" : "off");
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---- training capture ---- */

static struct {
    bool active;
    ww_word_t word;
    int utt, got;
    int16_t buf[16000];   /* 1 s per utterance cap */
    float envs[WW_UTTS][WW_FRAMES][WW_BANDS];
    int lens[WW_UTTS];
} s_rec;

void wake_word_record_begin(ww_word_t word)
{
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.active = true;
    s_rec.word = word;
}

int wake_word_record_progress(void)
{
    return s_rec.utt;
}

int wake_word_record_feed(const int16_t *pcm, int n)
{
    if (!s_rec.active) {
        return 0;
    }
    int cap = (int)(sizeof(s_rec.buf) / sizeof(s_rec.buf[0]));
    int room = cap - s_rec.got;
    if (n > room) {
        n = room;
    }
    if (n > 0) {
        memcpy(s_rec.buf + s_rec.got, pcm, (size_t)n * sizeof(pcm[0]));
        s_rec.got += n;
    }
    if (s_rec.got >= cap - 400) {   /* ~1 s captured */
        float env[WW_FRAMES][WW_BANDS];
        int used;
        ww_extract_envelope(s_rec.buf, s_rec.got, env, &used);
        if (used >= 4 && s_rec.utt < WW_UTTS) {
            memcpy(s_rec.envs[s_rec.utt], env, sizeof(env));
            s_rec.lens[s_rec.utt] = used;
            s_rec.utt++;
        } else {
            ESP_LOGW(TAG, "utterance too quiet/short — skipped");
        }
        s_rec.got = 0;
        if (s_rec.utt >= WW_UTTS) {
            s_rec.active = false;
            return 0;
        }
    }
    return 1;
}

esp_err_t wake_word_record_commit(void)
{
    if (s_rec.utt < WW_UTTS) {
        return ESP_ERR_INVALID_STATE;
    }
    ww_template_t t;
    ww_train_template(s_rec.envs, s_rec.lens, &t);
    s_tpl[s_rec.word] = t;
    s_tpl_ok[s_rec.word] = true;
    tpl_store(s_rec.word);
    ESP_LOGI(TAG, "template trained for '%s' (%d frames)",
             s_rec.word == WW_WORD_ON ? "on" : "off", t.frames);
    return ESP_OK;
}

/* ---- live matcher ---- */

static int16_t s_live[16000];
static int s_live_n;
static int64_t s_last_hit_us;
static int s_quiet_samples;   /* trailing silence, sample-count based */

/* 0.16 (lax) .. 0.05 (strict) */
static float match_threshold(int sensitivity)
{
    if (sensitivity < 0) {
        sensitivity = 0;
    }
    if (sensitivity > 100) {
        sensitivity = 100;
    }
    return 0.16f - 0.11f * ((float)sensitivity / 100.0f);
}

static void ww_route(ww_word_t word)
{
    int64_t now = esp_timer_get_time();
    if (now - s_last_hit_us < 2000000LL) {
        return;   /* 2 s re-fire guard */
    }
    s_last_hit_us = now;

    clock_mode_t m = power_modes_get();
    bool night = power_modes_in_night_window();
    if (word == WW_WORD_ON) {
        if (m == CLOCK_MODE_NIGHT_SLEEP) {
            power_modes_set(CLOCK_MODE_NIGHT_STANDBY);
            power_modes_voice_hold(true);
        } else if (m == CLOCK_MODE_DAY_IDLE) {
            power_modes_set(CLOCK_MODE_ACTIVE);
        } else {
            ESP_LOGI(TAG, "'clock on' ignored (mode %s)",
                     clock_mode_name(m));
        }
    } else {
        if (night && m == CLOCK_MODE_NIGHT_STANDBY) {
            power_modes_voice_hold(false);
            power_modes_set(CLOCK_MODE_NIGHT_SLEEP);
        } else {
            ESP_LOGI(TAG, "'clock off' ignored (mode %s)",
                     clock_mode_name(m));
        }
    }
}

static void ww_classify(void)
{
    if (s_live_n < 8000) {
        return;
    }
    float env[WW_FRAMES][WW_BANDS];
    int used;
    /* full buffer, not the tail: a word up to 1 s long must fit the
     * window whole; the trailing-silence reset bounds the utterance. */
    int start = 0;
    int len = s_live_n > 16000 ? 16000 : s_live_n;
    ww_extract_envelope(s_live + start, len, env, &used);
    if (used < 4) {
        return;
    }
    clock_settings_t s;
    clock_settings_load(&s);
    if (!s.wake_word_enabled) {
        return;
    }
    float dist[WW_WORD_COUNT];
    for (int w = 0; w < WW_WORD_COUNT; w++) {
        dist[w] = s_tpl_ok[w] ? ww_dtw_distance(env, used, &s_tpl[w]) : 1e9f;
    }
    int best = dist[WW_WORD_ON] <= dist[WW_WORD_OFF] ? WW_WORD_ON
                                                     : WW_WORD_OFF;
    if (dist[best] >= 1e9f) {
        return;   /* nothing trained */
    }
    float runner = dist[1 - best];
    if (dist[best] <= match_threshold(s.wake_word_sensitivity) &&
        (runner >= 1e9f || dist[best] + 0.02f <= runner)) {
        ESP_LOGI(TAG, "match '%s' d=%.3f (runner %.3f)",
                 best == WW_WORD_ON ? "clock on" : "clock off",
                 dist[best], runner < 1e9f ? runner : -1.0f);
        ww_route(best);
        s_live_n = 0;       /* slide past the matched word */
        s_quiet_samples = 0;
    }
}

void wake_word_feed(const int16_t *pcm, int n)
{
    ww_lock();
    if (s_rec.active) {
        wake_word_record_feed(pcm, n);
        ww_unlock();
        return;
    }
    /* Silence tracking is SAMPLE-COUNT based, not wall-clock: the app
     * drains the mic on a 1 s poll, so a wall-clock gap resets the
     * buffer every poll and it can never fill (a real-hw bug the
     * wakeword stress scenario caught). Reset only when the ENTIRE
     * buffer is silence: that flushes leading and trailing silence
     * without ever cutting into a word. Post-slide (the full case
     * below) s_live_n stays pinned at cap, so "entirely silent" is
     * judged against the RETAINED half — once the trailing silence
     * run covers it, everything older has already been slid out or is
     * stale tail, and the buffer must flush or a stale utterance
     * pollutes every later classification (the 8192-sample inter-word
     * gap of the stress wakeword scenario never reaches the 16000
     * sample cap; caught by that gate). */
    int cap = (int)(sizeof(s_live) / sizeof(s_live[0]));
    int flush_ref = s_live_n > cap / 2 ? cap / 2 : s_live_n;
    for (int i = 0; i < n; i++) {
        int32_t a = pcm[i] < 0 ? -(int32_t)pcm[i] : pcm[i];
        if (a < 400) {
            ++s_quiet_samples;
            if (s_quiet_samples > 4000 && s_quiet_samples >= flush_ref) {
                s_live_n = 0;       /* all-silent buffer: flush */
                flush_ref = 0;
            }
        } else {
            s_quiet_samples = 0;
        }
    }
    int room = cap - s_live_n;
    if (n <= room) {
        memcpy(s_live + s_live_n, pcm, (size_t)n * sizeof(pcm[0]));
        s_live_n += n;
    } else {
        if (room > 0) {
            memcpy(s_live, pcm + (n - room),
                   (size_t)room * sizeof(pcm[0]));
            s_live_n = room;
        } else {
            /* FULL (wave-10 P2-6): slide the window — drop the OLDEST
             * half, keep the newest half, and append as much of the
             * new chunk's HEAD as fits. The old path just zeroed
             * s_live_n, discarding the ENTIRE live buffer plus the
             * whole new chunk, so any word spoken while the buffer was
             * full lost its onset and could never match. The slide
             * keeps onsets exactly like the room>0 branch keeps tails. */
            int keep = cap / 2;
            memmove(s_live, s_live + (s_live_n - keep),
                    (size_t)keep * sizeof(s_live[0]));
            s_live_n = keep;
            int room2 = cap - s_live_n;
            int add = n > room2 ? room2 : n;
            memcpy(s_live + s_live_n, pcm, (size_t)add * sizeof(pcm[0]));
            s_live_n += add;
        }
    }
    ww_classify();
    ww_unlock();
}

float wake_word_test(ww_word_t word)
{
    /* Runs on the LVGL task (ui_settings) against the sensor task's
     * live buffer — serialized with feed via s_ww_lock (P2-6). */
    ww_lock();
    if (!s_tpl_ok[word]) {
        ww_unlock();
        return -1.0f;
    }
    float env[WW_FRAMES][WW_BANDS];
    int used;
    ww_extract_envelope(s_live, s_live_n, env, &used);
    if (used < 4) {
        ww_unlock();
        return -1.0f;
    }
    float d = ww_dtw_distance(env, used, &s_tpl[word]);
    ww_unlock();
    return d;
}

esp_err_t wake_word_start(void)
{
    tpl_load();
    if (!s_ww_lock) {
        s_ww_lock = xSemaphoreCreateMutex();
    }
    ESP_LOGI(TAG, "wake-word engine started (on=%d off=%d)",
             s_tpl_ok[WW_WORD_ON], s_tpl_ok[WW_WORD_OFF]);
    return ESP_OK;
}

#endif /* WAKE_WORD_NO_APP */
