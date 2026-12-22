#pragma once
#include <stdint.h>
#include <stddef.h>
/* esp_timer shim for the p4_selftest (the ws selftest's alarm/bus
 * personalities read the monotonic clock, e.g. bus_client.c's
 * engine-alive stamp). Virtual-time note: implemented in
 * p4_selftest.c on REAL CLOCK_MONOTONIC — it only feeds
 * bus_client_engine_alive(), which no p4_selftest assertion reads. */
int64_t esp_timer_get_time(void);
