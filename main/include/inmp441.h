/*
 * inmp441.h — INMP441 I2S MEMS microphone (wake words, S35).
 *
 * I2S1 RX (I2S0 is the MAX98357A TX, audio_hw.c): 16 kHz mono
 * 32-bit slots, L/R pin tied low -> left channel. Polled from the
 * sensor task like every other sensor (sensor_hal_poll_all).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Samples handed to the wake-word engine per poll: one 25 ms frame is
 * 400 samples; the poll drains two frames worth (32-slot stereo-ish
 * packing is mono here). Kept small so the 1 Hz-ish poll never holds
 * the sensor task long. */
#define INMP441_CHUNK 512

esp_err_t inmp441_init(void);

/* Pull pending audio into out[] (16-bit PCM, left channel); returns
 * the sample count (0 when idle/no data). */
int inmp441_read(int16_t *out, int cap);

/* Mic health for honest reporting (init failed / not wired). */
bool inmp441_connected(void);

/* Drain task pump (S40): launched from inmp441_init on hw builds. */
void inmp441_start_drain(void);

#ifdef __cplusplus
}
#endif
