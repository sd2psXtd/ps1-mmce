/* SPDX-License-Identifier: MIT */
/**
 * @file time.c
 * @brief Timer-2 sampling and bounded delay implementation.
 */
#include "time.h"

#ifndef REG16
#define REG16(a) (*(volatile uint16_t *)(uintptr_t)(a))
#endif

#define TIMER_COUNT REG16(0xbf801120)
#define TIMER_MODE REG16(0xbf801124)

static uint16_t ticks_last;
static uint32_t ticks_elapsed;

void util_time_init(void) {
    TIMER_MODE = 0x0200; /* Free-running timer 2, CPU/8, no interrupts. */
    ticks_last = TIMER_COUNT;
    ticks_elapsed = 0;
}

uint16_t util_ticks(void) {
    return TIMER_COUNT;
}

uint32_t util_ticks32(void) {
    uint16_t now;

    now = TIMER_COUNT;
    ticks_elapsed += (uint16_t)(now - ticks_last);
    ticks_last = now;
    return ticks_elapsed;
}

static void __attribute__((noinline)) delay_ticks(uint32_t ticks) {
    uint16_t start;

    (void)util_ticks32();
    start = TIMER_COUNT;
    while ((uint16_t)(TIMER_COUNT - start) < ticks) {
    }
    (void)util_ticks32();
}

void __attribute__((noinline)) util_delay_us(uint32_t microseconds) {
    while (microseconds >= 1000U) {
        delay_ticks(4234U);
        microseconds -= 1000U;
    }
    if (microseconds != 0U) {
        /* ceil(us * 4.2336), exact CPU/8 clock; remainder < 1000 us. */
        delay_ticks((microseconds * 2646U + 624U) / 625U);
    }
}

void util_delay_ms(uint32_t milliseconds) {
    while (milliseconds != 0U) {
        delay_ticks(4234U);
        --milliseconds;
    }
}
