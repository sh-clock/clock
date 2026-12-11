#pragma once
/*
 * row_json.h — minimal row-blob JSON parser (alarms / calendar / todos
 * payloads from §11-§13). No dynamic allocation; bounded fields.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Parses one payload blob by id namespace prefix ("alm:"/"cal:"/"todo:")
 * and merges into the app row cache. Malformed blobs are ignored with
 * an error log (never crash, never block the bus pump). */
void row_parse_blob(const char *id, const char *json, size_t len);

#ifdef __cplusplus
}
#endif
