/*
 * wake_word.h — template-matched wake words (S35, INMP441).
 *
 * Two fixed slots (ON / OFF). Each is a user-trained template: 3
 * utterances averaged into one mel-envelope matrix, matched at
 * runtime by full-path DTW. TEMPLATE matching, not a neural KWS
 * (documented honestly; the user retrains via settings).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* mel envelope geometry: 13 bands, 25 ms hop (= 400 samples @16k) */
#define WW_BANDS   13
#define WW_FRAMES  30          /* template frames (<= 750 ms word) */
#define WW_UTTS    3           /* utterances per training */

typedef enum {
    WW_WORD_ON = 0,
    WW_WORD_OFF,
    WW_WORD_COUNT,
} ww_word_t;

typedef struct {
    uint8_t frames;                    /* used frames */
    float env[WW_FRAMES][WW_BANDS];    /* mel envelope */
} ww_template_t;

/* ---- pure feature/match math (host-testable, no app deps) ---- */

void ww_mel_frame(const int16_t *pcm, int n, float out[WW_BANDS]);
void ww_extract_envelope(const int16_t *pcm, int n,
                         float out[WW_FRAMES][WW_BANDS], int *out_n);
void ww_train_template(const float envs[WW_UTTS][WW_FRAMES][WW_BANDS],
                       const int lens[WW_UTTS], ww_template_t *tpl);
float ww_dtw_distance(const float env[WW_FRAMES][WW_BANDS], int env_n,
                      const ww_template_t *tpl);

/* Deterministic sim "spoken word" synthesizer: rising chirp (ON) vs
 * falling chirp (OFF), 0.55 s @16k — feeds the engine in sim builds
 * and the host tests. Returns sample count (0 if cap too small). */
int ww_sim_word_audio(ww_word_t word, int16_t *out, int cap);

/* ---- app engine (target + sim; excluded by WAKE_WORD_NO_APP) ---- */

esp_err_t wake_word_start(void);
void wake_word_feed(const int16_t *pcm, int n);

void wake_word_record_begin(ww_word_t word);
int  wake_word_record_feed(const int16_t *pcm, int n);
esp_err_t wake_word_record_commit(void);
float wake_word_test(ww_word_t word);
void wake_word_clear(ww_word_t word);
bool wake_word_has_template(ww_word_t word);
int  wake_word_record_progress(void);

#ifdef __cplusplus
}
#endif
