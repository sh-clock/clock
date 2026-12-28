/*
 * row_json.c — hand-rolled, allocation-free JSON reader for the three
 * row payloads. Strict field-by-field scanning (no generic DOM): keeps
 * it small, fast, and audit-friendly. Values are bounded-copied.
 *
 * Supported payload shapes (protocol §11-§13):
 *   alm:  {"kind":"weekly"|"once","days":0..127,"date":"YYYY-MM-DD",
 *          "hh":H,"mm":M,"label":"text","enabled":bool,"require_exit":bool}
 *   cal:  {"events":[{"id":"d:|t:{uuid}","date":"YYYY-MM-DD","hh":H,
 *          "mm":M,"title":"text","priority":u8}]}
 *   todo: {"text":"...","done":bool,"done_at":u32|null,"pri":u8}
 *
 * Also owns rows_batch_apply() — the P4's ROWS_BATCH ingest (plain
 * multi-row bodies §18.3 + v5.7 chunked single-row transport,
 * bus_proto.h, + the v5.8 count==0 session marker that resets the
 * §12/§13 caches to the manifest's live set, §7) — because it is the
 * row-ingest unit: bus bodies in, row cache out. Living here (not
 * bus_client.c) lets the host selftest (scripts/net_selftest)
 * compile the exact firmware ingest path with no LVGL/UART shims.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <esp_log.h>

#include "clock_model.h"
#include "clock_app.h"
#include "row_json.h"
#include "bus_proto.h"

static const char *TAG = "rowjson";

/* ---- tiny scanner ------------------------------------------------------ */

typedef struct {
    const char *s;
    size_t n;
    size_t i;
} scan_t;

static void skip_ws(scan_t *sc)
{
    while (sc->i < sc->n && (sc->s[sc->i] == ' ' || sc->s[sc->i] == '\n' ||
                             sc->s[sc->i] == '\r' || sc->s[sc->i] == '\t')) {
        sc->i++;
    }
}

/* Consume the literal token if present (true/false/null). */
static bool match_lit(scan_t *sc, const char *lit)
{
    skip_ws(sc);
    size_t l = strlen(lit);
    if (sc->i + l <= sc->n && strncmp(sc->s + sc->i, lit, l) == 0) {
        sc->i += l;
        return true;
    }
    return false;
}

static bool eat(scan_t *sc, char c)
{
    skip_ws(sc);
    if (sc->i < sc->n && sc->s[sc->i] == c) {
        sc->i++;
        return true;
    }
    return false;
}

/* reads "key" (no escape handling: keys are plain ASCII in this protocol) */
static bool read_key(scan_t *sc, char *out, size_t cap)
{
    skip_ws(sc);
    if (!eat(sc, '"')) {
        return false;
    }
    size_t o = 0;
    while (sc->i < sc->n && sc->s[sc->i] != '"') {
        if (o + 1 < cap) {
            out[o++] = sc->s[sc->i];
        }
        sc->i++;
    }
    out[o] = 0;
    return eat(sc, '"');
}

/* reads a JSON string value with basic escapes (\" \\ \n \t \uXXXX passthrough) */
static bool read_str(scan_t *sc, char *out, size_t cap)
{
    skip_ws(sc);
    if (!eat(sc, '"')) {
        return false;
    }
    size_t o = 0;
    while (sc->i < sc->n && sc->s[sc->i] != '"') {
        char c = sc->s[sc->i];
        if (c == '\\' && sc->i + 1 < sc->n) {
            sc->i++;
            char e = sc->s[sc->i];
            switch (e) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            default:  c = e;  break;   // \" \\ \uXXXX: keep raw char
            }
        }
        if (o + 1 < cap) {
            out[o++] = c;
        }
        sc->i++;
    }
    out[o] = 0;
    return eat(sc, '"');
}

static bool read_int(scan_t *sc, long *out)
{
    skip_ws(sc);
    bool neg = false;
    if (sc->i < sc->n && (sc->s[sc->i] == '-' || sc->s[sc->i] == '+')) {
        neg = sc->s[sc->i] == '-';
        sc->i++;
    }
    if (sc->i >= sc->n || sc->s[sc->i] < '0' || sc->s[sc->i] > '9') {
        return false;
    }
    long v = 0;
    while (sc->i < sc->n && sc->s[sc->i] >= '0' && sc->s[sc->i] <= '9') {
        v = v * 10 + (sc->s[sc->i] - '0');
        if (v > 2000000000L) {
            v = 2000000000L;   // saturate; fields are small by protocol
        }
        sc->i++;
    }
    *out = neg ? -v : v;
    return true;
}

/* Full-range u32 reader (§13 done_at is u32: legal values run to
 * 4294967295). read_int saturates at 2e9 to keep its 32-bit `long'
 * accumulation from wrapping on small-field inputs — which silently
 * corrupted large done_at values (4294967295 became 2000000000,
 * session-27 audit P2-1). This reader accumulates in uint32_t with an
 * overflow check and REJECTS anything above 0xFFFFFFFF as malformed
 * (§5 strict) instead of saturating. */
static bool read_u32(scan_t *sc, uint32_t *out)
{
    skip_ws(sc);
    if (sc->i < sc->n && sc->s[sc->i] == '-') {
        return false;   /* u32 per §13: negatives are malformed */
    }
    if (sc->i >= sc->n || sc->s[sc->i] < '0' || sc->s[sc->i] > '9') {
        return false;
    }
    uint32_t v = 0;
    while (sc->i < sc->n && sc->s[sc->i] >= '0' && sc->s[sc->i] <= '9') {
        uint32_t d = (uint32_t)(sc->s[sc->i] - '0');
        if (v > (0xFFFFFFFFu - d) / 10u) {
            return false;   /* above u32: malformed, not saturated */
        }
        v = v * 10u + d;
        sc->i++;
    }
    *out = v;
    return true;
}

/* Consume ONE complete JSON number token: the integer digits, an
 * optional fraction ".digits", and an optional exponent "[eE][+-]
 * digits" — all in one bounded scan (no value is accumulated). */
static bool read_number_token(scan_t *sc)
{
    skip_ws(sc);
    if (sc->i < sc->n && (sc->s[sc->i] == '-' || sc->s[sc->i] == '+')) {
        sc->i++;
    }
    if (sc->i >= sc->n || sc->s[sc->i] < '0' || sc->s[sc->i] > '9') {
        return false;
    }
    while (sc->i < sc->n && sc->s[sc->i] >= '0' && sc->s[sc->i] <= '9') {
        sc->i++;
    }
    if (sc->i < sc->n && sc->s[sc->i] == '.') {
        sc->i++;
        if (sc->i >= sc->n || sc->s[sc->i] < '0' || sc->s[sc->i] > '9') {
            return false;   /* "." with no digits is malformed JSON */
        }
        while (sc->i < sc->n && sc->s[sc->i] >= '0' && sc->s[sc->i] <= '9') {
            sc->i++;
        }
    }
    if (sc->i < sc->n && (sc->s[sc->i] == 'e' || sc->s[sc->i] == 'E')) {
        sc->i++;
        if (sc->i < sc->n && (sc->s[sc->i] == '+' || sc->s[sc->i] == '-')) {
            sc->i++;
        }
        if (sc->i >= sc->n || sc->s[sc->i] < '0' || sc->s[sc->i] > '9') {
            return false;   /* "1e" with no digits is malformed JSON */
        }
        while (sc->i < sc->n && sc->s[sc->i] >= '0' && sc->s[sc->i] <= '9') {
            sc->i++;
        }
    }
    return true;
}

/* returns: 0 = false, 1 = true, -1 = not a bool */
static int read_bool(scan_t *sc)
{
    skip_ws(sc);
    if (sc->n - sc->i >= 5 && strncmp(sc->s + sc->i, "false", 5) == 0) {
        sc->i += 5;
        return 0;
    }
    if (sc->n - sc->i >= 4 && strncmp(sc->s + sc->i, "true", 4) == 0) {
        sc->i += 4;
        return 1;
    }
    return -1;
}

static bool read_null(scan_t *sc)
{
    skip_ws(sc);
    if (sc->n > sc->i && sc->n - sc->i >= 4 && strncmp(sc->s + sc->i, "null", 4) == 0) {
        sc->i += 4;
        return true;
    }
    return false;
}

/* ---- shared helpers ----------------------------------------------------- */

/* §5 forward compat: skip ONE unknown field value — string (escape
 * aware), object/array (string-aware depth count so braces inside
 * quoted strings cannot corrupt it), true/false/null literal, or a
 * NUMBER. Returns false only on unknown non-literal garbage.
 *
 * PEEK at the string's opening quote instead of eating it: read_str's
 * contract is a stream sitting ON the quote (it consumes the quote,
 * the bounded copy, and the closing quote itself). The old
 * `if (eat(sc, '"')) return read_str(...)` consumed the opening quote
 * first, so read_str's own eat('"') matched the FIRST CONTENT CHAR —
 * any unknown field with a string value then failed the whole row
 * (for an empty string it swallowed the closing quote and desynced
 * the scan even further), dropping every row a future writer grows a
 * string field on, against §5 "unspecified fields are ignored"
 * (fixed in e77951a).
 *
 * Numbers have the SAME failure class and the matching fix: read_int
 * consumes only [+-]?digits and stops at '.'/'e', so an unknown field
 * carrying 1.5, 2e3 or -1.5E-3 left the scan mid-token — the field
 * loop then expected ',' or '}' and found the leftover fraction or
 * exponent, dropping the whole row (session-27 audit P1-1). skip_value
 * now consumes the COMPLETE number token (integer part, optional
 * fraction, optional exponent) via read_number_token. */
static bool skip_value(scan_t *sc)
{
    skip_ws(sc);
    if (sc->i < sc->n && sc->s[sc->i] == '"') {
        char skip[64];
        return read_str(sc, skip, sizeof(skip));
    }
    if (eat(sc, '{') || eat(sc, '[')) {
        char open = sc->s[sc->i - 1];
        char close = (open == '{') ? '}' : ']';
        int depth = 1;
        bool in_str = false;
        while (sc->i < sc->n && depth > 0) {
            char c = sc->s[sc->i];
            if (in_str) {
                if (c == '\\' && sc->i + 1 < sc->n) {
                    sc->i += 2;   /* escaped char: skip both */
                    continue;
                }
                if (c == '"') {
                    in_str = false;
                }
            } else {
                if (c == '"') {
                    in_str = true;
                } else if (c == open || c == '[' || c == '{') {
                    depth++;
                } else if (c == close || c == ']' || c == '}') {
                    depth--;
                }
            }
            sc->i++;
        }
        return depth == 0;   /* false: unterminated container */
    }
    if (match_lit(sc, "true") || match_lit(sc, "false") ||
        match_lit(sc, "null")) {
        return true;         /* literals consumed */
    }
    return read_number_token(sc);
}

/* "YYYY-MM-DD" -> date_packed, with range validation (y 2000..2127,
 * m 1..12, d 1..31 — out-of-range dates silently wrap in the 16-bit
 * pack, so they are rejected instead; §5 strict). */
static bool parse_date_packed(const char *v, uint16_t *out)
{
    int y, m, dd;
    if (sscanf(v, "%4d-%2d-%2d", &y, &m, &dd) != 3 ||
        y < 2000 || y > 2127 || m < 1 || m > 12 || dd < 1 || dd > 31) {
        return false;
    }
    *out = (uint16_t)(((y - 2000) << 9) | (m << 5) | dd);
    return true;
}

/* ---- alarm payload ------------------------------------------------------ */

static bool parse_alarm(scan_t *sc, clock_alarm_t *a)
{
    memset(a, 0, sizeof(*a));
    a->kind = CLOCK_ALARM_WEEKLY;
    a->days = 0;
    if (!eat(sc, '{')) {
        return false;
    }
    bool have_hh = false, have_mm = false, have_label = false;
    if (eat(sc, '}')) {
        return false;   // empty object is not a valid alarm
    }
    while (1) {
        char key[24];
        if (!read_key(sc, key, sizeof(key))) {
            return false;
        }
        if (!eat(sc, ':')) {
            return false;
        }
        if (strcmp(key, "kind") == 0) {
            char v[16];
            if (!read_str(sc, v, sizeof(v))) {
                return false;
            }
            if (strcmp(v, "once") == 0) {
                a->kind = CLOCK_ALARM_ONCE;
            } else if (strcmp(v, "weekly") == 0) {
                a->kind = CLOCK_ALARM_WEEKLY;
            } else {
                return false;
            }
        } else if (strcmp(key, "days") == 0) {
            long d;
            if (!read_int(sc, &d) || d < 0 || d > 127) {
                return false;
            }
            a->days = (uint8_t)d;
        } else if (strcmp(key, "date") == 0) {
            char v[11];
            if (!read_str(sc, v, sizeof(v))) {
                return false;
            }
            if (!parse_date_packed(v, &a->date_packed)) {
                return false;   /* out-of-range dates silently wrap in the
                                   16-bit pack — reject instead (§5 strict) */
            }
        } else if (strcmp(key, "hh") == 0) {
            long h;
            if (!read_int(sc, &h) || h < 0 || h > 23) {
                return false;
            }
            a->hh = (uint8_t)h;
            have_hh = true;
        } else if (strcmp(key, "mm") == 0) {
            long m;
            if (!read_int(sc, &m) || m < 0 || m > 59) {
                return false;
            }
            a->mm = (uint8_t)m;
            have_mm = true;
        } else if (strcmp(key, "label") == 0) {
            if (!read_str(sc, a->label, sizeof(a->label))) {
                return false;
            }
            have_label = true;
        } else if (strcmp(key, "enabled") == 0) {
            int b = read_bool(sc);
            if (b < 0) {
                return false;
            }
            a->enabled = b == 1;
        } else if (strcmp(key, "require_exit") == 0) {
            int b = read_bool(sc);
            if (b < 0) {
                return false;
            }
            a->require_exit = b == 1;
        } else {
            /* forward compat: skip unknown value (§5) — string-aware
             * (braces/brackets inside quoted strings must not corrupt
             * the depth count) and literal-aware (true/false/null). */
            if (!skip_value(sc)) {
                return false;   /* unknown non-literal garbage */
            }
        }
        if (eat(sc, ',')) {
            continue;
        }
        return eat(sc, '}') && have_hh && have_mm && have_label;
    }
}

/* ---- calendar bucket payload (§12) --------------------------------------- */

/* One event: {"id":"d:{uuid}"|"t:{uuid}","date":"YYYY-MM-DD","hh":H,
 * "mm":M,"title":"text","priority":u8}. Unknown fields are ignored
 * (§5). A malformed event fails the WHOLE bucket row (the same
 * row-level strictness as parse_alarm: a decrypted row is ingested
 * whole or dropped whole, so a partial bucket can never replace a
 * good earlier version of the same row id). */
static bool parse_cal_event(scan_t *sc, clock_cal_event_t *ev)
{
    memset(ev, 0, sizeof(*ev));
    if (!eat(sc, '{')) {
        return false;
    }
    if (eat(sc, '}')) {
        return false;   // empty object is not a valid event
    }
    bool have_id = false, have_date = false, have_hh = false,
         have_mm = false, have_title = false;
    while (1) {
        char key[24];
        if (!read_key(sc, key, sizeof(key))) {
            return false;
        }
        if (!eat(sc, ':')) {
            return false;
        }
        if (strcmp(key, "id") == 0) {
            if (!read_str(sc, ev->id, sizeof(ev->id))) {
                return false;
            }
            /* ownership prefix is immutable per §12: "d:" (DAVx5) or
             * "t:" (trudido); anything else is not a legal event id */
            if (strncmp(ev->id, "d:", 2) != 0 && strncmp(ev->id, "t:", 2) != 0) {
                return false;
            }
            have_id = true;
        } else if (strcmp(key, "date") == 0) {
            char v[11];
            if (!read_str(sc, v, sizeof(v))) {
                return false;
            }
            if (!parse_date_packed(v, &ev->date_packed)) {
                return false;
            }
            have_date = true;
        } else if (strcmp(key, "hh") == 0) {
            long h;
            if (!read_int(sc, &h) || h < 0 || h > 23) {
                return false;
            }
            ev->hh = (uint8_t)h;
            have_hh = true;
        } else if (strcmp(key, "mm") == 0) {
            long m;
            if (!read_int(sc, &m) || m < 0 || m > 59) {
                return false;
            }
            ev->mm = (uint8_t)m;
            have_mm = true;
        } else if (strcmp(key, "title") == 0) {
            if (!read_str(sc, ev->title, sizeof(ev->title))) {
                return false;
            }
            have_title = true;
        } else if (strcmp(key, "priority") == 0) {
            long p;
            if (!read_int(sc, &p) || p < 0 || p > 255) {
                return false;
            }
            ev->priority = (uint8_t)p;   /* 0 = highest (§12) */
        } else {
            if (!skip_value(sc)) {
                return false;
            }
        }
        if (eat(sc, ',')) {
            continue;
        }
        return eat(sc, '}') && have_id && have_date && have_hh &&
               have_mm && have_title;
    }
}

/* Bucket: {"events":[...]} — "events" is required; an empty array is
 * legal (a day with no events). Events past CLOCK_CAL_EVENTS_MAX are
 * logged and not cached: a legal writer never exceeds 16/day (§12 "a
 * writer over cap drops ITS OWN lowest-priority entries"), so this
 * only ever fires on a misbehaving writer. */
static bool parse_cal(scan_t *sc, clock_cal_bucket_t *bk)
{
    memset(bk, 0, sizeof(*bk));
    if (!eat(sc, '{')) {
        return false;
    }
    if (eat(sc, '}')) {
        return false;   // a bucket without fields is not a valid row
    }
    bool have_events = false;
    while (1) {
        char key[24];
        if (!read_key(sc, key, sizeof(key))) {
            return false;
        }
        if (!eat(sc, ':')) {
            return false;
        }
        if (strcmp(key, "events") == 0) {
            have_events = true;
            if (!eat(sc, '[')) {
                return false;
            }
            if (!eat(sc, ']')) {   /* not empty: walk the event objects */
                while (1) {
                    clock_cal_event_t ev;
                    if (!parse_cal_event(sc, &ev)) {
                        return false;
                    }
                    if (bk->count < CLOCK_CAL_EVENTS_MAX) {
                        bk->events[bk->count++] = ev;
                    } else {
                        ESP_LOGW(TAG, "cal bucket >%d events — extra dropped",
                                 CLOCK_CAL_EVENTS_MAX);
                    }
                    if (eat(sc, ',')) {
                        continue;
                    }
                    if (!eat(sc, ']')) {
                        return false;
                    }
                    break;
                }
            }
        } else {
            if (!skip_value(sc)) {
                return false;
            }
        }
        if (eat(sc, ',')) {
            continue;
        }
        return eat(sc, '}') && have_events;
    }
}

/* Bucket row id is "cal:{yyyymmdd}" (§12) — the row's own date IS the
 * bucket identity the cache merges by. Validate the full shape, not
 * just the prefix (a wrong-length id would corrupt bucket identity). */
static bool cal_bucket_id_ok(const char *id)
{
    if (strlen(id) != 12 || strncmp(id, "cal:", 4) != 0) {
        return false;
    }
    for (size_t i = 4; i < 12; i++) {
        if (id[i] < '0' || id[i] > '9') {
            return false;
        }
    }
    uint16_t packed;
    char v[11];
    snprintf(v, sizeof(v), "%.4s-%.2s-%.2s", id + 4, id + 8, id + 10);
    return parse_date_packed(v, &packed);
}

/* ---- todo payload (§13) -------------------------------------------------- */

/* {"text":"...","done":bool,"done_at":u32|null,"pri":u8}. Only "text"
 * is required — it is the one field that cannot be defaulted
 * meaningfully; done defaults false, done_at null->0, pri defaults 0
 * (0 is also a legal explicit value: "highest priority", §12/§13 use
 * the same 0=highest convention). */
static bool parse_todo(scan_t *sc, clock_todo_t *t)
{
    memset(t, 0, sizeof(*t));
    if (!eat(sc, '{')) {
        return false;
    }
    if (eat(sc, '}')) {
        return false;
    }
    bool have_text = false;
    while (1) {
        char key[24];
        if (!read_key(sc, key, sizeof(key))) {
            return false;
        }
        if (!eat(sc, ':')) {
            return false;
        }
        if (strcmp(key, "text") == 0) {
            if (!read_str(sc, t->text, sizeof(t->text))) {
                return false;
            }
            have_text = true;
        } else if (strcmp(key, "done") == 0) {
            int b = read_bool(sc);
            if (b < 0) {
                return false;
            }
            t->done = b == 1;
        } else if (strcmp(key, "done_at") == 0) {
            if (!read_null(sc)) {
                /* full u32 range (§13): read_u32 rejects negatives and
                 * values above 0xFFFFFFFF instead of saturating them
                 * down to 2e9 like read_int did (audit P2-1) */
                if (!read_u32(sc, &t->done_at)) {
                    return false;   /* §5: u32|null — malformed value */
                }
            }
        } else if (strcmp(key, "pri") == 0) {
            long p;
            if (!read_int(sc, &p) || p < 0 || p > 255) {
                return false;
            }
            t->pri = (uint8_t)p;
        } else {
            if (!skip_value(sc)) {
                return false;
            }
        }
        if (eat(sc, ',')) {
            continue;
        }
        return eat(sc, '}') && have_text;
    }
}

/* ---- ROWS_BATCH apply (P4 ingest; moved from bus_client.c) --------------- */

/* §9a R1 P4-side ver floor (v5.10, F1 — defense in depth: the engine
 * already floors envelopes in net_rows.c before anything reaches the
 * bus; this table is the apply path's own guard, so a stale row can
 * never replace newer cache even if the engine guard were bypassed).
 * The ROWS_BATCH header has carried each row's ver since v5.4 — this
 * is the "extend the apply path" the §9a amendment obliges. A row at
 * ver <= the ver already applied for its id is dropped, cache kept.
 * Cleared at every session marker (a new session re-establishes floors
 * from what it delivers). Table-full is an accept: the floor is
 * bookkeeping, never a reason to drop a fresh row. */
#define ROW_VER_MAX 128   /* §7 working set ~100 rows + margin */
static struct {
    char     id[65];
    uint32_t ver;
} s_rowver[ROW_VER_MAX];

static bool row_ver_admit(const char *id, uint32_t ver)
{
    for (int i = 0; i < ROW_VER_MAX; i++) {
        if (s_rowver[i].id[0] && strcmp(s_rowver[i].id, id) == 0) {
            if (ver <= s_rowver[i].ver) {
                ESP_LOGW(TAG, "row %s v%u dropped (§9a R1: ver <= applied %u)",
                         id, (unsigned)ver, (unsigned)s_rowver[i].ver);
                return false;
            }
            s_rowver[i].ver = ver;
            return true;
        }
    }
    for (int i = 0; i < ROW_VER_MAX; i++) {
        if (!s_rowver[i].id[0]) {
            strlcpy(s_rowver[i].id, id, sizeof(s_rowver[i].id));
            s_rowver[i].ver = ver;
            return true;
        }
    }
    return true;
}

static void row_ver_session_clear(void)
{
    memset(s_rowver, 0, sizeof(s_rowver));
}

/* Public wrapper: test/hygiene hook (the session marker calls this
 * internally; scripts/net_selftest also needs it when simulating a
 * fresh P4 mid-scenario, where no marker frame is on the wire). */
void row_json_floor_reset(void)
{
    row_ver_session_clear();
}

/* One pending chunked row (v5.7 chunked ROWS_BATCH, bus_proto.h):
 * a chunk at off==0 (re)starts the row; a chunk for a different id or
 * at a non-contiguous offset drops the PENDING row (incomplete —
 * dropped with a log, never spliced). The engine bursts one row's
 * chunks back-to-back over the CRC-checked UART, so a gap means a
 * corrupted stream, not a lost datagram. */
static struct {
    char     id[BUS_ROW_ID_MAX + 1];
    uint16_t blob_len;    /* total row blob length */
    uint16_t have;        /* contiguous bytes held so far */
    uint32_t ver;
    bool     active;
    uint8_t  buf[BUS_ROW_REASM_MAX];
} s_reasm;

static bool rows_chunk_apply(const uint8_t *body, uint16_t len)
{
    if (len < 2 + sizeof(bus_row_chunk_t)) {
        return false;
    }
    bus_row_chunk_t h;
    memcpy(&h, body + 2, sizeof(h));
    size_t off = 2 + sizeof(bus_row_chunk_t);
    /* id_len validated BEFORE any subtraction that could underflow */
    if (h.id_len < 1 || h.id_len > BUS_ROW_ID_MAX ||
        (size_t)len < off + h.id_len + 1) {
        return false;
    }
    size_t data_len = (size_t)len - off - h.id_len;
    if (data_len < 1) {
        return false;   /* unreachable (checked above); kept explicit */
    }
    /* a row that fits one plain frame must use the plain frame
     * (chunking is for oversized payloads only — efficiency law);
     * a total above the reassembly cap is refused before any copy */
    if (h.blob_len <= BUS_ROW_CHUNK_DATA_MAX ||
        h.blob_len > BUS_ROW_REASM_MAX ||
        (size_t)h.chunk_off + data_len > h.blob_len) {
        return false;
    }
    char id[BUS_ROW_ID_MAX + 1];
    memcpy(id, body + off, h.id_len);
    id[h.id_len] = 0;
    off += h.id_len;

    if (h.chunk_off != 0 &&
        (!s_reasm.active || strcmp(s_reasm.id, id) != 0 ||
         s_reasm.have != h.chunk_off)) {
        if (s_reasm.active) {
            ESP_LOGW(TAG, "rows: incomplete chunked row %s dropped (gap)",
                     s_reasm.id);
        }
        s_reasm.active = false;
        return false;
    }
    if (h.chunk_off == 0) {
        s_reasm.active = false;
        memset(&s_reasm, 0, sizeof(s_reasm));
        strcpy(s_reasm.id, id);
        s_reasm.id[sizeof(s_reasm.id) - 1] = 0;
        s_reasm.blob_len = h.blob_len;
        s_reasm.ver = h.ver;
        s_reasm.active = true;
    }
    memcpy(s_reasm.buf + h.chunk_off, body + off, data_len);
    s_reasm.have = (uint16_t)(h.chunk_off + data_len);
    if (s_reasm.have < s_reasm.blob_len) {
        return false;   /* waiting for the next chunk */
    }
    /* complete: §9a R1 floor, then exactly like a plain row from here */
    if (!row_ver_admit(s_reasm.id, s_reasm.ver)) {
        s_reasm.active = false;
        return false;
    }
    row_parse_blob(s_reasm.id, (const char *)s_reasm.buf, s_reasm.blob_len);
    s_reasm.active = false;
    return true;
}

bool rows_batch_apply(const uint8_t *body, uint16_t len)
{
    /* count u16 + count * (hdr + id + blob) — plaintext rows from the
     * engine (§18.3: the alarm engine reads a LOCAL PLAINTEXT cache).
     * v5.7: count with BUS_ROWS_CHUNK_FLAG set is ONE CHUNK of a
     * single oversized row (bus_proto.h) — reassembled. Returns true
     * iff at least one COMPLETE row was applied, so the caller
     * refreshes dependent UI once per row, not once per chunk.
     *
     * v5.8 session marker: a plain body of EXACTLY 2 bytes (count ==
     * 0) is the "sync session begins" signal the engine emits once per
     * COMPLETE manifest walk (after its §7 completeness gate). The
     * manifest IS the live set, so the P4's §12/§13 caches start the
     * session empty and re-populate from the rows that follow — a row
     * the server DELETEd (§9) is absent from the manifest and
     * therefore stops rendering (§7 live-set semantics; session-27
     * audit P0). Wire-compatible with older P4s: a count of 0 simply
     * applies no rows there. Any other count-0 body is not the
     * marker (hostile or truncated) and stays a no-op. */
    if (len < 2) {
        return false;
    }
    uint16_t count = body[0] | ((uint16_t)body[1] << 8);
    if (count & BUS_ROWS_CHUNK_FLAG) {
        return rows_chunk_apply(body, len);
    }
    if (count == 0) {
        if (len == 2) {
            row_ver_session_clear();
            clock_row_cache_session_begin();
            /* a reassembly left pending by the PREVIOUS session is
             * void: its remaining chunks never arrive (the engine
             * bursts one row's chunks back-to-back; a gap meant the
             * session ended). The row re-bursts from chunk 0 if it is
             * still live in the new manifest. */
            s_reasm.active = false;
        }
        return false;
    }
    bool applied = false;
    size_t off = 2;
    for (uint16_t i = 0; i < count && off + sizeof(bus_row_hdr_t) <= len; i++) {
        const bus_row_hdr_t *h = (const bus_row_hdr_t *)(body + off);
        off += sizeof(bus_row_hdr_t);
        if (h->id_len > BUS_ROW_ID_MAX || h->blob_len > 1024 ||
            off + h->id_len + h->blob_len > len) {
            break;
        }
        char id[BUS_ROW_ID_MAX + 1];
        memcpy(id, body + off, h->id_len);
        id[h->id_len] = 0;
        off += h->id_len;
        if (!row_ver_admit(id, h->ver)) {
            off += h->blob_len;   /* floor-rejected: skip, cache kept */
            continue;
        }
        row_parse_blob(id, (const char *)(body + off), h->blob_len);
        off += h->blob_len;
        applied = true;
    }
    return applied;
}

/* ---- entry ------------------------------------------------------------- */

void row_parse_blob(const char *id, const char *json, size_t len)
{
    scan_t sc = { .s = json, .n = len, .i = 0 };

    if (strncmp(id, "alm:", 4) == 0) {
        /* §11 id format is exactly "alm:{uuid4}" = 40 chars. A longer
         * id in this namespace is not a conformant alarm row (the old
         * code SILENTLY TRUNCATED it to 40, letting two distinct ids
         * alias onto one cache entry — F6: drop + log instead). */
        if (strlen(id) > 40) {
            ESP_LOGW(TAG, "alm id %s longer than §11's \"alm:{uuid4}\" — "
                     "dropped (no truncation)", id);
            return;
        }
        /* record the id as LIVE for the §9a R2 alarm sweep BEFORE the
         * parse: a malformed blob keeps the previous good cache entry
         * (T13 semantics), and that entry must survive the next
         * session's sweep — the row is live, only this delivery was
         * bad. */
        clock_row_cache_alarm_seen(id);
        clock_alarm_t a;
        if (!parse_alarm(&sc, &a)) {
            ESP_LOGW(TAG, "bad alm blob for %s", id);
            return;
        }
        memcpy(a.id, id, strlen(id));
        a.id[strlen(id)] = 0;
        /* merge into cache, replace-or-append by id */
        clock_alarm_t all[CLOCK_ALARM_MAX];
        size_t n = clock_row_cache_alarms(all, CLOCK_ALARM_MAX);
        bool found = false;
        for (size_t i = 0; i < n; i++) {
            if (strcmp(all[i].id, id) == 0) {
                char last[11];
                memcpy(last, all[i].last_fired_date, sizeof(last) - 1);
                last[sizeof(last) - 1] = 0;
                all[i] = a;                       // overwrite with fresh row
                memcpy(all[i].last_fired_date, last, sizeof(last) - 1);
                all[i].last_fired_date[sizeof(last) - 1] = 0;
                found = true;
                break;
            }
        }
        if (!found && n < CLOCK_ALARM_MAX) {
            all[n++] = a;
        }
        clock_row_cache_replace(all, n);
    } else if (strncmp(id, "cal:", 4) == 0) {
        if (!cal_bucket_id_ok(id)) {
            ESP_LOGW(TAG, "bad cal bucket id %s — row dropped", id);
            return;
        }
        /* ~1.7 KB struct: static like s_reasm, not stack — this runs
         * on the 4 KB bus rx task, and row_parse_blob's only producer
         * is rows_batch_apply on that one task (same single-consumer
         * contract as s_reasm above). */
        static clock_cal_bucket_t bk;
        if (!parse_cal(&sc, &bk)) {
            ESP_LOGW(TAG, "bad cal blob for %s", id);
            return;
        }
        memcpy(bk.id, id, strlen(id));   /* cal_bucket_id_ok proved 12 chars */
        bk.id[sizeof(bk.id) - 1] = 0;
        /* replace-or-append by row id (the alarm cache's per-row merge,
         * in place under the cache lock — clock_app.c) */
        clock_row_cache_cal_merge(&bk);
    } else if (strncmp(id, "todo:", 5) == 0) {
        /* §13 id format is exactly "todo:{uuid4}" = 41 chars — see the
         * alm branch: longer ids are dropped, never truncated (F6). */
        if (strlen(id) > 41) {
            ESP_LOGW(TAG, "todo id %s longer than §13's \"todo:{uuid4}\" — "
                     "dropped (no truncation)", id);
            return;
        }
        clock_todo_t t;
        if (!parse_todo(&sc, &t)) {
            ESP_LOGW(TAG, "bad todo blob for %s", id);
            return;
        }
        memcpy(t.id, id, strlen(id));
        t.id[strlen(id)] = 0;
        clock_row_cache_todo_merge(&t);
    } else {
        ESP_LOGD(TAG, "namespace not cached locally: %s", id);
    }
}
