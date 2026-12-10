/* SPDX-License-Identifier: MIT */
/**
 * @file mc_card.c
 * @brief Sony memory-card packet validation and sector commands.
 */
#include "mc_card.h"
#include "sio/transaction.h"

unsigned mc_card_failure_byte;

/** @brief Check a reply only after the preceding exchange succeeded. */
static void expect(sio_transaction_t *packet, uint8_t value, int ack, int error) {
    uint8_t reply = sio_transaction_byte(packet, 0, ack != 0);
    if (!packet->error && reply != value)
        packet->error = error;
}

static void header(sio_transaction_t *packet, const sio_bus_t *bus,
                   unsigned slot, uint8_t command) {
    sio_transaction_begin(packet, bus, slot, &mc_card_failure_byte);
    (void)sio_transaction_byte(packet, 0x81, true);
    (void)sio_transaction_byte(packet, command, true);
    expect(packet, 0x5a, 1, MC_REPLY);
    expect(packet, 0x5d, 1, MC_REPLY);
}

static void read_address(sio_transaction_t *packet, unsigned sector) {
    uint8_t hi = (uint8_t)(sector >> 8);
    uint8_t lo = (uint8_t)sector;
    (void)sio_transaction_byte(packet, hi, true);
    (void)sio_transaction_byte(packet, lo, true);
    expect(packet, 0x5c, 1, MC_REPLY);
    expect(packet, 0x5d, 1, MC_REPLY);
    expect(packet, hi, 1, MC_ADDRESS);
    expect(packet, lo, 1, MC_ADDRESS);
}

static int read_sector(const sio_bus_t *bus, unsigned slot, unsigned sector,
                       uint8_t *data, uint16_t reload, uint32_t *payload_ticks) {
    sio_transaction_t packet;
    uint32_t elapsed = 0;
    uint16_t started;
    uint8_t sum = (uint8_t)((sector >> 8) ^ sector);
    uint8_t checksum;
    unsigned i;
    bool timed = payload_ticks && sio_bus_valid(bus) && bus->ticks;
    int result = MC_ARGUMENT;

    if (payload_ticks)
        *payload_ticks = 0;
    if (sio_bus_valid(bus) && slot < 2 && sector < MC_SECTOR_COUNT && data &&
        (!reload || bus->set_baud)) {
        header(&packet, bus, slot, 0x52);
        read_address(&packet, sector);
        if (!packet.error && reload && bus->set_baud(bus->ctx, reload))
            packet.error = MC_TX;
        for (i = 0; i < MC_SECTOR_SIZE && !packet.error; ++i) {
            started = timed ? bus->ticks(bus->ctx) : 0;
            data[i] = sio_transaction_byte(&packet, 0, true);
            if (timed)
                elapsed += (uint16_t)(bus->ticks(bus->ctx) - started);
            sum ^= data[i];
        }
        checksum = sio_transaction_byte(&packet, 0, true);
        expect(&packet, 0x47, 0, MC_REPLY);
        if (!packet.error && checksum != sum)
            packet.error = MC_CHECKSUM;
        if (payload_ticks)
            *payload_ticks = elapsed;
        result = sio_transaction_end(&packet);
    }
    return result;
}

int mc_card_read(const sio_bus_t *bus, unsigned slot, unsigned sector,
                 uint8_t data[128]) {
    return read_sector(bus, slot, sector, data, 0, 0);
}

int mc_card_read_baud(const sio_bus_t *bus, unsigned slot, unsigned sector,
                      uint8_t data[128], uint16_t reload, uint32_t *payload_ticks) {
    int result = MC_ARGUMENT;

    if (payload_ticks)
        *payload_ticks = 0;
    if (reload)
        result = read_sector(bus, slot, sector, data, reload, payload_ticks);
    return result;
}

static int write_sector(const sio_bus_t *bus, unsigned slot, unsigned sector,
                        const uint8_t *data) {
    sio_transaction_t packet;
    uint8_t sum = (uint8_t)((sector >> 8) ^ sector);
    uint8_t reply;
    unsigned i;
    int result = MC_ARGUMENT;

    if (sio_bus_valid(bus) && slot < 2 && sector < MC_SECTOR_COUNT && data) {
        header(&packet, bus, slot, 0x57);
        (void)sio_transaction_byte(&packet, (uint8_t)(sector >> 8), true);
        (void)sio_transaction_byte(&packet, (uint8_t)sector, true);
        for (i = 0; i < MC_SECTOR_SIZE && !packet.error; ++i) {
            (void)sio_transaction_byte(&packet, data[i], true);
            sum ^= data[i];
        }
        (void)sio_transaction_byte(&packet, sum, true);
        expect(&packet, 0x5c, 1, MC_REPLY);
        expect(&packet, 0x5d, 1, MC_REPLY);
        reply = sio_transaction_byte(&packet, 0, false);
        if (!packet.error && reply != 0x47)
            packet.error = reply == 0x4e ? MC_CHECKSUM : MC_REPLY;
        result = sio_transaction_end(&packet);
    }
    return result;
}

int mc_card_write(const sio_bus_t *bus, unsigned slot, unsigned sector,
                  const uint8_t data[128]) {
    int result = MC_ARGUMENT;

    if (sector)
        result = write_sector(bus, slot, sector, data);
    return result;
}

int mc_card_write_raw(const sio_bus_t *bus, unsigned slot, unsigned sector,
                      const uint8_t data[128]) {
    return write_sector(bus, slot, sector, data);
}

int mc_card_get_id(const sio_bus_t *bus, unsigned slot, uint8_t id[4]) {
    sio_transaction_t packet;
    uint8_t received[4];
    unsigned i;
    int result = MC_ARGUMENT;

    if (sio_bus_valid(bus) && slot < 2 && id) {
        header(&packet, bus, slot, 0x53);
        expect(&packet, 0x5c, 1, MC_REPLY);
        expect(&packet, 0x5d, 1, MC_REPLY);
        for (i = 0; i < 4; ++i)
            received[i] = sio_transaction_byte(&packet, 0, i != 3);
        result = sio_transaction_end(&packet);
        if (!result) {
            for (i = 0; i < 4; ++i)
                id[i] = received[i];
        }
    }
    return result;
}
