#ifndef PSX_SIO_TRANSPORT_H
#define PSX_SIO_TRANSPORT_H

#include <stdint.h>

/**
 * @file
 * @brief Borrowed SIO bus interface for Card and MMCE protocol clients.
 * @note All calls are synchronous and require exclusive bus ownership. Required
 * callbacks are select, xfer and deselect. Selection restores standard framing
 * and rate; every successful selection must eventually be deselected.
 */
typedef enum {
    SIO_BLOCK_ACK_EACH = 0, /**< Check every payload byte's ACK. */
    SIO_BLOCK_ACK_LAST, /**< Built-in bus: RX-paced two-byte pipeline, with block-end ACK settling/release. */
    SIO_BLOCK_ACK_NONE /**< Serial RX without ACK IRQ waits; settle/release ACK at block end. */
} sio_block_ack_t;

/** @brief Transport callbacks; optional callbacks may be NULL. */
typedef struct mc_link {
    void *ctx; /**< Borrowed callback context. */
    int (*select)(void *ctx, unsigned slot); /**< Select connector 0/1; zero succeeds. */
    int (*xfer)(void *ctx, uint8_t tx, uint8_t *rx, int ack); /**< Exchange one byte; negative SIO error on failure. */
    void (*deselect)(void *ctx); /**< Release select, including after failed transfers. */
    void (*wait_us)(void *ctx, uint32_t microseconds); /**< Optional delay for polling. */
    int (*set_baud)(void *ctx, uint16_t reload); /**< Optional idle-bus reload change. */
    uint16_t (*ticks)(void *ctx); /**< Optional wrapping CPU/8 tick sample. */
    uint32_t (*ticks32)(void *ctx); /**< Optional extended CPU/8 tick sample. */
    int (*receive_block)(void *ctx, uint8_t *data, uint32_t length, sio_block_ack_t ack);
    /**< Optional zero-clocked receive; NULL uses per-byte exchanges. On failure,
     * the buffer may contain a prefix. The caller must recover the transaction. */
    void (*mark_block_ack)(void *ctx); /**< Optional profiling hook for availability ACK. */
} sio_bus_t;

/** @brief Legacy transport spelling, compatible with existing MCTest clients. */
typedef sio_bus_t mc_link_t;
typedef sio_block_ack_t mc_link_block_ack_t;
#define MC_LINK_BLOCK_ACK_EACH SIO_BLOCK_ACK_EACH
#define MC_LINK_BLOCK_ACK_LAST SIO_BLOCK_ACK_LAST
#define MC_LINK_BLOCK_ACK_NONE SIO_BLOCK_ACK_NONE

/**
 * @brief Obtain the built-in SIO0 transport; no initialization is performed.
 * @return Static, borrowed bus that delegates to SIO and Util.
 * @pre Call util_time_init() and sio_init() before using its callbacks.
 * @note Includes the shared, uninstrumented receive engine: EACH waits for RX
 * and ACK per byte; NONE waits for RX per byte; LAST starts the next byte only
 * after the preceding RX is ready and overlaps RX consumption with that shift.
 * LAST and NONE retain an 8 us block-end settle followed by a continuously
 * released ACK window of at least 3 us. All hardware waits are bounded.
 * @note LAST does not count individual ACK IRQ pulses. Custom transports may
 * implement LAST serially with a final-byte ACK check. Metadata/terminal ACK
 * rules remain the protocol client's responsibility.
 */
const sio_bus_t *sio_bus_default(void);

#endif
/* SPDX-License-Identifier: MIT */
