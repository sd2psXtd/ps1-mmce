/* SPDX-License-Identifier: MIT */
/**
 * @file sio.h
 * @brief Polling SIO0 access for PS1 controllers and memory cards.
 *
 * Raw register accessors never wait. Transaction helpers require timer 2 at
 * CPU/8 (util_time_init()) and exclusive ownership of SIO0. They do not manage
 * CPU interrupts, DMA, or BIOS drivers and are not reentrant.
 *
 * @note Configure -> select -> set optional rate -> transfer -> deselect.
 * Every selection restores the standard mode/rate and resets the FIFO.
 * If managing CPU I_STAT bit 7, clear it before writing CTRL ACKNOWLEDGE.
 */
#ifndef PSX_SIO_H
#define PSX_SIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief Register masks and polling limits; combine masks within one register. */
enum {
    SIO_STAT_TX_READY = 0x0001,
    SIO_STAT_RX_READY = 0x0002,
    SIO_STAT_TX_IDLE = 0x0004,
    SIO_STAT_PARITY_ERROR = 0x0008,
    SIO_STAT_ACK_LOW = 0x0080,
    SIO_STAT_ACK_IRQ = 0x0200,
    SIO_CTRL_TX_ENABLE = 0x0001,
    SIO_CTRL_SELECT = 0x0002,
    SIO_CTRL_RX_FORCE = 0x0004,
    SIO_CTRL_ACKNOWLEDGE = 0x0010,
    SIO_CTRL_RESET = 0x0040,
    SIO_CTRL_RX_THRESHOLD_1 = 0x0000,
    SIO_CTRL_RX_THRESHOLD_2 = 0x0100,
    SIO_CTRL_RX_THRESHOLD_4 = 0x0200,
    SIO_CTRL_RX_THRESHOLD_8 = 0x0300,
    SIO_CTRL_TX_IRQ = 0x0400,
    SIO_CTRL_RX_IRQ = 0x0800,
    SIO_CTRL_ACK_IRQ = 0x1000,
    SIO_CTRL_PORT2 = 0x2000,
    SIO_MODE_FACTOR_1 = 0x0001,
    SIO_MODE_FACTOR_16 = 0x0002,
    SIO_MODE_FACTOR_64 = 0x0003,
    SIO_MODE_5_BITS = 0x0000,
    SIO_MODE_6_BITS = 0x0004,
    SIO_MODE_7_BITS = 0x0008,
    SIO_MODE_8_BITS = 0x000c,
    SIO_MODE_PARITY_ENABLE = 0x0010,
    SIO_MODE_PARITY_EVEN = 0x0020,
    SIO_MODE_CLOCK_IDLE_LOW = 0x0100,
    SIO_MODE_STANDARD = SIO_MODE_FACTOR_1 | SIO_MODE_8_BITS,
    SIO_READY_SPINS = 64, /**< Fast polls before consulting timer 2. */
    SIO_TIMEOUT_TICKS = 42340 /**< Per-status wait budget, approximately 10 ms. */
};

/** @brief Named BAUD reloads, assuming SIO_MODE_STANDARD; smaller is faster. */
typedef enum {
    SIO_RATE_STANDARD = 0x88, /**< Approximately 249 kbit/s. */
    SIO_RATE_2X = 0x44, /**< Approximately 498 kbit/s. */
    SIO_RATE_4X = 0x22, /**< Approximately 996 kbit/s. */
    SIO_RATE_MMCE_FAST = 0x0c /**< Approximately 2.8224 Mbit/s; device-dependent. */
} sio_rate_t;

/** @brief Transfer result; a timeout does not imply the device saw no byte. */
typedef enum {
    SIO_OK = 0, /**< Requested exchange and ACK policy completed. */
    SIO_TX_TIMEOUT = -1, /**< Transmit register did not become ready. */
    SIO_RX_TIMEOUT = -2, /**< Reply did not become available. */
    SIO_ACK_TIMEOUT = -3, /**< ACK assertion or release did not complete. */
    SIO_INVALID = -4, /**< Invalid port, pointer, or ACK policy. */
    SIO_PARITY_ERROR = -5 /**< Hardware reported a reply parity error. */
} sio_result_t;

/** @brief Peripheral ACK policy for buffer transfers, including terminal bytes. */
typedef enum {
    SIO_ACK_NONE, /**< Do not wait for a new ACK after any byte. */
    SIO_ACK_EACH, /**< Wait for ACK assertion and release after every byte. */
    SIO_ACK_EXCEPT_LAST /**< As above, except the final byte needs no ACK. */
} sio_ack_t;

/** @brief Pop one byte from DATA; caller must first check RX_READY. */
uint8_t sio_data_read(void);
/** @brief Write one DATA byte; caller must first check TX_READY. */
void sio_data_write(uint8_t value);
/** @brief Sample the 32-bit STAT register without waiting or acknowledging it. */
uint32_t sio_status_read(void);
/** @brief Read the 16-bit MODE register. */
uint16_t sio_mode_read(void);
/** @brief Write raw MODE bits; change framing only while the bus is idle. */
void sio_mode_write(uint16_t value);
/** @brief Read the 16-bit CTRL register. */
uint16_t sio_control_read(void);
/** @brief Write raw CTRL bits, including select, reset, and IRQ acknowledgement. */
void sio_control_write(uint16_t value);
/** @brief Read the 16-bit BAUD reload register. */
uint16_t sio_reload_read(void);
/** @brief Write a full-width BAUD reload; caller must ensure an idle bus. */
void sio_reload_write(uint16_t value);
/** @brief Apply a named BAUD reload without changing MODE or selecting a port. */
void sio_set_rate(sio_rate_t rate);
/** @brief Zero-extend a raw byte into BAUD; no validation or waiting is done. */
void sio_set_reload(uint8_t reload);
/**
 * @brief Calculate SIO0 clock rate from MODE and BAUD, without hardware access.
 * @param mode Raw MODE value; factor codes 0 and 1 both mean x1 on SIO0.
 * @param reload Raw BAUD value.
 * @return Bits/s: CPU Hz / max((reload * factor) rounded down to even, 1).
 */
uint32_t sio_bit_rate(uint16_t mode, uint16_t reload);

/**
 * @brief Wait until (STAT & mask) equals wanted, using fast then timed polling.
 * @param mask Status bits to inspect.
 * @param wanted Expected masked value; use zero to wait for bits to clear.
 * @return true on match, false after SIO_TIMEOUT_TICKS of timed polling.
 * @pre Timer 2 is initialized at CPU/8.
 */
bool sio_wait_status(uint32_t mask, uint32_t wanted);
/** @brief Reset SIO0, write MODE/BAUD, then leave CTRL disabled/deselected. */
void sio_configure(uint16_t mode, uint16_t reload);
/** @brief Configure standard 8-bit framing/rate; does not initialize timer 2. */
void sio_init(void);
/**
 * @brief Start a transaction with fresh FIFO and standard mode/rate.
 * @param port Zero-based connector: 0 or 1.
 * @return SIO_OK, or SIO_INVALID without hardware changes for another port.
 * @note Allows 100 us deselected settling and 30 us after asserting select.
 */
int sio_select_port(uint8_t port);
/** @brief Disable CTRL/release select, then allow 100 us of settling time. */
void sio_deselect_port(void);
/**
 * @brief Clock one byte and consume its reply on an already-selected port.
 * @param tx Byte to transmit.
 * @param[out] rx Required reply pointer; initially set to 0xff.
 * @param ack Whether to wait for the new peripheral ACK and its release.
 * @return A sio_result_t; rx may contain a reply even when ACK/parity fails.
 * @note Waits for previous ACK release and clears the latch before sending.
 * No retry or deselection is performed on failure.
 */
int sio_exchange_byte(uint8_t tx, uint8_t *rx, bool ack);
/** @brief Clock zero and store a reply; value is required. @see sio_exchange_byte */
int sio_read_byte(uint8_t *value, bool ack);
/** @brief Send a byte and discard its reply. @see sio_exchange_byte */
int sio_write_byte(uint8_t value, bool ack);

/**
 * @brief Exchange a buffer sequentially, stopping at the first error.
 * @param tx Source of length bytes, or NULL to clock zeros.
 * @param[out] rx Destination of length bytes, or NULL to discard replies.
 * @param length Number of bytes; zero is a no-op with a valid ACK policy.
 * @param ack Peripheral ACK policy (sio_ack_t).
 * @param[out] completed Optional count of fully successful exchanges; starts at 0.
 * @return SIO_OK or the first sio_result_t error; never retries.
 * @note Exact in-place tx == rx is supported; other overlap is not supported.
 * A byte whose ACK/parity fails is not counted or copied to rx, even if it
 * reached the device. Caller owns select/deselect, including failure cleanup.
 */
int sio_exchange(const uint8_t *tx, uint8_t *rx, size_t length,
                 sio_ack_t ack, size_t *completed);
/**
 * @brief Read length bytes by clocking zeros; data is required for nonzero length.
 * @return A sio_result_t; completed follows sio_exchange().
 * @see sio_exchange
 */
int sio_read(uint8_t *data, size_t length, sio_ack_t ack, size_t *completed);
/**
 * @brief Write length bytes and discard replies; data is required if length > 0.
 * @return A sio_result_t; completed follows sio_exchange().
 * @see sio_exchange
 */
int sio_write(const uint8_t *data, size_t length, sio_ack_t ack, size_t *completed);

#endif
