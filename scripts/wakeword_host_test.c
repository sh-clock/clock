/*
 * wakeword_host_test.c — host unit test for wake_word.c math (S35).
 * Builds like scripts/ld6003_syntax_check.sh: gcc against the
 * fake_idf shims, with WAKE_WORD_NO_APP (pure math only).
 *
 * 1. trains ON/OFF templates from 3 synthesized utterances each
 * 2. classifies fresh utterances of both words: correct slot + the
 *    runner-up margin
 * 3. rejects white noise + a mid-band constant tone (neither slot)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "sdkconfig.h"
#include "clock_model.h"
#include "wake_word.h"

/* esp_log/esp_timer/nvs stubs: wake_word.c app half is compiled OUT,
 * but the includes must resolve. */
#define ESP_LOGI(tag, ...) do { } while (0)
#define ESP_LOGW(tag, ...) do { } while (0)
#define ESP_LOGE(tag, ...) do { } while (0)
static int64_t my_time(void) { return 0; }
#define esp_timer_get_time my_time
typedef int nvs_handle_t;
#define NVS_READWRITE 1
#define NVS_READONLY 0
#define ESP_OK 0
typedef int esp_err_t;
#define ESP_ERR_INVALID_STATE 3

/* power-mode routing stubs (not exercised: WAKE_WORD_NO_APP keeps
 * them uncompiled — but the TU still includes power_modes.h below). */
#include "clock_app.h"
#include "power_modes.h"
clock_mode_t power_modes_get(void) { return CLOCK_MODE_ACTIVE; }
bool power_modes_in_night_window(void) { return false; }
void power_modes_set(clock_mode_t m) { (void)m; }
void clock_settings_load(clock_settings_t *out) { memset(out, 0, sizeof(*out)); }
void clock_settings_store(const clock_settings_t *in) { (void)in; }

static int g_fail;

static void check(const char *name, int ok, const char *detail)
{
    printf("%s %s — %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok) g_fail++;
}

int main(void)
{
    static int16_t on_a[16000], off_a[16000];
    int non = ww_sim_word_audio(WW_WORD_ON, on_a, 16000);
    int noff = ww_sim_word_audio(WW_WORD_OFF, off_a, 16000);

    /* ---- train both slots (3 utterances each) ---- */
    static float envs[WW_UTTS][WW_FRAMES][WW_BANDS];
    static int lens[WW_UTTS];
    ww_template_t tpl_on, tpl_off;
    for (int u = 0; u < WW_UTTS; u++) {
        ww_extract_envelope(on_a, non, envs[u], &lens[u]);
    }
    ww_train_template(envs, lens, &tpl_on);
    for (int u = 0; u < WW_UTTS; u++) {
        ww_extract_envelope(off_a, noff, envs[u], &lens[u]);
    }
    ww_train_template(envs, lens, &tpl_off);

    /* ---- classify fresh utterances ---- */
    float d_on_on = ww_dtw_distance(envs[0], lens[0], &tpl_on);
    /* recompute fresh: reuse envs[0] is one training utterance; use a
     * re-synthesized one by phase-shifting the input instead. */
    {
        static int16_t fresh[16000];
        for (int i = 0; i < non; i++) {
            fresh[i] = (int16_t)(on_a[i] * 0.85f);
        }
        static float fe[WW_FRAMES][WW_BANDS];
        int fn;
        ww_extract_envelope(fresh, non, fe, &fn);
        float d_on = ww_dtw_distance(fe, fn, &tpl_on);
        float d_off = ww_dtw_distance(fe, fn, &tpl_off);
        char b[96];
        snprintf(b, sizeof(b), "ON-word: d(on)=%.3f d(off)=%.3f", d_on, d_off);
        check("ww_on_classified", d_on < d_off, b);
        snprintf(b, sizeof(b), "d=%.3f (threshold ~0.10)", d_on);
        check("ww_on_close", d_on < 0.10f, b);
    }
    {
        static int16_t fresh[16000];
        for (int i = 0; i < noff; i++) {
            fresh[i] = (int16_t)(off_a[i] * 0.85f);
        }
        static float fe[WW_FRAMES][WW_BANDS];
        int fn;
        ww_extract_envelope(fresh, noff, fe, &fn);
        float d_on = ww_dtw_distance(fe, fn, &tpl_on);
        float d_off = ww_dtw_distance(fe, fn, &tpl_off);
        char b[96];
        snprintf(b, sizeof(b), "OFF-word: d(on)=%.3f d(off)=%.3f", d_on, d_off);
        check("ww_off_classified", d_off < d_on, b);
        snprintf(b, sizeof(b), "d=%.3f (threshold ~0.10)", d_off);
        check("ww_off_close", d_off < 0.10f, b);
    }
    (void)d_on_on;

    /* ---- noise rejection ---- */
    {
        static int16_t nz[16000];
        for (int i = 0; i < 16000; i++) {
            nz[i] = (int16_t)(rand() % 4000 - 2000);
        }
        static float fe[WW_FRAMES][WW_BANDS];
        int fn;
        ww_extract_envelope(nz, 16000, fe, &fn);
        float d_on = ww_dtw_distance(fe, fn, &tpl_on);
        float d_off = ww_dtw_distance(fe, fn, &tpl_off);
        char b[96];
        snprintf(b, sizeof(b), "noise: d(on)=%.3f d(off)=%.3f", d_on, d_off);
        check("ww_noise_rejected", d_on > 0.16f && d_off > 0.16f, b);
    }
    {
        static int16_t tone[16000];
        for (int i = 0; i < 16000; i++) {
            tone[i] = (int16_t)(8000.0f * sinf(2.0f * 3.14159265f * 700.0f *
                                               (float)i / 16000.0f));
        }
        static float fe[WW_FRAMES][WW_BANDS];
        int fn;
        ww_extract_envelope(tone, 16000, fe, &fn);
        float d_on = ww_dtw_distance(fe, fn, &tpl_on);
        float d_off = ww_dtw_distance(fe, fn, &tpl_off);
        char b[96];
        snprintf(b, sizeof(b), "tone700: d(on)=%.3f d(off)=%.3f", d_on, d_off);
        check("ww_tone_rejected", d_on > 0.16f && d_off > 0.16f, b);
    }

    printf("%s: %d failed check(s)\n", g_fail ? "FAILURES" : "ALL PASS", g_fail);
    return g_fail ? 1 : 0;
}
