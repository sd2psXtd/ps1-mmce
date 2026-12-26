/* SPDX-License-Identifier: MIT */
/**
 * @file mmce_disc.c
 * @brief MMCE disc image commands (experimental).
 */
#include "mmce_disc.h"
#include "mfs_wire.h"

static uint32_t be32(const uint8_t *bytes) {
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

uint32_t mmce_fs_sector_size(mmce_fs_sector_format_t format) {
    switch (format) {
    case MMCE_FS_SECTOR_DATA: return 2048U;
    case MMCE_FS_SECTOR_RAW_NOSYNC: return 2340U;
    case MMCE_FS_SECTOR_RAW: return 2352U;
    case MMCE_FS_SECTOR_FORM2: return 2328U;
    }
    return 0U;
}

int mmce_fs_open_disc(const sio_bus_t *bus, unsigned slot, const char *image_path,
                      uint8_t *handle, uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, MFS_OPEN_DISC);
    mfs_put_path(&request, image_path, 0);
    return mfs_run(bus, slot, &request, MFS_FRAME_HANDLE, MFS_FRAME_HANDLE, result, handle, 0);
}

int mmce_fs_close_disc(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, MFS_CLOSE_DISC);
    mfs_put8(&request, handle);
    return mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_RESULT, result, 0, 0);
}

int mmce_fs_get_toc(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint8_t track,
                    mmce_fs_toc_t *toc, uint8_t *result) {
    mfs_request_t request;
    uint8_t reply[7]; /* result, first, last, lba:u32 */
    int error;

    if (toc) {
        toc->first = toc->last = 0;
        toc->lba = 0;
    }
    mfs_request(&request, MFS_GET_TOC);
    mfs_put8(&request, handle);
    mfs_put8(&request, track);
    error = mfs_query(bus, slot, &request, reply, sizeof(reply));
    if (error)
        return error;
    if (result)
        *result = reply[0];
    if (toc && reply[0] == MMCE_FS_RESULT_OK) {
        toc->first = reply[1];
        toc->last = reply[2];
        toc->lba = be32(reply + 3);
    }
    return MMCE_FS_OK;
}

int mmce_fs_get_subq(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint16_t index,
                     mmce_fs_subq_t *subq, uint8_t *result) {
    mfs_request_t request;
    uint8_t reply[18]; /* result, lba:u32, q[10], flags, count:u16 */
    int error;

    if (subq) {
        subq->lba = 0;
        for (unsigned i = 0; i < sizeof(subq->q); ++i)
            subq->q[i] = 0;
        subq->flags = 0;
        subq->count = 0;
    }
    mfs_request(&request, MFS_GET_SUBQ);
    mfs_put8(&request, handle);
    mfs_put16(&request, index);
    error = mfs_query(bus, slot, &request, reply, sizeof(reply));
    if (error)
        return error;
    if (result)
        *result = reply[0];
    if (subq && (reply[0] == MMCE_FS_RESULT_OK || reply[0] == MMCE_FS_RESULT_RANGE))
        subq->count = (uint16_t)((reply[16] << 8) | reply[17]);
    if (subq && reply[0] == MMCE_FS_RESULT_OK) {
        subq->lba = be32(reply + 1);
        for (unsigned i = 0; i < sizeof(subq->q); ++i)
            subq->q[i] = reply[5 + i];
        subq->flags = reply[15];
    }
    return MMCE_FS_OK;
}

int mmce_fs_get_subq_at(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint32_t lba,
                        uint8_t loc[8], uint8_t *result) {
    mfs_request_t request;
    uint8_t reply[9]; /* result, loc[8] */
    int error;

    mfs_request(&request, MFS_GET_SUBQ_AT);
    mfs_put8(&request, handle);
    mfs_put32(&request, lba);
    error = mfs_query(bus, slot, &request, reply, sizeof(reply));
    if (error)
        return error;
    if (result)
        *result = reply[0];
    if (loc)
        for (unsigned i = 0; i < 8; ++i)
            loc[i] = reply[0] == MMCE_FS_RESULT_OK ? reply[1 + i] : 0;
    return MMCE_FS_OK;
}

int mmce_fs_read_sectors(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint32_t lba,
                         uint16_t count, mmce_fs_sector_format_t format, uint8_t *data,
                         uint32_t *received, uint8_t *result) {
    mfs_request_t request;
    uint32_t size = mmce_fs_sector_size(format);

    if (received)
        *received = 0;
    if (!size || !count || !data || count > MMCE_FS_MAX_READ_REQUEST / size)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_READ_SECTORS);
    mfs_put8(&request, handle);
    mfs_put32(&request, lba);
    mfs_put16(&request, count);
    mfs_put8(&request, (uint8_t)format);
    return mfs_read(bus, slot, &request, data, count * size, 0, 0, received, result);
}

int mmce_fs_open_disc_blob(const sio_bus_t *bus, unsigned slot, uint8_t disc,
                           const char tag[4], uint8_t access, uint8_t *handle,
                           uint8_t *result) {
    mfs_request_t request;

    if (!tag)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_OPEN_DISC_BLOB);
    mfs_put8(&request, disc);
    for (unsigned i = 0; i < 4; ++i)
        mfs_put8(&request, (uint8_t)tag[i]);
    mfs_put8(&request, access);
    return mfs_run(bus, slot, &request, MFS_FRAME_HANDLE, MFS_FRAME_HANDLE, result, handle, 0);
}

int mmce_fs_set_disc_overlay(const sio_bus_t *bus, unsigned slot, uint8_t disc,
                             const char tag[4], uint32_t guard, uint8_t *result) {
    mfs_request_t request;

    if (!tag)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_SET_DISC_OVERLAY);
    mfs_put8(&request, disc);
    for (unsigned i = 0; i < 4; ++i)
        mfs_put8(&request, (uint8_t)tag[i]);
    mfs_put32(&request, guard);
    return mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_RESULT, result, 0, 0);
}

int mmce_fs_change_disc(const sio_bus_t *bus, unsigned slot, uint8_t disc,
                        uint8_t number, uint8_t *result) {
    mfs_request_t request;

    mfs_request(&request, MFS_CHANGE_DISC);
    mfs_put8(&request, disc);
    mfs_put8(&request, number);
    return mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_RESULT, result, 0, 0);
}
