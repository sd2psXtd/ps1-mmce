/* SPDX-License-Identifier: MIT */
/**
 * @file mmce.c
 * @brief MMCE control, game-ID, card-name and bulk-card commands.
 */
#include "mmce.h"
#include "sio/sio.h"
#include "sio/transaction.h"

unsigned mmce_failure_byte;

/** @brief Validate a fixed reply without replacing an earlier transport error. */
static void expect(sio_transaction_t *packet, uint8_t value, bool ack, int error) {
    uint8_t reply = sio_transaction_byte(packet, 0, ack);
    if (!packet->error && reply != value)
        packet->error = error;
}

static void begin(sio_transaction_t *packet, const sio_bus_t *bus,
                  unsigned slot, uint8_t command) {
    sio_transaction_begin(packet, bus, slot, &mmce_failure_byte);
    (void)sio_transaction_byte(packet, 0x81, true);
    (void)sio_transaction_byte(packet, command, true);
}

/* Reply shapes after 81 cmd 00: ping and the switch commands answer
   00 status FF (status 27 / 20). Some descriptions give the switch commands
   a short form (20 FF) and the reset command 00 FF; sd2psXtd answers reset
   with 00 00 FF (older firmware 00 20 FF). All of these are accepted. */
int mmce_control_command(const sio_bus_t *bus, unsigned slot, uint8_t command) {
    sio_transaction_t packet;
    uint8_t reply;
    uint8_t status;
    bool valid_command = command == MMCE_PING || command == MMCE_RESET ||
                         (command >= MMCE_PREVIOUS_CHANNEL && command <= MMCE_NEXT_CARD);
    int result = MMCE_ARGUMENT;

    if (sio_bus_valid(bus) && slot < 2 && valid_command) {
        begin(&packet, bus, slot, command);
        (void)sio_transaction_byte(&packet, 0, true);
        reply = sio_transaction_byte(&packet, 0, true);
        if (command != MMCE_PING && command != MMCE_RESET && reply == 0x20) {
            expect(&packet, 0xff, false, MMCE_REPLY);
        } else if (command == MMCE_RESET) {
            reply = sio_transaction_byte(&packet, 0, false);
            if (!packet.error && (reply == 0x00 || reply == 0x20)) {
                if (bus->wait_us)
                    bus->wait_us(bus->ctx, 200);
                expect(&packet, 0xff, false, MMCE_REPLY);
            } else if (!packet.error && reply != 0xff) {
                packet.error = MMCE_REPLY;
            }
        } else {
            status = sio_transaction_byte(&packet, 0, true);
            reply = sio_transaction_byte(&packet, 0, false);
            if (!packet.error && (status != (command == MMCE_PING ? 0x27 : 0x20) || reply != 0xff))
                packet.error = MMCE_REPLY;
        }
        result = sio_transaction_end(&packet);
    }
    return result;
}

int mmce_set_game_id(const sio_bus_t *bus, unsigned slot, const char *id) {
    sio_transaction_t packet;
    unsigned length = 0;
    unsigned i;
    uint8_t previous;
    uint8_t reply;
    bool echo_ok = true;
    int result = MMCE_ARGUMENT;

    if (id) {
        while (length <= MMCE_GAME_ID_MAX && id[length])
            ++length;
    }
    if (sio_bus_valid(bus) && slot < 2 && length && length <= MMCE_GAME_ID_MAX) {
        ++length;
        previous = (uint8_t)length;
        begin(&packet, bus, slot, MMCE_SET_GAME_ID);
        (void)sio_transaction_byte(&packet, 0, true);
        (void)sio_transaction_byte(&packet, previous, true);
        for (i = 0; i < length && !packet.error; ++i) {
            reply = sio_transaction_byte(&packet, (uint8_t)id[i], i + 1 < length);
            if (reply != previous)
                echo_ok = false;
            previous = (uint8_t)id[i];
        }
        if (!packet.error && !echo_ok)
            packet.error = MMCE_REPLY;
        result = sio_transaction_end(&packet);
    }
    return result;
}

static char upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }

int mmce_game_id_from_cnf(const char *cnf, char *out, unsigned capacity) {
    if (!out || !capacity)
        return MMCE_ARGUMENT;
    out[0] = 0;
    for (const char *line = cnf; line && *line;) {
        const char *p = line, *end = line;
        while (*end && *end != '\r' && *end != '\n')
            ++end;
        while (p < end && (*p == ' ' || *p == '\t'))
            ++p;
        if (end - p > 4 && upper(p[0]) == 'B' && upper(p[1]) == 'O' && upper(p[2]) == 'O' &&
            upper(p[3]) == 'T' && (p[4] == ' ' || p[4] == '\t' || p[4] == '=')) {
            p += 4;
            while (p < end && (*p == ' ' || *p == '\t'))
                ++p;
            if (p < end && *p == '=') {
                const char *tail = end;
                ++p;
                while (p < end && (*p == ' ' || *p == '\t'))
                    ++p;
                while (tail > p && (tail[-1] == ' ' || tail[-1] == '\t'))
                    --tail;
                unsigned n = (unsigned)(tail - p);
                if (!n || n > MMCE_GAME_ID_MAX || n >= capacity)
                    return MMCE_ARGUMENT;
                for (unsigned i = 0; i < n; ++i)
                    out[i] = p[i];
                out[n] = 0;
                return MMCE_OK;
            }
        }
        line = end;
        while (*line == '\r' || *line == '\n')
            ++line;
    }
    return MMCE_ARGUMENT;
}

int mmce_get_card_name(const sio_bus_t *bus, unsigned slot, char out[64]) {
    sio_transaction_t packet;
    uint8_t length;
    uint8_t reply;
    unsigned i;
    int result = MMCE_ARGUMENT;

    if (out)
        out[0] = 0;
    if (sio_bus_valid(bus) && slot < 2 && out) {
        begin(&packet, bus, slot, MMCE_GET_CARD_NAME);
        (void)sio_transaction_byte(&packet, 0, true);
        length = sio_transaction_byte(&packet, 0, true);
        if (!packet.error && (!length || length == 255))
            packet.error = MMCE_REPLY;
        for (i = 0; i < length && !packet.error; ++i) {
            reply = sio_transaction_byte(&packet, 0, i + 1 < length);
            if (i < 63 && !packet.error) {
                out[i] = reply >= 32 && reply < 127 ? (char)reply : (reply ? '?' : 0);
                out[i + 1] = 0;
            }
        }
        result = sio_transaction_end(&packet);
    }
    return result;
}

int mmce_read_card(const sio_bus_t *bus, unsigned slot, unsigned sector,
                   uint8_t *data, unsigned size, uint16_t reload,
                   uint32_t *payload_ticks) {
    sio_transaction_t packet;
    uint8_t hi = (uint8_t)(sector >> 8);
    uint8_t lo = (uint8_t)sector;
    uint16_t started;
    uint32_t elapsed = 0;
    unsigned i;
    bool timed = payload_ticks && sio_bus_valid(bus) && bus->ticks;
    int result = MMCE_ARGUMENT;

    if (payload_ticks)
        *payload_ticks = 0;
    if (sio_bus_valid(bus) && slot < 2 && sector < 1024 && data && size &&
        !(size & 127) && size / 128 <= 1024 - sector && reload &&
        (reload == SIO_RATE_STANDARD || bus->set_baud)) {
        begin(&packet, bus, slot, 0x42);
        expect(&packet, 0x5a, true, MMCE_REPLY);
        expect(&packet, 0x5d, true, MMCE_REPLY);
        (void)sio_transaction_byte(&packet, hi, true);
        (void)sio_transaction_byte(&packet, lo, true);
        expect(&packet, 0x5c, true, MMCE_REPLY);
        expect(&packet, 0x5d, true, MMCE_REPLY);
        expect(&packet, hi, true, MMCE_ADDRESS);
        expect(&packet, lo, true, MMCE_ADDRESS);
        if (!packet.error && bus->set_baud && bus->set_baud(bus->ctx, reload))
            packet.error = MMCE_TX;
        for (i = 0; i < size && !packet.error; ++i) {
            started = timed ? bus->ticks(bus->ctx) : 0;
            data[i] = sio_transaction_byte(&packet, 0, i + 1 < size);
            if (timed)
                elapsed += (uint16_t)(bus->ticks(bus->ctx) - started);
        }
        if (payload_ticks)
            *payload_ticks = elapsed;
        result = sio_transaction_end(&packet);
    }
    return result;
}
