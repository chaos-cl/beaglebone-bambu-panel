#ifndef TICKS_H
#define TICKS_H
/* Monotonic millisecond tick, used by LVGL (LV_TICK_CUSTOM) and the app. */
#include <stdint.h>
#include <time.h>

static inline uint32_t bp_tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

#endif
