#pragma once

// Host stand-in for ESP-IDF's esp_timer.h: the test owns the clock
#include <stdint.h>

extern int64_t stub_time_us;

static inline int64_t esp_timer_get_time(void)
{
    return stub_time_us;
}
