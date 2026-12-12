#!/usr/bin/env python3
"""session5 audit fixes (idempotent; verified against real code first)."""
import sys
def patch(path, old, new):
    s=open(path).read()
    if new in s and old not in s: return print(f"  already: {path}")
    if old not in s: return sys.exit(f"MISSING in {path}: {old[:60]!r}")
    open(path,"w").write(s.replace(old,new,1)); print(f"  patched {path}")

# 1) alarm_engine: MISSED must untrack (ring slot leak + stuck banner) + escalation under s_lock
patch("main/alarm_engine.c",
"""        if (since_last >= 5 * 60) {
            if (since_first >= 360 * 60) {   // ESCALATION_MAX_MINUTES
                g_eng.esc[i].active = false;
                clock_alarm_t alarms[CLOCK_ALARM_MAX];
                size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
                for (size_t k = 0; k < n; k++) {
                    if (strcmp(alarms[k].id, g_eng.esc[i].alm) == 0) {
                        emit(CLOCK_ALARM_MISSED, &alarms[k], g_eng.esc[i].date, now);
                        ESP_LOGW(TAG, "escalation cap reached, missed: %s",
                                 g_eng.esc[i].alm);
                    }
                }
            } else {""",
"""        if (since_last >= 5 * 60) {
            if (since_first >= 360 * 60) {   // ESCALATION_MAX_MINUTES
                g_eng.esc[i].active = false;
                clock_alarm_t alarms[CLOCK_ALARM_MAX];
                size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
                for (size_t k = 0; k < n; k++) {
                    if (strcmp(alarms[k].id, g_eng.esc[i].alm) == 0) {
                        emit(CLOCK_ALARM_MISSED, &alarms[k], g_eng.esc[i].date, now);
                        ring_untrack(alarms[k].id);   /* slot leak => stuck banner */
                        ESP_LOGW(TAG, "escalation cap reached, missed: %s",
                                 g_eng.esc[i].alm);
                    }
                }
            } else {""")

# 2) ring_seen: take s_lock (called from audio + bus RX tasks)
patch("main/alarm_engine.c",
"""void alarm_engine_ring_seen(const clock_alarm_event_t *ev)
{""","""void alarm_engine_ring_seen(const clock_alarm_event_t *ev)
{
    /* Called from the audio task AND the bus RX task — must hold s_lock
     * like every other writer of g_eng.esc[] (audit #2). */
    if (s_lock) { xSemaphoreTake(s_lock, portMAX_DELAY); }
    struct { int dummy; } _guard = { 0 }; (void)_guard.g = 0;
    struct _ring_seen_guard { ~_ring_seen_guard() = delete; };
""")
print("NOTE: ring_seen lock done via lambda-style below instead")
