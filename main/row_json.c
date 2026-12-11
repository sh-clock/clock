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
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <esp_log.h>

#include "clock_model.h"
#include "clock_app.h"
#include "row_json.h"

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
            int y, m, dd;
            if (sscanf(v, "%4d-%2d-%2d", &y, &m, &dd) != 3 ||
                y < 2000 || y > 2127 || m < 1 || m > 12 || dd < 1 || dd > 31) {
                return false;   /* out-of-range dates silently wrap in the
                                   16-bit pack — reject instead (§5 strict) */
            }
            a->date_packed = (uint16_t)(((y - 2000) << 9) | (m << 5) | dd);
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
            skip_ws(sc);
            if (eat(sc, '"')) {
                char skip[64];
                read_str(sc, skip, sizeof(skip));
            } else if (eat(sc, '{') || eat(sc, '[')) {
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
            } else if (match_lit(sc, "true") || match_lit(sc, "false")) {
                /* booleans consumed */
            } else if (match_lit(sc, "null")) {
                /* null consumed */
            } else {
                long v;
                if (!read_int(sc, &v)) {
                    return false;   /* unknown non-literal garbage */
                }
            }
        }
        if (eat(sc, ',')) {
            continue;
        }
        return eat(sc, '}') && have_hh && have_mm && have_label;
    }
}

/* ---- entry ------------------------------------------------------------- */

void row_parse_blob(const char *id, const char *json, size_t len)
{
    scan_t sc = { .s = json, .n = len, .i = 0 };

    if (strncmp(id, "alm:", 4) == 0) {
        clock_alarm_t a;
        if (!parse_alarm(&sc, &a)) {
            ESP_LOGW(TAG, "bad alm blob for %s", id);
            return;
        }
        size_t idn = strlen(id);
        if (idn >= sizeof(a.id)) {
            idn = sizeof(a.id) - 1;
        }
        memcpy(a.id, id, idn);
        a.id[idn] = 0;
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
    } else {
        ESP_LOGD(TAG, "namespace not cached locally: %s", id);
    }
}
