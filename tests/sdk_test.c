#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "card/card.h"
#include "mmce/mmce.h"
#include "sio/sio.h"
#include "util/time.h"

/* Independent wire peer behind the SDK's actual default SIO bus adapter.
 * These hardware stand-ins let the same exported archives run on the host. */
static uint8_t transmit[32], receive[32];
static unsigned length, position, sent, selections, releases, max_inflight;
static uint16_t reload, control;
static uint32_t clock_ticks;
static unsigned waited;
static unsigned timer_samples;

int sio_select_port(uint8_t port) {
    assert(port < 2);
    ++selections;
    position = 0;
    sent = 0;
    reload = SIO_RATE_STANDARD;
    return SIO_OK;
}

void sio_data_write(uint8_t tx) {
    unsigned inflight;
    assert(sent < length && tx == transmit[sent]);
    ++sent;
    inflight = sent - position;
    if (inflight > max_inflight) max_inflight = inflight;
    assert(inflight <= 2);
    clock_ticks += 50;
}

uint8_t sio_data_read(void) {
    assert(position < sent);
    return receive[position++];
}

uint32_t sio_status_read(void) { return 0x201U | (position < sent ? 2U : 0U); }
void sio_control_write(uint16_t value) { control = value; }
uint16_t sio_control_read(void) { return control; }
uint16_t sio_reload_read(void) { return reload; }

void sio_deselect_port(void) { ++releases; }
void sio_reload_write(uint16_t value) { reload = value; }
void util_delay_us(uint32_t us) { waited += us; }
uint16_t util_ticks(void) { return (uint16_t)clock_ticks++; }
uint32_t util_ticks32(void) { ++timer_samples; return clock_ticks; }

static void packet(unsigned size, uint8_t command) {
    memset(transmit, 0, sizeof(transmit));
    memset(receive, 0, sizeof(receive));
    length = size;
    transmit[0] = 0x81;
    transmit[1] = command;
}

int main(void) {
    const sio_bus_t *bus = sio_bus_default();
    uint8_t id[4];
    uint8_t result = 0xff;
    mcfs_t fs;

    assert(bus == sio_bus_default());
    assert(bus->select(bus->ctx, 256) == SIO_INVALID && selections == 0);
    assert(bus->set_baud(bus->ctx, 0) == SIO_INVALID);
    assert(bus->set_baud(bus->ctx, 0x1234) == SIO_OK && reload == 0x1234);
    bus->wait_us(bus->ctx, 123);
    assert(waited == 123);
    assert(bus->ticks(bus->ctx) == 0 && bus->ticks32(bus->ctx) == 1);
    assert(bus->receive_block != NULL);

    packet(10, 0x53);
    receive[2] = 0x5a; receive[3] = 0x5d;
    receive[4] = 0x5c; receive[5] = 0x5d;
    receive[6] = 4; receive[9] = 128;
    assert(mc_card_get_id(bus, 0, id) == MC_OK);
    assert(id[0] == 4 && id[3] == 128 && position == length && releases == 1);
    assert(timer_samples == 21); /* Initial sample, plus byte begin/end samples. */

    packet(6, MMCE_PING);
    receive[4] = 0x27; receive[5] = 0xff;
    assert(mmce_control_command(bus, 1, MMCE_PING) == MMCE_OK);
    assert(position == length && releases == 2 && reload == SIO_RATE_STANDARD);

    packet(23, 0x28);
    receive[2] = 0x5a;
    receive[4] = 0;
    memcpy(receive + 5, "MFS1", 4);
    receive[9] = 1;   /* Protocol 1.0. */
    receive[11] = 2;  /* Buffers. */
    receive[12] = 8;  /* Read block = 1 << 8. */
    receive[14] = 16; /* Max read blocks. */
    receive[15] = 0x10; /* Max write = 4096. */
    receive[18] = 240; /* Max path. */
    receive[19] = 8;
    receive[20] = 0x3f;
    receive[21] = 0xff;
    receive[22] = 0xff;
    assert(mmce_fs_get_capabilities(bus, 0, NULL, &result) == MMCE_FS_OK);
    assert(result == MMCE_FS_RESULT_OK && position == length && releases == 3);
    assert(mcfs_init_raw(&fs, bus, 0) == 0 && fs.ready);
    assert(fs.caps.read_block_size == 256 && fs.caps.max_transfer == 4096);
    assert(position == length && releases == selections);

    /* The actual exported default bus now provides the hardware engine, not
     * a serial protocol fallback. Queue the next byte before consuming RX. */
    packet(32, 0);
    memset(transmit, 0, sizeof(transmit));
    for (unsigned i = 0; i < length; ++i) receive[i] = (uint8_t)(i ^ 0xa5U);
    assert(bus->select(bus->ctx, 1) == 0);
    assert(bus->set_baud(bus->ctx, 0x14) == 0);
    {
        uint8_t data[32];
        max_inflight = 0;
        assert(bus->receive_block(bus->ctx, data, sizeof(data), SIO_BLOCK_ACK_LAST) == 0);
        assert(max_inflight == 2 && sent == length && position == length);
        assert(memcmp(data, receive, sizeof(data)) == 0);
    }
    bus->deselect(bus->ctx);
    puts("SDK tests passed: exported Card/MMCE archives and default SIO transport");
    return 0;
}
/* SPDX-License-Identifier: MIT */
