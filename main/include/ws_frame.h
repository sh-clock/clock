#pragma once
/*
 * ws_frame.h — WS radar frame helpers (§10).
 *
 * Binary frame: kind u8 | ts u32be | nonce 12B | ct, where ct is
 * AES-256-GCM(K_c2u, nonce, plaintext, AAD = "ws" || u8(kind) ||
 * u32be(ts)) — the (kind, ts) header is INSIDE the AAD, so any flip of
 * it fails the tag and the replay window below runs on the
 * AUTHENTICATED ts only.
 *
 * Host-testable: the selftest (scripts/ws_selftest) compiles the real
 * ws_frame.c against OpenSSL-backed PSA shims and cross-checks frames
 * with an independent HKDF/GCM/HMAC derivation.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* §10 frame kinds (binary). */
#define WS_KIND_STATUS 0x01
#define WS_KIND_EVENT  0x02

/* Status plaintext can carry a 12-alarm "missed" array (~650 B) — the
 * old 512-byte buffer rejected valid frames near the cap. +1 keeps
 * room for the NUL ws_frame_parse appends (pt is JSON text). */
#define WS_PT_MAX 1024

typedef struct {
    uint8_t kind;
    uint32_t ts;
    uint8_t pt[WS_PT_MAX + 1];
    size_t pt_len;
} ws_frame_t;

/* Seal a frame (header + nonce + ct). Returns total bytes, 0 on error
 * (bad kind / payload too large / GCM failure). */
size_t ws_frame_build(uint8_t kind, uint32_t ts, const uint8_t *pt, size_t pt_len,
                      uint8_t *out, size_t cap);

/* Open + authenticate a frame. 0 on success; the AAD binds (kind, ts)
 * so a flipped header fails the GCM tag. */
int ws_frame_parse(const uint8_t *buf, size_t len, ws_frame_t *out);

/* §10/§2 EVENT_REPLAY_WINDOW: |now - ts| <= 120 s, on the
 * AUTHENTICATED ts (call only after ws_frame_parse succeeded).
 * Wrap-safe (signed difference). Returns 1 ok, 0 stale/future. */
#define WS_REPLAY_WINDOW_S 120
int ws_replay_ok(uint32_t ts, uint32_t now);

/* ---- §10 plaintext codec (JSON) --------------------------------------- */

/* Event names (§10 tables). */
#define WS_EV_RING       "ring"
#define WS_EV_SILENCED   "silenced"
#define WS_EV_SNOOZED    "snoozed"
#define WS_EV_EXIT_PROOF "exit_proof"

/* status "state" (§10): ACTIVE/ALARM -> present, DAY_IDLE -> away,
 * NIGHT_* -> night; NULL when no telemetry has arrived yet. */
const char *ws_state_str(uint8_t clock_mode);

/* Build an event plaintext: {"event":..,"alm":..[,"date":..],"occ":..}.
 * date is included for ring/exit_proof and omitted for silenced/
 * snoozed per the §10 tables. All field values are constrained charsets
 * (ids [a-z0-9:-], ISO dates, hex16, fixed event names) — no JSON
 * escaping is needed or performed. Returns the length, 0 on overflow. */
size_t ws_pt_event(char *out, size_t cap, const char *event,
                   const char *alm, const char *date, const char *occ);

/* Clock status plaintext: battery/charging are null on this clock (no
 * battery hardware — mains powered; §10 "clock sends" them, null is
 * the honest value), state per ws_state_str (NULL -> JSON null),
 * missed = alarm ids that reached the escalation cap since their last
 * ring (§11). Returns the length, 0 on overflow. */
size_t ws_pt_status(char *out, size_t cap, const char *state,
                    const char *const *missed, size_t missed_n);

/* Parse an event plaintext (strict-minimal hand walk, repo style).
 * Fills event/alm always, date/occ when present. Returns 0 on a
 * well-formed event (event + alm present), -1 otherwise. Unknown
 * fields are ignored (§17 forward compatibility). */
typedef struct {
    char event[16];
    char alm[48];
    char date[11];
    char occ[17];
} ws_event_pt_t;
int ws_pt_parse_event(const char *pt, ws_event_pt_t *out);

/* Parse a status plaintext (§10 "status plaintext (JSON, both
 * directions, fields optional/null)"): src ("clock"|"ui") and state
 * ("present"|"away"|"night"). battery/charging/missed have no
 * clock-side consumer and are ignored; unknown fields are ignored
 * (§17). Absent or null fields stay EMPTY STRINGS — state "" means
 * "no verdict" (the ui sent nothing useful; nothing is relayed).
 * Returns 0 on a well-formed status (src present), -1 otherwise. */
typedef struct {
    char src[8];      /* "clock"|"ui" or "" */
    char state[12];   /* "present"|"away"|"night" or "" (absent/null) */
} ws_status_pt_t;
int ws_pt_parse_status(const char *pt, ws_status_pt_t *out);

#ifdef __cplusplus
}
#endif
