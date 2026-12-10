/* MMCE control commands (address 0x81, commands 0x20..0x27) against byte
 * scripts taken from the PS1 game ID transmission protocol and the sd2psXtd
 * firmware: exact TX bytes, ACK expectations, reply shapes. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "mmce/mmce.h"

static uint8_t tx_script[300], rx_script[300];
static int ack_script[300];
static unsigned length, position, selections, releases;

static int sel(void *ctx, unsigned slot) { (void)ctx; assert(slot < 2); position = 0; ++selections; return 0; }
static void desel(void *ctx) { (void)ctx; ++releases; }
static int xfer(void *ctx, uint8_t tx, uint8_t *rx, int ack) {
    (void)ctx;
    assert(position < length);
    assert(tx == tx_script[position]);
    assert(ack == ack_script[position]);
    *rx = rx_script[position++];
    return 0;
}
static void wait(void *ctx, uint32_t us) { (void)ctx; (void)us; }
static const sio_bus_t bus = {.select = sel, .xfer = xfer, .deselect = desel, .wait_us = wait};

static void script(void) { length = 0; selections = releases = 0; }
static void add(uint8_t tx, uint8_t rx, int ack) {
    tx_script[length] = tx; rx_script[length] = rx; ack_script[length] = ack; ++length;
}
static void done(void) { assert(position == length && selections == 1 && releases == 1); }

int main(void) {
    /* Ping: 81 20 00 00 00 00 / FF 00 00 00 27 FF. */
    script();
    add(0x81, 0xff, 1); add(0x20, 0x00, 1); add(0, 0x00, 1); add(0, 0x00, 1); add(0, 0x27, 1); add(0, 0xff, 0);
    assert(mmce_control_command(&bus, 0, MMCE_PING) == MMCE_OK);
    done();
    script();
    add(0x81, 0xff, 1); add(0x20, 0x00, 1); add(0, 0x00, 1); add(0, 0x00, 1); add(0, 0x00, 1); add(0, 0xff, 0);
    assert(mmce_control_command(&bus, 0, MMCE_PING) == MMCE_REPLY); /* no card present */

    /* Switch commands, spec numbering: 22 prev ch, 23 next ch, 24 prev card, 25 next card. */
    assert(MMCE_PREVIOUS_CHANNEL == 0x22 && MMCE_NEXT_CHANNEL == 0x23);
    assert(MMCE_PREVIOUS_CARD == 0x24 && MMCE_NEXT_CARD == 0x25);
    for (uint8_t cmd = 0x22; cmd <= 0x25; ++cmd) {
        script(); /* sd2psXtd: 00 00 20 FF */
        add(0x81, 0xff, 1); add(cmd, 0x00, 1); add(0, 0x00, 1); add(0, 0x00, 1); add(0, 0x20, 1); add(0, 0xff, 0);
        assert(mmce_control_command(&bus, 1, cmd) == MMCE_OK);
        done();
        script(); /* short form: 00 20 FF */
        add(0x81, 0xff, 1); add(cmd, 0x00, 1); add(0, 0x00, 1); add(0, 0x20, 1); add(0, 0xff, 0);
        assert(mmce_control_command(&bus, 1, cmd) == MMCE_OK);
        done();
    }

    /* Reset: spec 00 00 FF; sd2psXtd 00 00 00 FF; older firmware 00 00 20 FF. */
    script();
    add(0x81, 0xff, 1); add(0x27, 0x00, 1); add(0, 0x00, 1); add(0, 0x00, 1); add(0, 0xff, 0);
    assert(mmce_control_command(&bus, 0, MMCE_RESET) == MMCE_OK);
    done();
    for (uint8_t status = 0x00; status <= 0x20; status += 0x20) {
        script();
        add(0x81, 0xff, 1); add(0x27, 0x00, 1); add(0, 0x00, 1); add(0, 0x00, 1); add(0, status, 0); add(0, 0xff, 0);
        assert(mmce_control_command(&bus, 0, MMCE_RESET) == MMCE_OK);
        done();
    }
    script();
    assert(mmce_control_command(&bus, 0, 0x26) == MMCE_ARGUMENT && selections == 0);
    assert(mmce_control_command(&bus, 0, 0x21) == MMCE_ARGUMENT && selections == 0);

    /* Game ID: 81 21 00 len data... ; len = strlen + 1, NUL sent; echo = previous byte. */
    {
        const char *id = "cdrom:\\SLUS_000.03;1";
        unsigned n = (unsigned)strlen(id) + 1U;
        uint8_t previous = (uint8_t)n;
        script();
        add(0x81, 0xff, 1); add(0x21, 0x00, 1); add(0x00, 0x00, 1); add((uint8_t)n, 0x00, 1);
        for (unsigned i = 0; i < n; ++i) {
            add((uint8_t)id[i], previous, i + 1 < n);
            previous = (uint8_t)id[i];
        }
        assert(mmce_set_game_id(&bus, 0, id) == MMCE_OK);
        done();
        rx_script[6] ^= 1; /* a wrong echo is a reply error */
        position = 0; selections = releases = 0;
        assert(mmce_set_game_id(&bus, 0, id) == MMCE_REPLY);
    }
    {
        char longest[MMCE_GAME_ID_MAX + 2];
        memset(longest, 'A', sizeof longest);
        longest[MMCE_GAME_ID_MAX + 1] = 0;          /* one too long: no I/O */
        script();
        assert(mmce_set_game_id(&bus, 0, longest) == MMCE_ARGUMENT && selections == 0);
        assert(mmce_set_game_id(&bus, 0, "") == MMCE_ARGUMENT && selections == 0);
        longest[MMCE_GAME_ID_MAX] = 0;              /* exactly the maximum: 256-byte frame */
        script();
        add(0x81, 0xff, 1); add(0x21, 0x00, 1); add(0x00, 0x00, 1); add(MMCE_GAME_ID_MAX + 1, 0x00, 1);
        uint8_t previous = MMCE_GAME_ID_MAX + 1;
        for (unsigned i = 0; i <= MMCE_GAME_ID_MAX; ++i) {
            uint8_t c = i < MMCE_GAME_ID_MAX ? 'A' : 0;
            add(c, previous, i < MMCE_GAME_ID_MAX);
            previous = c;
        }
        assert(length == 256);
        assert(mmce_set_game_id(&bus, 0, longest) == MMCE_OK);
        done();
    }

    /* Card name: 81 26 00 00 / FF 00 00 len, then len name bytes. */
    {
        char name[64];
        const char reply[] = "SLUS-00003/1";
        script();
        add(0x81, 0xff, 1); add(0x26, 0x00, 1); add(0, 0x00, 1); add(0, sizeof reply, 1);
        for (unsigned i = 0; i < sizeof reply; ++i) add(0, (uint8_t)reply[i], i + 1 < sizeof reply);
        assert(mmce_get_card_name(&bus, 0, name) == MMCE_OK && !strcmp(name, reply));
        done();
    }

    /* SYSTEM.CNF -> game ID (the BOOT value as written). */
    {
        char id[MMCE_GAME_ID_MAX + 1];
        assert(mmce_game_id_from_cnf("BOOT = cdrom:\\SLUS_000.03;1\r\nTCB = 4\r\n", id, sizeof id) == MMCE_OK);
        assert(!strcmp(id, "cdrom:\\SLUS_000.03;1"));
        assert(mmce_game_id_from_cnf("TCB=4\nboot=cdrom:\\DIR\\GAME.EXE;1  \nEVENT=10", id, sizeof id) == MMCE_OK);
        assert(!strcmp(id, "cdrom:\\DIR\\GAME.EXE;1"));
        assert(mmce_game_id_from_cnf("BOOT2 = cdrom0:\\SLUS_200.01;1\n", id, sizeof id) == MMCE_ARGUMENT && !id[0]);
        assert(mmce_game_id_from_cnf("BOOT =\n", id, sizeof id) == MMCE_ARGUMENT);
        assert(mmce_game_id_from_cnf("BOOT=cdrom:\\SLUS_000.03;1", id, 8) == MMCE_ARGUMENT && !id[0]);
    }
    /* 0x42 stream of the last sector: the device does not ACK the final
     * byte of the card, so the last byte is clocked without waiting. */
    {
        uint8_t data[128];
        script();
        add(0x81, 0xff, 1); add(0x42, 0x08, 1); add(0, 0x5a, 1); add(0, 0x5d, 1);
        add(0x03, 0x00, 1); add(0xff, 0x03, 1); add(0, 0x5c, 1); add(0, 0x5d, 1);
        add(0, 0x03, 1); add(0, 0xff, 1);
        for (unsigned i = 0; i < sizeof data; ++i) add(0, (uint8_t)(i ^ 0x5a), i + 1 < sizeof data);
        assert(mmce_read_card(&bus, 0, 1023, data, sizeof data, 0x88, NULL) == MMCE_OK);
        assert(data[0] == 0x5a && data[127] == (127 ^ 0x5a));
        done();
    }
    puts("MMCE control tests passed: ping, switches, reset shapes, game ID frame, card name, SYSTEM.CNF, 0x42 stream");
    return 0;
}
