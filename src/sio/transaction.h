/* SPDX-License-Identifier: MIT */
/**
 * @file transaction.h
 * @brief Private: one selection with sticky error and failed-byte tracking.
 *
 * Used by the Card and MMCE control clients. After the first failed byte
 * every further sio_transaction_byte() is skipped, so a command can be
 * written as a straight sequence and checked once at the end.
 */
#ifndef PSX_SIO_TRANSACTION_H
#define PSX_SIO_TRANSACTION_H

#include <stdbool.h>
#include "transport.h"

typedef struct {
    const sio_bus_t *bus;
    unsigned count;     /**< Bytes exchanged so far. */
    unsigned *failure;  /**< Receives the index of the failed byte. */
    int error;          /**< First error; 0 while all bytes succeeded. */
    bool active;        /**< Selected; deselect at the end. */
} sio_transaction_t;

/** @brief Whether the required callbacks are present. */
static inline bool sio_bus_valid(const sio_bus_t *bus) {
    return bus && bus->select && bus->xfer && bus->deselect;
}

/** @brief Select; *failure is reset to 0. */
static inline void sio_transaction_begin(sio_transaction_t *packet,
                                         const sio_bus_t *bus, unsigned slot,
                                         unsigned *failure) {
    *packet = (sio_transaction_t){bus, 0, failure, 0, false};
    *failure = 0;
    packet->error = bus->select(bus->ctx, slot) ? -1 : 0;
    packet->active = packet->error == 0;
}

/** @brief Exchange one byte unless an earlier one failed; returns the reply (FF if skipped). */
static inline uint8_t sio_transaction_byte(sio_transaction_t *packet,
                                           uint8_t tx, bool ack) {
    uint8_t rx = 0xff;
    int error;
    if (!packet->error) {
        error = packet->bus->xfer(packet->bus->ctx, tx, &rx, ack);
        if (error) {
            /* Reserve -1/-2/-3 for TX/RX/ACK; other bus errors are transport. */
            packet->error = error >= -3 && error <= -1 ? error : -9;
            *packet->failure = packet->count;
        }
        ++packet->count;
    }
    return rx;
}

/** @brief Deselect and return the first error. */
static inline int sio_transaction_end(sio_transaction_t *packet) {
    if (packet->error && packet->count) *packet->failure = packet->count - 1;
    if (packet->active) packet->bus->deselect(packet->bus->ctx);
    packet->active = false;
    return packet->error;
}

#endif
