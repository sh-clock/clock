/* freertos/queue.h — host_harness host fake.
 *
 * s31 drift fix: session-30 (250bd94) added `#include <freertos/queue.h>`
 * to main/include/alarm_engine.h:12 (the phone-presence queue), and the
 * ws_selftest + stress_s20 fake trees got queue.h shims — host_harness
 * did not, so the golden gate (and the CI host-test job running
 * `make -C scripts/host_harness verify-snapshots`) stopped BUILDING at
 * that commit: alarm_engine.h is included transitively by ui_visual_
 * harness.c / ui_model_fake.c / sensors_sim.c.
 *
 * No API is added: nothing in this harness's compiled sources (ui_*.c,
 * status_*.c, sensors_sim.c, the model fake, the driver) calls any queue
 * function — fake FreeRTOS.h:12-13 already provides QueueHandle_t and
 * the xQueueReceive stub those sources were compiled against. This
 * header exists purely so alarm_engine.h's include resolves; the
 * rendered PPMs must stay byte-identical (golden gate re-run proves it).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include "FreeRTOS.h"
