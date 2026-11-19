#ifndef MMCE_FS_H
#define MMCE_FS_H

/**
 * @file
 * @brief Portable staged MMCE filesystem commands (0x28, magic "MFS1").
 * @note Pass sio_bus_default() for hardware or a borrowed custom SIO bus.
 * Required callbacks are select/xfer/deselect; wait_us provides poll cadence.
 * No allocator or BIOS driver is required. Calls are synchronous/non-reentrant.
 * Every successful selection is released on success or transfer failure.
 * @return Command functions return MMCE_FS_OK when the wire transaction
 * succeeds, even when the separate device result reports an error/EOF. Negative
 * returns indicate client/framing/transport failure; output data may be partial.
 * Optional result outputs may be NULL. Paths must be NUL-terminated and fit
 * MMCE_FS_MAX_PATH (including NUL); device capability limits may be smaller.
 *
 * The device never performs SD-card I/O inside a transfer: filesystem work
 * answers BUSY (0xf0) and finishes in later transfers. The read stream may
 * briefly wait for an already-buffered next block. This client drives the
 * FS_POLL (0x0d) loop between transfers.
 */
#include <stddef.h>
#include <stdint.h>

#include "sio/transport.h"

/** @brief Client errors; distinct from device result codes. */
enum {
    MMCE_FS_OK = 0,
    MMCE_FS_TRANSPORT = -1,
    MMCE_FS_REPLY = -2,
    MMCE_FS_ARGUMENT = -3,
    MMCE_FS_RANGE = -4,
};

/** @brief Device operation results, returned separately from client errors. */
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

/** @brief Open access mode and combinable creation/append flags. */
enum {
    /* Access is the device's 2-bit field: 0 = read-only, 1 = write-only,
       2 = read/write. MMCE_FS_OPEN_READ is the all-zero access mode. */
    MMCE_FS_OPEN_READ = 0x00,
    MMCE_FS_OPEN_WRITE = 0x01,
    MMCE_FS_OPEN_READWRITE = 0x02,
    MMCE_FS_OPEN_APPEND = 0x04,
    MMCE_FS_OPEN_CREATE = 0x08,
    MMCE_FS_OPEN_TRUNCATE = 0x10,
    MMCE_FS_OPEN_EXCLUSIVE = 0x20,
};

enum { MMCE_FS_TYPE_FILE = 0, MMCE_FS_TYPE_DIRECTORY = 1 };
/* Poll cadence and budget for staged operations. */
enum {
    /* Core 1 already waits up to 1 ms for an interchunk buffer before it
       falls back to POLL. Avoid adding another full millisecond at that
       boundary, while keeping the same total 200 ms operation budget. */
    MMCE_FS_POLL_DELAY_US = 100,
    MMCE_FS_POLL_LIMIT = 2000,
};

enum {
    MMCE_FS_PROTOCOL_VERSION = 0x0100, /**< Initial MFS1 1.0, including 64-bit seeks/sizes. */
    MMCE_FS_BLOCK_SIZE = 256,
    MMCE_FS_MAX_READ_BLOCKS = 4096,
    MMCE_FS_MAX_READ_REQUEST = MMCE_FS_BLOCK_SIZE * MMCE_FS_MAX_READ_BLOCKS,
    MMCE_FS_MAX_WRITE_TRANSFER = 4096,
    MMCE_FS_MAX_PATH = 240, /* incl. terminating NUL */
};

/** @brief MFS1 capabilities decoded from the big-endian wire reply. */
typedef struct {
    uint16_t version;
    uint8_t buffer_count;
    uint16_t read_block_size;
    uint16_t max_read_blocks;
    uint16_t max_transfer; /* maximum WRITE_FILE request */
    uint16_t max_path;
    uint8_t max_handles;
    uint8_t flags; /* supported open-flag mask */
} mmce_fs_capabilities_t;

/** @brief Directory metadata; name_length excludes its terminating NUL. */
typedef struct {
    uint8_t type;
    uint64_t size;
    uint16_t name_length;
} mmce_fs_dir_entry_t;

/** @brief Set the per-slot volatile payload BAUD reload.
 * @param slot Connector 0/1; other slots are ignored.
 * @param reload Nonzero full-width reload; zero restores 0x88.
 * @note Used after a command-0x28 header is acknowledged. The initial
 * card-selection/header bytes always use the standard link rate.
 * This setter performs no hardware I/O. */
void mmce_fs_set_baud(unsigned slot, uint16_t reload);
/** @brief Get configured payload reload; invalid slots return 0x88. */
uint16_t mmce_fs_get_baud(unsigned slot);

/** @brief Configure ACK checking for read-file payloads on connector 0/1.
 * @param policy SIO_BLOCK_ACK_EACH (default), SIO_BLOCK_ACK_NONE, or
 * SIO_BLOCK_ACK_LAST; other values
 * and invalid slots are ignored.
 * @note Headers, metadata, availability and footers still check ACK normally.
 * NONE consumes each RX reply before sending the next byte, without requesting
 * payload ACK IRQ waits. ACK settling/release is retained at block boundaries.
 * LAST requests the transport's two-byte pipeline, with block-end ACK settling
 * rather than per-byte ACK IRQ validation. Transports without receive_block
 * fall back to serial exchanges with an ACK check on the final payload byte.
 * Change only between operations; restore EACH after experimental comparisons. */
void mmce_fs_set_read_ack(unsigned slot, sio_block_ack_t policy);
/** @brief Get read-payload policy; invalid slots return SIO_BLOCK_ACK_EACH. */
sio_block_ack_t mmce_fs_get_read_ack(unsigned slot);

/** @brief Reset repoll counts and read timing diagnostics.
 * @note Counts full, non-final read blocks whose zero availability byte required a
 * later FS_POLL transfer. Initial BUSY polls and EOF/footer polls are excluded. */
void mmce_fs_read_stats_reset(void);
/** @brief Return full-block repolls accumulated since reset. */
uint32_t mmce_fs_read_repolls(void);

/** @brief Read timing totals in CPU/8 ticks.
 * @note Sampled once per read and for the first consecutive block
 * boundary in that read. Only links with ticks32 contribute samples. */
typedef struct {
    uint32_t command_to_data_ticks;
    uint32_t command_samples;
    uint32_t block_gap_ticks;
    uint32_t block_gap_samples;
} mmce_fs_read_timing_t;
/** @brief Copy read timing totals; NULL is ignored. Omitted in loader-only builds. */
void mmce_fs_read_timing_get(mmce_fs_read_timing_t* timing);

/** @brief Cancel a staged operation after a framing/transport failure.
 * @note Uses the standard-speed command header and does not invalidate open handles. */
int mmce_fs_abort(const mc_link_t *link, unsigned slot);

/** @brief Query and validate MFS1 capabilities; capabilities/result are optional. */
int mmce_fs_get_capabilities(const mc_link_t *link, unsigned slot,
                             mmce_fs_capabilities_t *capabilities, uint8_t *result);
/** @brief Open a file; flags are MMCE_FS_OPEN_*; optional handle is valid on device success. */
int mmce_fs_open_file(const mc_link_t *link, unsigned slot, uint8_t flags,
                      const char *path, uint8_t *handle, uint8_t *result);
/** @brief Close a device file handle through staged polling. */
int mmce_fs_close_file(const mc_link_t *link, unsigned slot, uint8_t handle,
                       uint8_t *result);
/**
 * @brief Read at most MMCE_FS_MAX_READ_REQUEST bytes in one streamed request.
 * @param data Required for nonzero requested; caller supplies requested bytes.
 * @param[out] received Optional count, zero initially and partial on failure.
 * @note A successful transaction may return device EOF with a short read.
 * This is one explicit request; use mcfs_read() from a configured mcfs_init()
 * context for position-preserving automatic failover.
 */
int mmce_fs_read_file(const mc_link_t *link, unsigned slot, uint8_t handle,
                       uint8_t *data, uint32_t requested, uint32_t *received, uint8_t *result);
/** @brief Consume a received block before its scratch buffer is reused.
 * @note Streams a single READ_FILE request into caller-provided 256-byte scratch
 * space. The sink runs while the card is selected and must not use SIO. */
typedef void (*mmce_fs_read_sink_t)(void *ctx, const uint8_t *data, uint16_t length);
/**
 * @brief Stream one read using required 256-byte scratch and sink callback.
 * @param sink_ctx Borrowed callback context.
 * @param[out] received Optional count, zero initially and partial on failure.
 * @note Sink runs with SIO selected and must not use SIO or reenter the library.
 */
int mmce_fs_read_file_stream(const mc_link_t *link, unsigned slot, uint8_t handle,
                             uint8_t *scratch, uint32_t requested, mmce_fs_read_sink_t sink,
                              void *sink_ctx, uint32_t *received, uint8_t *result);
/**
 * @brief Write at most MMCE_FS_MAX_WRITE_TRANSFER bytes through staged polling.
 * @param data Required when requested is nonzero.
 * @param[out] written Optional storage-accepted count from a validated final footer.
 * Zero when no valid footer was received; transport failure can still have side
 * effects. Never retry writes automatically, and do not infer power-loss durability.
 */
int mmce_fs_write_file(const mc_link_t *link, unsigned slot, uint8_t handle,
                        const uint8_t *data, uint32_t requested, uint32_t *written, uint8_t *result);
/**
 * @brief Seek with a signed 64-bit big-endian wire offset; whence 0=start, 1=current, 2=end.
 * @param[out] position Optional resulting unsigned 64-bit position, valid on device success.
 * @pre Device implements MMCE_FS_PROTOCOL_VERSION (MFS1 1.0).
 */
int mmce_fs_seek_file(const mc_link_t *link, unsigned slot, uint8_t handle,
                       int64_t offset, uint8_t whence, uint64_t *position, uint8_t *result);
/** @brief Remove a file at path. */
int mmce_fs_remove_file(const mc_link_t *link, unsigned slot, const char *path,
                         uint8_t *result);
/** @brief Create a directory at path. */
int mmce_fs_create_dir(const mc_link_t *link, unsigned slot, const char *path,
                        uint8_t *result);
/** @brief Remove an empty directory at path. */
int mmce_fs_remove_dir(const mc_link_t *link, unsigned slot, const char *path,
                        uint8_t *result);
/** @brief Rename source to destination with device filesystem semantics. */
int mmce_fs_rename(const mc_link_t *link, unsigned slot, const char *source,
                    const char *destination, uint8_t *result);
/** @brief Open directory path (empty string means root); handle is optional. */
int mmce_fs_open_dir(const mc_link_t *link, unsigned slot, const char *path,
                      uint8_t *handle, uint8_t *result);
/**
 * @brief Read the next directory entry or return device EOF.
 * @param[out] entry Optional metadata, valid on device success.
 * @param[out] name Required buffer when name_capacity is nonzero; NUL-terminated.
 * @param name_capacity Storage including NUL; consumes the full wire name even
 * when truncated, returning MMCE_FS_RANGE for an undersized buffer.
 */
int mmce_fs_read_dir(const mc_link_t *link, unsigned slot, uint8_t handle,
                     mmce_fs_dir_entry_t *entry, char *name, uint16_t name_capacity,
                      uint8_t *result);
/** @brief Close a device directory handle. */
int mmce_fs_close_dir(const mc_link_t *link, unsigned slot, uint8_t handle,
                      uint8_t *result);

#endif
/* SPDX-License-Identifier: MIT */
