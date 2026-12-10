/* SPDX-License-Identifier: MIT */
/**
 * @file transport.h
 * @brief Borrowed SIO bus interface used by the Card and MMCE clients.
 *
 * A bus is a table of callbacks. sio_bus_default() returns the built-in
 * SIO0 bus; tests and tracing tools can pass their own. All calls are
 * synchronous and require exclusive ownership of the bus.
 *
 * Every select() restores the standard framing and rate (reload 0x88).
 * Every successful select() must be followed by deselect(), also after a
 * failed transfer.
 */
#ifndef PSX_SIO_TRANSPORT_H
#define PSX_SIO_TRANSPORT_H

#include <stdint.h>

/** @brief How sio_bus_t::receive_block checks the device's per-byte ACK. */
typedef enum {
    /** Wait for the ACK of every byte before clocking the next one. */
    SIO_BLOCK_ACK_EACH = 0,
    /** Two-byte pipeline: the next byte is clocked as soon as the previous
     *  reply arrives. Individual ACKs are not checked; instead the block ends
     *  with an 8 us settle and an ACK-released window of at least 3 us. */
    SIO_BLOCK_ACK_LAST = 1,
} sio_block_ack_t;

/** @brief SIO bus callbacks. Optional callbacks may be NULL. */
typedef struct sio_bus {
    /** Borrowed context passed to every callback. */
    void *ctx;
    /** Select connector 0 or 1. Returns 0 on success. Required. */
    int (*select)(void *ctx, unsigned slot);
    /** Exchange one byte. ack: wait for the device ACK after it. Returns 0
     *  or a negative SIO error (-1 TX, -2 RX, -3 ACK timeout). Required. */
    int (*xfer)(void *ctx, uint8_t tx, uint8_t *rx, int ack);
    /** Release the selection. Required. */
    void (*deselect)(void *ctx);
    /** Busy-wait. Optional; used for poll cadence and settle times. */
    void (*wait_us)(void *ctx, uint32_t microseconds);
    /** Change the reload while selected. Optional; needed for fast rates. */
    int (*set_baud)(void *ctx, uint16_t reload);
    /** Wrapping 16-bit CPU/8 tick counter. Optional; used for timing. */
    uint16_t (*ticks)(void *ctx);
    /** Extended 32-bit CPU/8 tick counter. Optional. */
    uint32_t (*ticks32)(void *ctx);
    /** Receive length bytes by clocking zeros. Optional; without it the
     *  clients fall back to xfer() per byte. On failure data may hold a
     *  prefix and the caller must recover the transaction. */
    int (*receive_block)(void *ctx, uint8_t *data, uint32_t length, sio_block_ack_t ack);
} sio_bus_t;

/**
 * @brief Return the built-in SIO0 bus.
 * @pre util_time_init() and sio_init() were called.
 * @note All hardware waits are bounded (about 10 ms per status wait).
 */
const sio_bus_t *sio_bus_default(void);

#endif
