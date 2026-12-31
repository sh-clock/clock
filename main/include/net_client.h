#pragma once
/*
 * net_client.h — C61 network client API.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t net_client_start(void);
esp_err_t net_get(const char *path, char *buf, size_t cap, size_t *out_len);

/* ---- row ingest (net_rows.c) — engine-internal, used by the sync walk ---- */

/* §9a R1 manifest check + bandwidth skip for ONE row (net_rows.c):
 * NET_ROW_FETCH = the caller must GET the envelope (unknown row, newer
 * ver, or manifest ver < cached = server inconsistency — log + fetch
 * once); NET_ROW_EMIT = the row is UNCHANGED (manifest ver == the ver
 * last delivered) and was just re-emitted onto the bus from the
 * engine's delivered-row cache — no GET needed. */
typedef enum {
    NET_ROW_FETCH = 0,
    NET_ROW_EMIT,
} net_row_live_t;

net_row_live_t net_rows_row_live(const char *id, uint32_t mver);

/* Ingest one fetched envelope. Returns NET_INGEST_APPLIED (row landed
 * on the bus), NET_INGEST_STALE (§9a R1 ver-floor rejection — replay/
 * rollback; the caller re-fetches ONCE, then keeps its cache) or
 * NET_INGEST_BAD (parse/tag failure — drop, retry next session). */
#define NET_INGEST_APPLIED 0
#define NET_INGEST_STALE  (-1)
#define NET_INGEST_BAD    (-2)

int net_rows_ingest(const char *env, size_t len);

/* /config clear-field ingest (§8.2/§9a R4): strictly-validated ep. */
void net_config_ingest(const char *cfg, size_t len);

/* Drop the delivered-row cache (test/hygiene hook: cold engine). */
void net_rows_cache_reset(void);

/* Monotonic delivered-row cache diagnostics (wave-7): wholesale pool
 * resets (a full-refetch session) and compaction passes (dead-byte
 * reclaims). Read as deltas around a scenario; NOT cleared by
 * net_rows_cache_reset. */
uint32_t net_rows_cache_wrap_count(void);
uint32_t net_rows_cache_compact_count(void);

/* Re-emit the cached plaintext of ONE row (the §9a R1 keep-the-cache
 * paths: stale envelope served / GET failed — the P4 still gets our
 * best known content). Returns false when the id is not cached. */
bool net_rows_reemit_cached(const char *id);

#ifdef __cplusplus
}
#endif
