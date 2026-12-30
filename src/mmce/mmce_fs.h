/* SPDX-License-Identifier: MIT */
/**
 * @file mmce_fs.h
 * @brief MMCE filesystem commands (command 0x28, magic "MFS1", protocol 1.0).
 *
 * One function per wire command, as specified in doc/ps1-mmce-fs.md. For a
 * stateful API with chunking and path checks, use mcfs.h. The experimental
 * disc commands are declared in mmce_disc.h.
 *
 * Calling convention:
 * - Pass sio_bus_default() or your own bus. Calls are synchronous, not
 *   reentrant and allocation-free; they need exclusive use of the bus.
 * - A function returns #MMCE_FS_OK when the wire exchange succeeded. The
 *   device's own outcome (OK, EOF, NOT_FOUND, ...) is stored in the
 *   optional @p result as an MMCE_FS_RESULT_* code.
 * - A negative return is a client error: invalid argument, transport
 *   failure or malformed reply. Outputs may then be partial. After a
 *   transport or reply error, call mmce_fs_abort() before the next command.
 * - Optional outputs may be NULL. Paths are NUL-terminated and at most
 *   #MMCE_FS_MAX_PATH bytes including the NUL; the device may report a
 *   smaller limit in its capabilities. Invalid arguments perform no I/O.
 *
 * Staged commands: the device never touches the SD card inside a transfer.
 * It answers BUSY and the client polls (FS_POLL) until the result is ready.
 * These functions run that loop, bounded by #MMCE_FS_POLL_LIMIT polls
 * (closing a file: #MMCE_FS_CLOSE_POLL_LIMIT).
 *
 * Optional parts of protocol 1.0: READ_AT (mmce_fs_read_at()) and the fast
 * ACK request (mmce_fs_set_fast_ack()). A device without READ_AT rejects it
 * and the call returns #MMCE_FS_UNSUPPORTED with nothing staged.
 */
#ifndef PSX_MMCE_FS_H
#define PSX_MMCE_FS_H

#include <stdint.h>

#include "sio/transport.h"

/** @brief Client errors (negative return values). */
enum {
    MMCE_FS_OK = 0,
    /** The bus reported a failed byte exchange or select. */
    MMCE_FS_TRANSPORT = -1,
    /** The device answered with an unexpected byte or frame. */
    MMCE_FS_REPLY = -2,
    /** Invalid argument; nothing was sent. */
    MMCE_FS_ARGUMENT = -3,
    /** A directory entry name did not fit the caller's buffer. */
    MMCE_FS_RANGE = -4,
    /** The device does not implement this optional command (terminal FF at
     *  the reserved header byte). Nothing was staged. */
    MMCE_FS_UNSUPPORTED = -5,
    /** A custom bus could not take the SIO right now (its select() returned
     *  this value); nothing was sent, retry later. */
    MMCE_FS_BUSY = -16,
};

/** @brief Device results, stored in the @p result output. */
enum {
    MMCE_FS_RESULT_OK = 0x00,
    MMCE_FS_RESULT_EOF = 0x01,
    MMCE_FS_RESULT_UNSUPPORTED = 0x02,
    MMCE_FS_RESULT_INVALID = 0x03,
    MMCE_FS_RESULT_BAD_HANDLE = 0x04,
    MMCE_FS_RESULT_ACCESS = 0x05,
    MMCE_FS_RESULT_NOT_FOUND = 0x06,
    MMCE_FS_RESULT_EXISTS = 0x07,
    MMCE_FS_RESULT_NO_SPACE = 0x08,
    MMCE_FS_RESULT_IO_ERROR = 0x09,
    MMCE_FS_RESULT_NAME_TOO_LONG = 0x0a,
    MMCE_FS_RESULT_BAD_CRC = 0x0b,
    MMCE_FS_RESULT_NO_HANDLES = 0x0c,
    MMCE_FS_RESULT_NOT_EMPTY = 0x0d,
    MMCE_FS_RESULT_RANGE = 0x0e,
    MMCE_FS_RESULT_INTERNAL = 0xff,
};

/** @brief OPEN_FILE flags: one access mode, optionally combined with the others. */
enum {
    MMCE_FS_OPEN_READ = 0x00,
    MMCE_FS_OPEN_WRITE = 0x01,
    MMCE_FS_OPEN_READWRITE = 0x02,
    MMCE_FS_OPEN_APPEND = 0x04,
    MMCE_FS_OPEN_CREATE = 0x08,
    MMCE_FS_OPEN_TRUNCATE = 0x10,
    MMCE_FS_OPEN_EXCLUSIVE = 0x20,
};

/** @brief Directory entry types. */
enum { MMCE_FS_TYPE_FILE = 0, MMCE_FS_TYPE_DIRECTORY = 1 };

/** @brief Protocol constants and client limits. */
enum {
    MMCE_FS_PROTOCOL_VERSION = 0x0100,
    /** Read streams arrive in blocks of this size. */
    MMCE_FS_BLOCK_SIZE = 256,
    MMCE_FS_MAX_READ_BLOCKS = 4096,
    /** Largest single read request (1 MiB). */
    MMCE_FS_MAX_READ_REQUEST = MMCE_FS_BLOCK_SIZE * MMCE_FS_MAX_READ_BLOCKS,
    /** Largest single write request. */
    MMCE_FS_MAX_WRITE_TRANSFER = 4096,
    /** Longest path including the NUL. */
    MMCE_FS_MAX_PATH = 240,
    /** Pause between polls. The device already waits up to 1 ms for the
     *  next read block, so a short pause suffices. */
    MMCE_FS_POLL_DELAY_US = 100,
    /** Polls before a staged command is given up (about 200 ms). */
    MMCE_FS_POLL_LIMIT = 2000,
    /** The same for CLOSE_FILE: a written blob of a disc image is only
     *  complete with its checksum, which the device computes over all of it
     *  now (some MB per second). */
    MMCE_FS_CLOSE_POLL_LIMIT = 256000,
};

/** @brief GET_CAPABILITIES reply. */
typedef struct {
    uint16_t version;          /**< MMCE_FS_PROTOCOL_VERSION */
    uint8_t buffer_count;      /**< Read-ahead ring capacity in blocks. */
    uint16_t read_block_size;  /**< Always MMCE_FS_BLOCK_SIZE in 1.0. */
    uint16_t max_read_blocks;  /**< Largest read request in blocks. */
    uint16_t max_transfer;     /**< Largest write request in bytes. */
    uint16_t max_path;         /**< Longest path including the NUL. */
    uint8_t max_handles;       /**< Open file and directory handles. */
    uint8_t flags;             /**< Supported MMCE_FS_OPEN_* flags. */
} mmce_fs_capabilities_t;

/** @brief READ_DIR entry metadata. */
typedef struct {
    uint8_t type;          /**< MMCE_FS_TYPE_FILE or MMCE_FS_TYPE_DIRECTORY */
    uint64_t size;         /**< File size in bytes. */
    uint16_t name_length;  /**< Name length without the NUL. */
} mmce_fs_dir_entry_t;

/* ---- Transfer speed (per connector, no I/O) ---- */

/**
 * @brief Set the reload used after the command header on connector 0 or 1.
 *
 * The header of every command runs at the standard rate (0x88); once the
 * device has acknowledged it, the rest of the selection uses this reload.
 * @param reload Nonzero BAUD reload; 0 restores 0x88. Needs bus set_baud().
 * @note Invalid slots are ignored.
 */
void mmce_fs_set_baud(unsigned slot, uint16_t reload);
/** @brief Reload set by mmce_fs_set_baud(); 0x88 for invalid slots. */
uint16_t mmce_fs_get_baud(unsigned slot);

/**
 * @brief Set how read payloads check the device ACK on connector 0 or 1.
 * @param policy SIO_BLOCK_ACK_EACH (default) or SIO_BLOCK_ACK_LAST (pipeline,
 * see sio_block_ack_t). Headers, metadata and footers always check every ACK.
 * @note Invalid slots and policies are ignored. Change between commands only.
 */
void mmce_fs_set_read_ack(unsigned slot, sio_block_ack_t policy);
/** @brief Policy set by mmce_fs_set_read_ack(); EACH for invalid slots. */
sio_block_ack_t mmce_fs_get_read_ack(unsigned slot);

/** @brief Slowest payload reload at which the fast ACK request is sent. */
#define MMCE_FS_FAST_ACK_MAX_RELOAD 0x20U

/**
 * @brief Ask the device for its short ACK delay on connector 0 or 1.
 *
 * When enabled and the payload reload is #MMCE_FS_FAST_ACK_MAX_RELOAD or
 * faster, the reserved header byte carries 0xA5 instead of 0x00. The device
 * then pulls /ACK 0.5 us instead of 3.2 us after each byte, until deselect.
 * At slower rates 0x00 is always sent, because the short ACK could fall
 * inside the next byte.
 * @note Default off. A device without the feature ignores the request.
 */
void mmce_fs_set_fast_ack(unsigned slot, int enable);
/** @brief Whether the fast ACK request is enabled; 0 for invalid slots. */
int mmce_fs_get_fast_ack(unsigned slot);

/* ---- Session ---- */

/**
 * @brief Cancel a staged command, for example after a transport error.
 * @return MMCE_FS_OK once the device is idle. Open handles stay valid.
 * @note Always runs at the standard rate.
 */
int mmce_fs_abort(const sio_bus_t *bus, unsigned slot);
/**
 * @brief One ABORT transfer, for callers that must not block.
 * @return MMCE_FS_OK when the device is idle, 1 while it is still busy (call
 * again later), or a negative client error.
 */
int mmce_fs_abort_step(const sio_bus_t *bus, unsigned slot);

/**
 * @brief Query the capabilities (GET_CAPABILITIES).
 * @return MMCE_FS_REPLY unless the reply carries the MFS1 magic and a valid
 * frame. Check capabilities->version before using other commands.
 */
int mmce_fs_get_capabilities(const sio_bus_t *bus, unsigned slot,
                             mmce_fs_capabilities_t *capabilities, uint8_t *result);

/* ---- Files ---- */

/**
 * @brief Open a file (OPEN_FILE).
 * @param flags MMCE_FS_OPEN_* flags.
 * @param[out] handle The file handle; valid when the result is OK.
 */
int mmce_fs_open_file(const sio_bus_t *bus, unsigned slot, uint8_t flags,
                      const char *path, uint8_t *handle, uint8_t *result);
/** @brief Close a file handle (CLOSE_FILE). */
int mmce_fs_close_file(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                       uint8_t *result);

/**
 * @brief Read at the file position (READ_FILE) and advance it.
 * @param data Destination of @p requested bytes (at most
 * #MMCE_FS_MAX_READ_REQUEST). Required unless @p requested is 0.
 * @param[out] received Bytes stored; partial on failure.
 * @note A short read ends with result EOF. This is one request without
 * retries; mcfs_read() adds chunking and recovery.
 */
int mmce_fs_read_file(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                      uint8_t *data, uint32_t requested, uint32_t *received,
                      uint8_t *result);

/**
 * @brief Called with each received block of mmce_fs_read_file_stream().
 * @note Runs while the card is selected: it must be quick and must not use
 * the bus or call this library.
 */
typedef void (*mmce_fs_read_sink_t)(void *ctx, const uint8_t *data, uint16_t length);

/**
 * @brief Like mmce_fs_read_file(), but deliver blocks to a callback.
 * @param scratch Required buffer of #MMCE_FS_BLOCK_SIZE bytes, reused per block.
 * @param sink Required callback; @p sink_ctx is passed through.
 */
int mmce_fs_read_file_stream(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                             uint8_t *scratch, uint32_t requested,
                             mmce_fs_read_sink_t sink, void *sink_ctx,
                             uint32_t *received, uint8_t *result);

/**
 * @brief Read at an offset without seeking (READ_AT, optional in 1.0).
 * @param offset Byte offset; offset + requested must not exceed 4 GiB.
 * @return As mmce_fs_read_file(), or MMCE_FS_UNSUPPORTED.
 * @note The device keeps a read-ahead ring per handle, so a request at or
 * just after the previous one can start in the same transfer. The file
 * position is unspecified afterwards: seek before READ_FILE or WRITE_FILE.
 */
int mmce_fs_read_at(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint32_t offset,
                    uint8_t *data, uint32_t requested, uint32_t *received,
                    uint8_t *result);

/**
 * @brief Write at the file position (WRITE_FILE) and advance it.
 * @param data Source of @p requested bytes (at most
 * #MMCE_FS_MAX_WRITE_TRANSFER). Required unless @p requested is 0.
 * @param[out] written Bytes the device accepted, from its final footer;
 * 0 when no valid footer arrived.
 * @warning A failed write may still have changed the file. Never replay a
 * write automatically. Acceptance does not imply power-loss durability.
 */
int mmce_fs_write_file(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                       const uint8_t *data, uint32_t requested, uint32_t *written,
                       uint8_t *result);

/**
 * @brief Move the file position (SEEK_FILE).
 * @param whence 0 = from start, 1 = from current, 2 = from end.
 * @param[out] position The new position when the result is OK, else 0.
 * @note The device reports result RANGE for a negative or overflowing position.
 */
int mmce_fs_seek_file(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                      int64_t offset, uint8_t whence, uint64_t *position,
                      uint8_t *result);

/** @brief Remove a file (REMOVE_FILE). */
int mmce_fs_remove_file(const sio_bus_t *bus, unsigned slot, const char *path,
                        uint8_t *result);
/** @brief Rename or move a file or directory (RENAME). */
int mmce_fs_rename(const sio_bus_t *bus, unsigned slot, const char *source,
                   const char *destination, uint8_t *result);

/* ---- Directories ---- */

/** @brief Create a directory (CREATE_DIR). */
int mmce_fs_create_dir(const sio_bus_t *bus, unsigned slot, const char *path,
                       uint8_t *result);
/** @brief Remove an empty directory (REMOVE_DIR). */
int mmce_fs_remove_dir(const sio_bus_t *bus, unsigned slot, const char *path,
                       uint8_t *result);
/**
 * @brief Open a directory (OPEN_DIR); "" is the root.
 * @param[out] handle The directory handle; valid when the result is OK.
 */
int mmce_fs_open_dir(const sio_bus_t *bus, unsigned slot, const char *path,
                     uint8_t *handle, uint8_t *result);
/**
 * @brief Read the next entry (READ_DIR); result EOF after the last one.
 * @param[out] entry Entry metadata when the result is OK.
 * @param[out] name Receives the NUL-terminated name. Required when
 * @p name_capacity is nonzero.
 * @return MMCE_FS_RANGE when the name was truncated to fit @p name_capacity;
 * the entry is consumed either way.
 */
int mmce_fs_read_dir(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                     mmce_fs_dir_entry_t *entry, char *name, uint16_t name_capacity,
                     uint8_t *result);
/** @brief Close a directory handle (CLOSE_DIR). */
int mmce_fs_close_dir(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                      uint8_t *result);
/**
 * @brief Close every file, directory and disc handle of the device (CLOSE_ALL).
 *
 * Optional: a device without it returns #MMCE_FS_UNSUPPORTED. Call it at
 * startup to release handles an earlier program left open; it also closes
 * handles that other code in this program still holds.
 */
int mmce_fs_close_all(const sio_bus_t *bus, unsigned slot, uint8_t *result);

#endif
