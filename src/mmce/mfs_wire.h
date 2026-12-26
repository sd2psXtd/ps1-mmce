/* SPDX-License-Identifier: MIT */
/**
 * @file mfs_wire.h
 * @brief Private: MFS1 request encoding and transfer engine.
 *
 * Shared by mmce_fs.c (core commands) and mmce_disc.c (disc commands), so
 * that each public function only describes its parameters and reply.
 * Not installed and not part of the API.
 */
#ifndef PSX_MMCE_MFS_WIRE_H
#define PSX_MMCE_MFS_WIRE_H

#include <stdint.h>

#include "mmce_fs.h"

/** @brief MFS1 subcommands (the byte after 0x81 0x28). */
enum {
    MFS_GET_CAPABILITIES = 0x00,
    MFS_OPEN_FILE = 0x01,
    MFS_CLOSE_FILE = 0x02,
    MFS_READ_FILE = 0x03,
    MFS_WRITE_FILE = 0x04,
    MFS_SEEK_FILE = 0x05,
    MFS_REMOVE_FILE = 0x06,
    MFS_CREATE_DIR = 0x07,
    MFS_REMOVE_DIR = 0x08,
    MFS_RENAME = 0x09,
    MFS_OPEN_DIR = 0x0a,
    MFS_READ_DIR = 0x0b,
    MFS_CLOSE_DIR = 0x0c,
    MFS_POLL = 0x0d,
    MFS_ABORT = 0x0e,
    MFS_CLOSE_ALL = 0x0f,
    MFS_OPEN_DISC = 0x10,
    MFS_GET_TOC = 0x11,
    MFS_READ_SECTORS = 0x12,
    MFS_CLOSE_DISC = 0x13,
    MFS_READ_AT = 0x14,
    MFS_GET_SUBQ = 0x15,
    MFS_OPEN_DISC_BLOB = 0x16,
    MFS_GET_SUBQ_AT = 0x17,
    MFS_SET_DISC_OVERLAY = 0x19,
    MFS_CHANGE_DISC = 0x1b,
};

/**
 * @brief A command with its parameters, encoded before any I/O.
 *
 * Fixed parameters come first, big-endian; then up to two length-prefixed
 * paths. Every parameter byte is answered with 0x00 by the device.
 */
typedef struct {
    uint8_t command;
    uint8_t length;        /**< Bytes used in params. */
    uint8_t params[12];
    uint8_t paths;         /**< Paths added with mfs_put_path(). */
    uint8_t root_ok[2];    /**< The path may be "" (the root directory). */
    const char *path[2];
} mfs_request_t;

/** @brief Start a request without parameters. */
void mfs_request(mfs_request_t *request, uint8_t command);
void mfs_put8(mfs_request_t *request, uint8_t value);
void mfs_put16(mfs_request_t *request, uint16_t value);
void mfs_put32(mfs_request_t *request, uint32_t value);
void mfs_put64(mfs_request_t *request, uint64_t value);
/** @brief Append a path; root_ok allows the empty path. Checked before I/O. */
void mfs_put_path(mfs_request_t *request, const char *path, int root_ok);

/** @brief Final frame of a staged command, after the result byte. */
typedef enum {
    MFS_FRAME_RESULT,    /**< result, terminator */
    MFS_FRAME_HANDLE,    /**< result, handle, terminator */
    MFS_FRAME_POSITION,  /**< result, position:u64, terminator */
} mfs_frame_t;

/**
 * @brief Run a staged command until its final frame.
 *
 * The device answers either at once (frame @p immediate) or BUSY, in which
 * case the frame @p polled arrives through FS_POLL. An immediate INTERNAL
 * result means the device is busy with another command; it is retried.
 * @param[out] handle For MFS_FRAME_HANDLE frames.
 * @param[out] position For MFS_FRAME_POSITION frames.
 */
int mfs_run(const sio_bus_t *bus, unsigned slot, const mfs_request_t *request,
            mfs_frame_t immediate, mfs_frame_t polled, uint8_t *result,
            uint8_t *handle, uint64_t *position);

/**
 * @brief Single-selection command: parameters, a fixed reply, terminator.
 * @param[out] reply Receives @p length bytes; reply[0] is the device result.
 */
int mfs_query(const sio_bus_t *bus, unsigned slot, const mfs_request_t *request,
              uint8_t *reply, uint8_t length);

/**
 * @brief Run a read stream (READ_FILE, READ_AT, READ_SECTORS).
 * @param data Destination of @p requested bytes; with a sink, a scratch
 * block of MMCE_FS_BLOCK_SIZE bytes.
 * @param sink Optional; receives each block instead of filling data.
 */
int mfs_read(const sio_bus_t *bus, unsigned slot, const mfs_request_t *request,
             uint8_t *data, uint32_t requested, mmce_fs_read_sink_t sink, void *sink_ctx,
             uint32_t *received, uint8_t *result);

#endif
