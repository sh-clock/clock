/* freertos/queue.h — host visual-harness fake. The s30-ws merge
 * (250bd94) added #include <freertos/queue.h> to main/include/
 * alarm_engine.h (alarm_engine_event_queue), which this harness parses
 * (ui_clock_face.c includes the header) but never compiles or links —
 * the engine's real queue lives in the p4/stress harnesses. The handle
 * typedef lives in the fake FreeRTOS.h; only the include file itself
 * was missing, which broke the golden gate's build at f5993a3. */
#pragma once
#include <freertos/FreeRTOS.h>
