#pragma once
#include <stdint.h>
#include <stddef.h>
#include <time.h>
/* esp_timer shim — real monotonic microseconds */
static inline int64_t esp_timer_get_time(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}
