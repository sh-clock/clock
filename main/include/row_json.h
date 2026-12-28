#pragma once
/*
 * row_json.h — minimal row-blob JSON parser (alarms / calendar / todos
 * payloads from §11-§13). No dynamic allocation; bounded fields.
 *
 * Also: rows_batch_apply() — the P4's ROWS_BATCH ingest (plain
 * multi-row bodies §18.3 + the v5.7 chunked single-row transport,
 * bus_proto.h). Defined in row_json.c so the host selftest
 * (scripts/net_selftest) compiles the exact firmware ingest path.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Parses one payload blob by id namespace prefix ("alm:"/"cal:"/"todo:")
 * and merges into the app row cache. Malformed blobs are ignored with
 * an error log (never crash, never block the bus pump). */
void row_parse_blob(const char *id, const char *json, size_t len);

/* Apply one bus ROWS_BATCH body: a plain batch (count u16 then count
 * rows of {bus_row_hdr_t + id + blob}) or — v5.7 — one CHUNK of a
 * single oversized row (count == BUS_ROWS_CHUNK_FLAG, reassembled
 * across frames; bus_proto.h). Returns true iff at least one COMPLETE
 * row was applied to the row cache (the caller refreshes dependent UI
 * once per row, not once per chunk). */
bool rows_batch_apply(const uint8_t *body, uint16_t len);

/* Drop the §9a R1 per-row ver floor table (v5.10). The session marker
 * does this internally; exposed for host-test hygiene (a simulated
 * fresh P4 mid-scenario, where no marker frame is on the wire). */
void row_json_floor_reset(void);

#ifdef __cplusplus
}
#endif
