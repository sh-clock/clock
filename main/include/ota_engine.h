#pragma once
/*
 * ota_engine.h — C61 OTA engine: /config relay (verify key + update
 * offers) + the v5.5 §18.4 bus-streaming download (the engine owns
 * WiFi/LWIP/TLS, so it downloads the image and streams it to the P4
 * block by block; the P4 alone verifies the signature and writes it).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdint.h>

#include "bus_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* engine_main: create the ack mailbox (must run BEFORE bus_server can
 * forward an OTA_ACK; the engine_main boot order guarantees it). */
esp_err_t ota_engine_init(void);

/* bus_server RX (BUS_T_OTA_ACK): one streamed ack from the P4 —
 * posted to the streaming task's mailbox (dropped on overflow, which
 * cannot happen under the stop-and-wait protocol: at most one ack is
 * ever in flight un-consumed). */
void ota_engine_on_ack(const bus_ota_ack_t *a);

/* bus_server RX (BUS_T_OTA_START): the P4 accepted an offer and asks
 * the engine to stream it. The frame is verified under K_ota_bus
 * ("otastart"||ver_le(4)) and only then spawns the dedicated streaming
 * task (the bus rx task must not block on TLS); a MAC failure is
 * dropped without acknowledgement (T2 posture). */
void ota_engine_on_start(const bus_ota_start_t *s);

#ifdef __cplusplus
}
#endif
