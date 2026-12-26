/* SPDX-License-Identifier: MIT */
/**
 * @file transport.c
 * @brief The built-in SIO0 bus returned by sio_bus_default().
 */
#include "transport.h"
#include "sio.h"
#include "util/time.h"

enum {
    /** 3 us in CPU/8 ticks, rounded up. */
    ACK_QUIET_TICKS = 13,
};

/** CTRL value of the current selection, kept so the hot loops need not read it. */
static uint16_t control;

/** Slow path of wait_status(): poll with the timer-based timeout. */
static int __attribute__((noinline)) wait_status_timed(uint32_t mask, uint32_t wanted,
                                                       uint32_t *observed) {
    uint16_t start = util_ticks();
    uint32_t status = sio_status_read();

    while ((status & mask) != wanted) {
        if ((uint16_t)(util_ticks() - start) >= SIO_TIMEOUT_TICKS)
            return 0;
        status = sio_status_read();
    }
    if (observed)
        *observed = status;
    return 1;
}

/**
 * Wait until (STAT & mask) == wanted. A short spin first: at fast rates a
 * byte completes within a few polls, so the timer is rarely needed.
 * @param[out] observed Optional; the matching STAT value.
 * @return 1 on match, 0 on timeout.
 */
static inline int __attribute__((always_inline)) wait_status(uint32_t mask, uint32_t wanted,
                                                             uint32_t *observed) {
    for (unsigned i = 0; i < SIO_READY_SPINS; ++i) {
        uint32_t status = sio_status_read();
        if ((status & mask) == wanted) {
            if (observed)
                *observed = status;
            return 1;
        }
    }
    return wait_status_timed(mask, wanted, observed);
}

/**
 * Wait for /ACK to stay released for ACK_QUIET_TICKS. A single high sample
 * after a fixed delay can precede a late ACK pulse.
 */
static int wait_ack_quiet(void) {
    uint16_t started = util_ticks();
    uint16_t released = started;
    uint16_t now;
    int ready = 0;

    do {
        uint32_t status = sio_status_read();
        now = util_ticks();
        if (status & SIO_STAT_ACK_LOW)
            released = now;
        else
            ready = (uint16_t)(now - released) >= ACK_QUIET_TICKS;
    } while (!ready && (uint16_t)(now - started) < SIO_TIMEOUT_TICKS);
    return ready;
}

static int bus_select(void *ctx, unsigned slot) {
    (void)ctx;
    control = (uint16_t)(SIO_CTRL_TX_ENABLE | SIO_CTRL_SELECT | SIO_CTRL_ACK_IRQ |
                         (slot == 1U ? SIO_CTRL_PORT2 : 0U));
    return slot < 2U ? sio_select_port((uint8_t)slot) : SIO_INVALID;
}

static void bus_deselect(void *ctx) {
    (void)ctx;
    sio_deselect_port();
}

static int bus_xfer(void *ctx, uint8_t tx, uint8_t *rx, int ack) {
    (void)ctx;
    if (!rx)
        return SIO_INVALID;
    (void)util_ticks32();
    *rx = 0xff;
    /* The ACK IRQ latch is set even while CPU interrupts are masked. */
    if (!wait_status(SIO_STAT_ACK_LOW, 0, 0))
        return SIO_ACK_TIMEOUT;
    sio_control_write(control | SIO_CTRL_ACKNOWLEDGE);
    if (!wait_status(SIO_STAT_TX_READY, SIO_STAT_TX_READY, 0))
        return SIO_TX_TIMEOUT;
    sio_data_write(tx);
    if (!wait_status(SIO_STAT_RX_READY, SIO_STAT_RX_READY, 0))
        return SIO_RX_TIMEOUT;
    *rx = sio_data_read();
    if (sio_status_read() & SIO_STAT_PARITY_ERROR)
        return SIO_PARITY_ERROR;
    if (ack && (!wait_status(SIO_STAT_ACK_IRQ, SIO_STAT_ACK_IRQ, 0) ||
                !wait_status(SIO_STAT_ACK_LOW, 0, 0)))
        return SIO_ACK_TIMEOUT;
    /* Standard-rate card and controller traffic keeps a conservative guard.
       Faster transfers already waited for the ACK release above. */
    if (sio_reload_read() == SIO_RATE_STANDARD)
        util_delay_us(3);
    (void)util_ticks32();
    return SIO_OK;
}

/**
 * Two-byte pipeline. The next byte is queued only after a reply is ready:
 * TX_READY describes the local holding register, not the device, and
 * queuing earlier could start a byte right at the end of the previous one.
 * A deeper window caused malformed frames on hardware.
 */
static int receive_pipelined(uint8_t *data, uint32_t length) {
    uint32_t completed = 0;
    uint32_t submitted = 0;
    uint32_t status;

    sio_control_write(control | SIO_CTRL_ACKNOWLEDGE);
    if (!wait_status(SIO_STAT_TX_READY, SIO_STAT_TX_READY, 0))
        return SIO_TX_TIMEOUT;
    sio_data_write(0);
    ++submitted;
    while (completed < length) {
        if (!wait_status(SIO_STAT_RX_READY, SIO_STAT_RX_READY, &status))
            return SIO_RX_TIMEOUT;
        /* Queue the next byte before draining RX when TX is free, so the
           bookkeeping overlaps the next shift. */
        if (submitted < length && (status & SIO_STAT_TX_READY)) {
            sio_data_write(0);
            ++submitted;
        }
        data[completed++] = sio_data_read();
        /* TX was busy: RX is drained first, so a ready reply is never held
           through a timeout. */
        if (submitted < length && submitted == completed) {
            if (!wait_status(SIO_STAT_TX_READY, SIO_STAT_TX_READY, 0))
                return SIO_TX_TIMEOUT;
            sio_data_write(0);
            ++submitted;
        }
    }
    /* At fast rates ACK pulses can merge, so the latched IRQ does not
       identify the last byte. Let the last pulse finish before the next byte. */
    util_delay_us(8);
    return wait_ack_quiet() ? SIO_OK : SIO_ACK_TIMEOUT;
}

/** ACK EACH at a fast rate: per-byte ACK check without the standard guard. */
static int receive_each(uint8_t *data, uint32_t length) {
    for (uint32_t i = 0; i < length; ++i) {
        sio_control_write(control | SIO_CTRL_ACKNOWLEDGE);
        if (!wait_status(SIO_STAT_TX_READY, SIO_STAT_TX_READY, 0))
            return SIO_TX_TIMEOUT;
        sio_data_write(0);
        if (!wait_status(SIO_STAT_RX_READY, SIO_STAT_RX_READY, 0))
            return SIO_RX_TIMEOUT;
        data[i] = sio_data_read();
        if (!wait_status(SIO_STAT_ACK_IRQ, SIO_STAT_ACK_IRQ, 0) ||
            !wait_status(SIO_STAT_ACK_LOW, 0, 0))
            return SIO_ACK_TIMEOUT;
    }
    return SIO_OK;
}

static int bus_receive_block(void *ctx, uint8_t *data, uint32_t length, sio_block_ack_t ack) {
    int error;

    if ((!data && length) || (ack != SIO_BLOCK_ACK_EACH && ack != SIO_BLOCK_ACK_LAST))
        return SIO_INVALID;
    if (!length)
        return SIO_OK;
    /* Standard-rate ACK EACH keeps the ordinary exchange and its guard. */
    if (ack == SIO_BLOCK_ACK_EACH && sio_reload_read() == SIO_RATE_STANDARD) {
        for (uint32_t i = 0; i < length; ++i) {
            error = bus_xfer(ctx, 0, &data[i], 1);
            if (error)
                return error;
        }
        return SIO_OK;
    }
    (void)util_ticks32();
    /* The device ACKs the last byte only when it knows what follows the block,
       up to a millisecond later while its SD card is slow, so that byte is
       received with its own ACK. */
    error = SIO_OK;
    if (ack == SIO_BLOCK_ACK_LAST && length > 1U) {
        error = receive_pipelined(data, length - 1U);
        data += length - 1U;
        length = 1U;
    }
    if (!error)
        error = receive_each(data, length);
    (void)util_ticks32();
    return error;
}

static void bus_wait_us(void *ctx, uint32_t microseconds) {
    (void)ctx;
    util_delay_us(microseconds);
}

static int bus_set_baud(void *ctx, uint16_t reload) {
    (void)ctx;
    if (!reload)
        return SIO_INVALID;
    sio_reload_write(reload);
    return SIO_OK;
}

static uint16_t bus_ticks(void *ctx) {
    (void)ctx;
    return util_ticks();
}

static uint32_t bus_ticks32(void *ctx) {
    (void)ctx;
    return util_ticks32();
}

const sio_bus_t *sio_bus_default(void) {
    static const sio_bus_t bus = {
        .ctx = 0,
        .select = bus_select,
        .xfer = bus_xfer,
        .deselect = bus_deselect,
        .wait_us = bus_wait_us,
        .set_baud = bus_set_baud,
        .ticks = bus_ticks,
        .ticks32 = bus_ticks32,
        .receive_block = bus_receive_block,
    };
    return &bus;
}
