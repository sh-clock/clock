/*
 * ws_frame.c — WS radar frame build/parse + §10 plaintext codec (the
 * C61 is the crypto owner; §18.2). Pure code paths on purpose: the
 * host selftest (scripts/ws_selftest) compiles this file unchanged
 * against OpenSSL-backed shims of the crypto engine.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>

#include "crypto_engine.h"
#include "clock_model.h"
#include "ws_frame.h"

/* §10 replay window on the authenticated ts (wrap-safe compare). */
int ws_replay_ok(uint32_t ts, uint32_t now)
{
    int64_t d = (int64_t)now - (int64_t)ts;
    return d <= WS_REPLAY_WINDOW_S && d >= -WS_REPLAY_WINDOW_S;
}

/* Binary frame: kind u8 | ts u32 | nonce 12B | ct (GCM under K_c2u) */
size_t ws_frame_build(uint8_t kind, uint32_t ts, const uint8_t *pt, size_t pt_len,
                      uint8_t *out, size_t cap)
{
    if (kind != WS_KIND_STATUS && kind != WS_KIND_EVENT) {
        return 0;               /* §10 defines exactly two kinds */
    }
    uint8_t sealed[12 + WS_PT_MAX + 16];
    if (pt_len > WS_PT_MAX) {
        return 0;
    }
    size_t sealed_len = 0;
    if (crypto_engine_ws_encrypt(kind, ts, pt, pt_len, sealed, sizeof(sealed),
                                 &sealed_len) != ESP_OK) {
        return 0;
    }
    if (5 + sealed_len > cap) {
        return 0;               /* caller buffer too small */
    }
    size_t n = 0;
    out[n++] = kind;
    out[n++] = ts >> 24; out[n++] = ts >> 16; out[n++] = ts >> 8; out[n++] = ts;
    memcpy(out + n, sealed, sealed_len);
    return n + sealed_len;
}

int ws_frame_parse(const uint8_t *buf, size_t len, ws_frame_t *out)
{
    if (len < 1 + 4 + 12 + 16) {
        return -1;
    }
    out->kind = buf[0];
    out->ts = (uint32_t)buf[1] << 24 | (uint32_t)buf[2] << 16 |
              (uint32_t)buf[3] << 8 | buf[4];
    const uint8_t *nonce = buf + 5;
    const uint8_t *ct = buf + 5 + 12;
    size_t ct_len = len - 5 - 12;
    if (out->kind != WS_KIND_STATUS && out->kind != WS_KIND_EVENT) {
        return -1;              /* unknown kind: not a §10 frame */
    }
    if (crypto_engine_ws_decrypt(out->kind, out->ts, nonce, 12, ct, ct_len,
                                 out->pt, sizeof(out->pt), &out->pt_len) != ESP_OK) {
        return -1;              /* tag failure: fabricated/substituted (T2) */
    }
    out->pt[out->pt_len] = 0;   /* pt is JSON text — keep it NUL-terminated */
    return 0;
}

/* ---- §10 plaintext codec ---------------------------------------------- */

const char *ws_state_str(uint8_t clock_mode)
{
    switch ((clock_mode_t)clock_mode) {
    case CLOCK_MODE_ACTIVE:
    case CLOCK_MODE_ALARM:
        return "present";
    case CLOCK_MODE_DAY_IDLE:
        return "away";
    case CLOCK_MODE_NIGHT_STANDBY:
    case CLOCK_MODE_NIGHT_SLEEP:
        return "night";
    default:
        return NULL;            /* no telemetry yet — §10 state:null */
    }
}

/* Bounded append: every piece is a constrained charset (§5 hex fields
 * lowercase; ids [a-z0-9:-]; ISO dates; fixed event names), so no JSON
 * escaping is required — only length bounds. */
#define WS_PUTS(lit) do {                                   \
    size_t _l = sizeof(lit) - 1;                             \
    if (n + _l >= cap) { return 0; }                        \
    memcpy(out + n, (lit), _l); n += _l;                    \
} while (0)
#define WS_PUT(s) do {                                      \
    size_t _l = strlen(s);                                  \
    if (n + _l >= cap) { return 0; }                        \
    memcpy(out + n, (s), _l); n += _l;                      \
} while (0)

size_t ws_pt_event(char *out, size_t cap, const char *event,
                   const char *alm, const char *date, const char *occ)
{
    size_t n = 0;
    WS_PUTS("{\"event\":\""); WS_PUT(event);
    WS_PUTS("\",\"alm\":\""); WS_PUT(alm);
    if (date && date[0]) {
        WS_PUTS("\",\"date\":\""); WS_PUT(date);
    }
    if (occ && occ[0]) {
        WS_PUTS("\",\"occ\":\""); WS_PUT(occ);
    }
    WS_PUTS("\"}");
    out[n] = 0;
    return n;
}

size_t ws_pt_status(char *out, size_t cap, const char *state,
                    const char *const *missed, size_t missed_n)
{
    size_t n = 0;
    WS_PUTS("{\"src\":\"clock\",\"battery\":null,\"charging\":null,\"state\":");
    if (state) {
        WS_PUTS("\""); WS_PUT(state); WS_PUTS("\"");
    } else {
        WS_PUTS("null");
    }
    WS_PUTS(",\"missed\":[");
    for (size_t i = 0; i < missed_n; i++) {
        if (i) {
            WS_PUTS(",");
        }
        WS_PUTS("\""); WS_PUT(missed[i]); WS_PUTS("\"");
    }
    WS_PUTS("]}");
    out[n] = 0;
    return n;
}

#undef WS_PUTS
#undef WS_PUT

/* Extract one JSON string field into dst (NUL-terminated). Returns 0
 * when the key exists and the value fits, -1 otherwise. */
static int get_str(const char *pt, const char *key, char *dst, size_t cap)
{
    char needle[10];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(pt, needle);
    if (!p) {
        return -1;
    }
    p = strchr(p + strlen(needle), ':');
    if (!p) {
        return -1;
    }
    p++;
    while (*p == ' ') {
        p++;
    }
    if (*p != '"') {
        return -1;              /* null / number — not a string field */
    }
    p++;
    const char *e = strchr(p, '"');
    if (!e) {
        return -1;
    }
    if ((size_t)(e - p) >= cap) {
        return -1;
    }
    memcpy(dst, p, (size_t)(e - p));
    dst[e - p] = 0;
    return 0;
}

int ws_pt_parse_event(const char *pt, ws_event_pt_t *out)
{
    if (!pt) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (get_str(pt, "event", out->event, sizeof(out->event)) != 0 ||
        get_str(pt, "alm", out->alm, sizeof(out->alm)) != 0) {
        return -1;
    }
    /* date/occ are optional per the §10 tables (silenced/snoozed carry
     * no date); an absent field stays an empty string. */
    get_str(pt, "date", out->date, sizeof(out->date));
    get_str(pt, "occ", out->occ, sizeof(out->occ));
    return 0;
}

int ws_pt_parse_status(const char *pt, ws_status_pt_t *out)
{
    if (!pt) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (get_str(pt, "src", out->src, sizeof(out->src)) != 0) {
        return -1;   /* §10: src is the one mandatory-ish field */
    }
    /* state is optional/null (§10 "fields optional/null") — absent or
     * null stays "" (get_str returns -1 on a non-string value). */
    get_str(pt, "state", out->state, sizeof(out->state));
    return 0;
}
