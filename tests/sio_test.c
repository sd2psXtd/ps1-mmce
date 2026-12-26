/* SPDX-License-Identifier: MIT */
/* Register-model tests of the SIO layer and the built-in bus. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sio/sio.h"
#include "sio/transport.h"

static uint16_t timer, timer_mode, mode, control, reload;
static uint8_t replies[256];
static unsigned sent, consumed, max_inflight, status_calls, rx_delay, remaining_delay;
static bool tx_stalled, rx_stalled, ack_stalled, require_rx_drain, parity_error;
static unsigned no_ack_from; /* the device does not ACK this byte (1-based) yet */

static uint16_t *register16(uintptr_t address) {
    switch (address) {
    case 0xbf801120:
        ++timer;
        return &timer;
    case 0xbf801124:
        return &timer_mode;
    case 0xbf801048:
        return &mode;
    case 0xbf80104a:
        return &control;
    default:
        assert(address == 0xbf80104e);
        return &reload;
    }
}

static uint32_t status(void) {
    uint32_t value = ack_stalled                          ? SIO_STAT_ACK_LOW
                     : no_ack_from && sent >= no_ack_from ? 0
                                                          : SIO_STAT_ACK_IRQ;
    ++status_calls;
    if (!tx_stalled && (!require_rx_drain || consumed == sent))
        value |= SIO_STAT_TX_READY;
    if (consumed < sent && !rx_stalled) {
        if (remaining_delay)
            --remaining_delay;
        else
            value |= SIO_STAT_RX_READY;
    }
    if (parity_error)
        value |= SIO_STAT_PARITY_ERROR;
    return value;
}

static void write_data(uint8_t value) {
    assert(sent < sizeof(replies));
    replies[sent++] = value ^ 0xa5;
    if (sent - consumed == 1)
        remaining_delay = rx_delay;
    if (sent - consumed > max_inflight)
        max_inflight = sent - consumed;
    assert(max_inflight <= 2);
}

static uint8_t read_data(void) {
    assert(consumed < sent && !remaining_delay);
    uint8_t value = replies[consumed++];
    if (consumed < sent)
        remaining_delay = rx_delay;
    return value;
}

#define REG8(address) (*(uint8_t *)&mode)
#define REG16(address) (*register16(address))
#define REG32(address) status()
#define JOY_DATA_READ() read_data()
#define JOY_DATA_WRITE(value) write_data(value)
#define JOY_CTRL_WRITE(value) (control = (value))
#include "util/time.c"
#include "sio/sio.c"
#include "sio/transport.c"

static void reset_peer(void) {
    sent = consumed = max_inflight = status_calls = remaining_delay = no_ack_from = 0;
    tx_stalled = rx_stalled = ack_stalled = require_rx_drain = parity_error = false;
}

int main(void) {
    uint8_t data[32], reply;
    size_t completed;

    util_time_init();
    sio_init();
    assert(timer_mode == 0x200 && mode == 0xd && reload == 0x88);
    assert(sio_bit_rate(0xd, 0x11) == sio_bit_rate(0xd, 0x10));
    assert(bus_select(NULL, 1) == 0 && (control & SIO_CTRL_PORT2));
    assert(bus_select(NULL, 2) == SIO_INVALID);

    for (unsigned policy = SIO_BLOCK_ACK_EACH; policy <= SIO_BLOCK_ACK_LAST; ++policy) {
        for (unsigned drain = 0; drain < 2; ++drain) {
            reset_peer();
            require_rx_drain = drain != 0;
            rx_delay = 20; /* Exercises the timed slow path, not immediate RX. */
            reload = 0x14;
            assert(bus_receive_block(NULL, data, sizeof(data), (sio_block_ack_t)policy) == 0);
            assert(sent == sizeof(data) && consumed == sent);
            assert(max_inflight == (policy == SIO_BLOCK_ACK_LAST && !drain ? 2 : 1));
            for (unsigned i = 0; i < sizeof(data); ++i)
                assert(data[i] == 0xa5);
        }
    }

    reset_peer();
    rx_delay = 0;
    rx_stalled = true;
    assert(bus_receive_block(NULL, data, sizeof(data), SIO_BLOCK_ACK_LAST) == SIO_RX_TIMEOUT);
    assert(sent == 1 && consumed == 0); /* Never refill before first RX-ready. */
    reset_peer();
    tx_stalled = true;
    assert(bus_receive_block(NULL, data, sizeof(data), SIO_BLOCK_ACK_EACH) == SIO_TX_TIMEOUT);
    assert(sent == 0);
    reset_peer();
    ack_stalled = true; /* The pipeline checks the ACK once, before the last byte. */
    assert(bus_receive_block(NULL, data, sizeof(data), SIO_BLOCK_ACK_LAST) == SIO_ACK_TIMEOUT);
    assert(sent == sizeof(data) - 1 && consumed == sent);
    reset_peer();
    no_ack_from = sizeof(data); /* The last byte's own ACK is required. */
    assert(bus_receive_block(NULL, data, sizeof(data), SIO_BLOCK_ACK_LAST) == SIO_ACK_TIMEOUT);
    assert(sent == sizeof(data) && consumed == sent);

    reset_peer();
    parity_error = true;
    assert(bus_xfer(NULL, 0, &reply, false) == SIO_PARITY_ERROR);
    assert(bus_receive_block(NULL, NULL, 1, SIO_BLOCK_ACK_LAST) == SIO_INVALID);
    assert(bus_receive_block(NULL, data, 1, (sio_block_ack_t)99) == SIO_INVALID);
    assert(bus_receive_block(NULL, NULL, 0, SIO_BLOCK_ACK_LAST) == 0);

    reset_peer();
    assert(sio_exchange(NULL, data, sizeof(data), SIO_ACK_NONE, &completed) == 0);
    assert(completed == sizeof(data));
    timer = 0xfffe;
    util_time_init();
    assert(util_ticks32() == 1 && util_ticks32() == 2 && util_ticks32() == 3);
    puts("Standalone SIO tests passed: register setup, RX pacing, pipeline drain, timeouts, parity, timer wrap");
    return 0;
}
