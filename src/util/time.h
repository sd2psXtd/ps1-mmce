/* SPDX-License-Identifier: MIT */
/**
 * @file time.h
 * @brief Polling timer-2 timebase and blocking delays for a freestanding PS1.
 * @note This shared state is single-owner and not interrupt-safe/reentrant.
 */
#ifndef PSX_UTIL_TIME_H
#define PSX_UTIL_TIME_H

#include <stdint.h>

/** @brief PS1 CPU clock in Hz. */
#define UTIL_CPU_HZ UINT32_C(33868800)
/** @brief Timer-2 clock in Hz when configured for CPU/8. */
#define UTIL_TIMER_HZ UINT32_C(4233600)

/**
 * @brief Take ownership of timer 2 and configure its free-running CPU/8 clock.
 * Resets the software accumulator; call before timing, delays, or SIO waits.
 * No other peripherals are touched.
 */
void util_time_init(void);
/**
 * @brief Sample the raw hardware counter, without updating the 32-bit extension.
 * @return Timer ticks modulo 65536; one tick is approximately 236 ns.
 */
uint16_t util_ticks(void);
/**
 * @brief Extend the hardware counter by accumulating unsigned 16-bit deltas.
 * @return Ticks accumulated since util_time_init(), modulo 2^32.
 * @pre Sample more often than one hardware wrap (approximately 15.48 ms).
 * @note Missed wraps cannot be recovered. Use unsigned subtraction for elapsed
 * intervals across the 32-bit wrap; this is not an interrupt-maintained clock.
 */
uint32_t util_ticks32(void);
/**
 * @brief Busy-wait for at least the requested timer-based microsecond interval.
 * @param microseconds Duration; zero returns immediately. Full uint32_t range is supported.
 * @note Splits long waits into bounded chunks and updates util_ticks32().
 */
void util_delay_us(uint32_t microseconds);
/**
 * @brief Busy-wait in one-millisecond chunks, maintaining the tick extension.
 * @param milliseconds Duration; zero returns immediately. Full uint32_t range is supported.
 */
void util_delay_ms(uint32_t milliseconds);

#endif
