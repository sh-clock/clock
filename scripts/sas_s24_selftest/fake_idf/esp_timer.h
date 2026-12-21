#pragma once
#include <stdint.h>
/* controllable virtual clock: only vTaskDelay/advance_ms move it. */
int64_t esp_timer_get_time(void);
void fake_ms_advance(uint64_t ms);
uint64_t fake_ms_now(void);
