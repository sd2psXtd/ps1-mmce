/* SPDX-License-Identifier: MIT */
/**
 * @file quickstart.c
 * @brief The README examples as one compilable unit (built with the host
 * tests, never run: it needs a console and an MMCE device in slot 1).
 */
#include "mmce/mmce.h"
#include "mmce/mmce_disc.h" /* experimental, example 3 only */
#include "sio/sio.h"
#include "sio/transport.h"
#include "util/time.h"

/* 1. Files through the stateful layer: capability checks, chunking and,
 *    at a faster speed, automatic read recovery. */
int example_read_file(uint8_t *buffer, uint32_t size, uint32_t *received) {
    const sio_bus_t *bus;
    mcfs_t fs;
    mcfs_file_t file;
    int error;

    util_time_init(); /* timer 2 at CPU/8, owned by the library */
    sio_init();
    bus = sio_bus_default();

    error = mcfs_init(&fs, bus, 0); /* slot 0 = memory card port 1 */
    if (!error) /* optional: validate the speed on your device first */
        error = mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 1);
    if (!error)
        error = mcfs_open(&fs, "GAMES/DATA.BIN", MMCE_FS_OPEN_READ, &file);
    if (!error) {
        error = mcfs_read(&fs, &file, buffer, size, received);
        int closed = mcfs_close(&fs, &file);
        if (!error)
            error = closed;
    }
    return error;
}

/* 2. Positionless reads (READ_AT): no SEEK, served from the device's
 *    read-ahead ring when the next request follows the previous one. */
int example_read_at(uint8_t handle, uint32_t offset, uint8_t *dst, uint32_t length) {
    const sio_bus_t *bus = sio_bus_default();
    uint32_t received = 0;
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error = mmce_fs_read_at(bus, 0, handle, offset, dst, length, &received, &result);
    if (error == MMCE_FS_UNSUPPORTED) {
        /* Older firmware: SEEK_FILE + READ_FILE does the same. */
        uint64_t position = 0;
        error = mmce_fs_seek_file(bus, 0, handle, offset, 0, &position, &result);
        if (!error && result == MMCE_FS_RESULT_OK)
            error = mmce_fs_read_file(bus, 0, handle, dst, length, &received, &result);
    }
    if (error)
        return error;           /* negative: transport/protocol failure */
    return result;              /* device result: 0 OK, 1 EOF (short read), ... */
}

/* 3. CD images (experimental): the device mounts the .mmcd image; the console reads by disc LBA. */
int example_disc(uint8_t *sector /* 2048 bytes */) {
    const sio_bus_t *bus = sio_bus_default();
    uint8_t disc = 0, result = MMCE_FS_RESULT_INTERNAL;
    uint32_t received = 0;
    mmce_fs_toc_t toc;
    int error = mmce_fs_open_disc(bus, 0, "PS1-Games/Game.mmcd", &disc, &result);
    if (error || result != MMCE_FS_RESULT_OK)
        return error ? error : result;
    error = mmce_fs_get_toc(bus, 0, disc, 0, &toc, &result); /* tracks toc.first..toc.last */
    if (!error && result == MMCE_FS_RESULT_OK) /* LBA 16: ISO 9660 primary volume descriptor */
        error = mmce_fs_read_sectors(bus, 0, disc, 16, 1, MMCE_FS_SECTOR_DATA, sector,
                                     &received, &result);
    (void)mmce_fs_close_disc(bus, 0, disc, 0);
    return error ? error : result;
}

/* 4. Faster transfers with the per-command API: payload rate and ACK policy
 *    per slot (mcfs_set_speed() does this for the stateful layer). Validate
 *    the rate against your device first (util/calibration.h helps). */
void example_fast_mode(void) {
    mmce_fs_set_baud(0, 0x12);                  /* ~1.9 Mbit/s payload rate */
    mmce_fs_set_read_ack(0, SIO_BLOCK_ACK_LAST); /* pipelined payload reads */
    mmce_fs_set_fast_ack(0, 1);                  /* 0.5 us device ACK delay */
}

/* 5. Game ID transmission: the BOOT value of SYSTEM.CNF, sent as is. */
int example_game_id(const char *system_cnf_text) {
    char id[MMCE_GAME_ID_MAX + 1];
    int error = mmce_game_id_from_cnf(system_cnf_text, id, sizeof id); /* "cdrom:\\SLUS_000.03;1" */
    if (!error)
        error = mmce_set_game_id(sio_bus_default(), 0, id);
    return error;
}
