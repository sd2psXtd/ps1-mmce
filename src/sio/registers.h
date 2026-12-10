/* SPDX-License-Identifier: MIT */
/**
 * @file registers.h
 * @brief Private SIO0 MMIO backend at uncached address 0xbf801040.
 * @note Tests may define REG8/REG16/REG32 as a set and override DATA/CTRL
 * accessors before inclusion. These macros perform no readiness checks.
 * DATA uses byte access for hardware/emulator compatibility; MODE/CTRL/BAUD
 * use halfwords and STAT uses a word. Public callers should use sio.h.
 */
#ifndef PSX_SIO_REGISTERS_H
#define PSX_SIO_REGISTERS_H

#include <stdint.h>

#ifndef REG8
/** @brief Volatile byte lvalue at address a. */
#define REG8(a) (*(volatile uint8_t *)(uintptr_t)(a))
/** @brief Volatile halfword lvalue at address a. */
#define REG16(a) (*(volatile uint16_t *)(uintptr_t)(a))
/** @brief Volatile word lvalue at address a. */
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))
#endif
/** @brief Transmit/receive DATA register; reads consume FIFO bytes. */
#define JOY_DATA REG8(0xbf801040)
/** @brief Read-only readiness, error, ACK-level, and IRQ status. */
#define JOY_STAT REG32(0xbf801044)
/** @brief Clock prescaler, character width, parity, and polarity. */
#define JOY_MODE REG16(0xbf801048)
/** @brief Enables, connector selection, reset, and interrupt control. */
#define JOY_CTRL REG16(0xbf80104a)
/** @brief Clock reload value, interpreted with MODE's prescaler. */
#define JOY_BAUD REG16(0xbf80104e)
#ifndef JOY_DATA_READ
/** @brief Overridable receive-byte operation. */
#define JOY_DATA_READ() (JOY_DATA)
#endif
#ifndef JOY_DATA_WRITE
/** @brief Overridable transmit-byte operation. */
#define JOY_DATA_WRITE(value) (JOY_DATA = (value))
#endif
#ifndef JOY_CTRL_WRITE
/** @brief Overridable control-register write. */
#define JOY_CTRL_WRITE(value) (JOY_CTRL = (value))
#endif

#endif
