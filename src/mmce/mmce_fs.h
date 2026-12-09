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
 *
 * Optional parts of protocol 1.0 (doc/ps1-mmce-fs.md): positionless reads
 * (READ_AT), the fast ACK request and, EXPERIMENTAL (may change in a 1.x
 * release, doc/ps1-mmce-disc.md), disc images (OPEN_DISC, GET_TOC,
 * READ_SECTORS, CLOSE_DISC, GET_SUBQ, OPEN_DISC_BLOB). A device without one
 * rejects it at the reserved header byte; the call then returns
 * MMCE_FS_UNSUPPORTED without side effects, and the client may fall back.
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
    /** The device rejected the subcommand (terminal FF at the reserved header
     * byte): an extension the firmware does not implement. Nothing was staged. */
    MMCE_FS_UNSUPPORTED = -5,
    /** A custom bus could not take the SIO right now (its select returned this
     * value) and nothing was transferred; retry later. sio_bus_default() never
     * returns it. */
    MMCE_FS_BUSY = -16,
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

/** @brief Fastest reload at which the fast ACK request is sent. */
#define MMCE_FS_FAST_ACK_MAX_RELOAD 0x20U
/** @brief Request the device's short ACK delay on connector 0/1.
 * @param enable Nonzero sends the fast ACK request (0xA5 instead of 0x00 in the
 * reserved header byte) in every selection that runs at a payload reload of
 * MMCE_FS_FAST_ACK_MAX_RELOAD or faster (mmce_fs_set_baud). The device then
 * pulls /ACK 0.5 us instead of 3.2 us after each byte for the rest of that
 * selection; every deselect restores the stock timing. Slower reloads always
 * send 0x00: there the shortened ACK could fall inside the byte.
 * @note Firmware without the feature ignores the value (no fallback needed).
 * Default off; invalid slots are ignored. Performs no hardware I/O. */
void mmce_fs_set_fast_ack(unsigned slot, int enable);
/** @brief Whether the fast ACK request is enabled; invalid slots return 0. */
int mmce_fs_get_fast_ack(unsigned slot);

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
/** @brief One ABORT transaction, for callers that must not block.
 * @return MMCE_FS_OK when the device is idle, 1 while it still answers BUSY
 * (call again later), or a negative client error (MMCE_FS_BUSY: bus not taken). */
int mmce_fs_abort_step(const mc_link_t *link, unsigned slot);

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
/**
 * @brief Positionless read of at most MMCE_FS_MAX_READ_REQUEST bytes at offset.
 * @param offset Byte offset; offset + requested must not exceed 4 GiB.
 * @param data Required for nonzero requested.
 * @param[out] received Optional count, zero initially and partial on failure.
 * @return As mmce_fs_read_file; MMCE_FS_UNSUPPORTED on firmware without READ_AT.
 * @note One transaction instead of SEEK_FILE + READ_FILE. The device keeps a
 * read-ahead ring per handle: a request at or shortly after the previous one
 * starts streaming in the same transfer. The handle's file position is
 * unspecified afterwards; seek before using READ_FILE or WRITE_FILE on it.
 */
int mmce_fs_read_at(const mc_link_t *link, unsigned slot, uint8_t handle, uint32_t offset,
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

/* ---- Disc image commands, EXPERIMENTAL (doc/ps1-mmce-disc.md) ---- */

/** @brief READ_SECTORS formats and their bytes per sector. */
typedef enum {
    MMCE_FS_SECTOR_DATA = 0,       /**< 2048: user data (MODE1 / MODE2 Form 1) */
    MMCE_FS_SECTOR_RAW_NOSYNC = 1, /**< 2340: header..EDC/ECC, CD mode 0x20 */
    MMCE_FS_SECTOR_RAW = 2,        /**< 2352: whole sector, also audio */
    MMCE_FS_SECTOR_FORM2 = 3,      /**< 2328: subheader excluded, CD mode 0x10 */
} mmce_fs_sector_format_t;
/** @brief Bytes per sector of a format; 0 for an unknown format. */
uint32_t mmce_fs_sector_size(mmce_fs_sector_format_t format);

/** @brief GET_TOC track types. */
enum { MMCE_FS_TRACK_AUDIO = 0, MMCE_FS_TRACK_MODE1 = 1, MMCE_FS_TRACK_MODE2 = 2 };

/** @brief GET_TOC reply. LBA 0 is MSF 00:02:00 (libcd CdPosToInt). */
typedef struct {
    uint8_t first; /**< Summary: first track number. Track: type (MMCE_FS_TRACK_*). */
    uint8_t last;  /**< Summary: last track number. Track: 0. */
    uint32_t lba;  /**< Summary: lead-out LBA. Track: INDEX 01 LBA. */
} mmce_fs_toc_t;

/**
 * @brief Mount a single-file disc image (.mmcd, doc/ps1-mmce-image.md).
 * @param[out] handle Disc handle, valid on device success. Disc handles are
 * rejected by the file and directory calls and count against max_handles.
 * @return MMCE_FS_UNSUPPORTED on firmware without the disc extension.
 * @note One disc can be mounted at a time (a second open reports NO_HANDLES).
 */
int mmce_fs_open_disc(const mc_link_t *link, unsigned slot, const char *image_path,
                      uint8_t *handle, uint8_t *result);
/** Access modes of mmce_fs_open_disc_blob. */
enum { MMCE_FS_BLOB_READ = 0, MMCE_FS_BLOB_REPLACE = 1, MMCE_FS_BLOB_UPDATE = 2 };
/**
 * @brief Open a view on a tagged blob of the mounted image (OPEN_DISC_BLOB).
 * @param tag Four bytes, e.g. "PV2P"; "SECT" is the sector data (read only).
 * @param access MMCE_FS_BLOB_READ, _REPLACE (new blob, committed by
 * mmce_fs_close_file) or _UPDATE (in place, fixed size).
 * @param[out] handle A file handle for read/write/seek/read_at/close_file. Views
 * do not count against max_handles (at most 4 per disc).
 * @return MMCE_FS_UNSUPPORTED on firmware without blob views.
 */
int mmce_fs_open_disc_blob(const mc_link_t *link, unsigned slot, uint8_t disc, const char tag[4],
                           uint8_t access, uint8_t *handle, uint8_t *result);
/** @brief Unmount a disc handle (ends its blob views; uncommitted blobs are discarded). */
int mmce_fs_close_disc(const mc_link_t *link, unsigned slot, uint8_t handle,
                       uint8_t *result);
/**
 * @brief Read the table of contents of a mounted disc (one selection, no POLL).
 * @param track 0 for the summary, 1..99 for one track (binary, not BCD).
 * @param[out] toc Optional; zeroed on a device error. RANGE: no such track.
 */
int mmce_fs_get_toc(const mc_link_t *link, unsigned slot, uint8_t handle, uint8_t track,
                    mmce_fs_toc_t *toc, uint8_t *result);
/** One subchannel Q override of a mounted disc (GET_SUBQ, ps1-mmce-disc.md). */
typedef struct {
    uint32_t lba;
    uint8_t q[10];   /* control/ADR, track, index, rel M S F, 0, abs M S F (BCD) */
    uint8_t flags;   /* bit 0: CRC was stored in the source (LSD) */
    uint16_t count;  /* entries in the disc's table (also set on RANGE) */
} mmce_fs_subq_t;
/**
 * @brief Read override entry index of a mounted disc's subchannel table
 * (the Q table in the image header; one selection, no POLL).
 * @param[out] subq Optional; count is valid on OK and RANGE (index past the end).
 * @return MMCE_FS_UNSUPPORTED on firmware without GET_SUBQ.
 */
int mmce_fs_get_subq(const mc_link_t *link, unsigned slot, uint8_t handle, uint16_t index,
                     mmce_fs_subq_t *subq, uint8_t *result);
/**
 * @brief Look up the override for one sector (GET_SUBQ_AT, ps1-mmce-disc.md).
 * @param[out] loc Optional; the 8 CdlGetlocP bytes (track, index, relative
 * M S F, absolute M S F) on OK, zeros otherwise (NOT_FOUND: no override).
 * The device answers from the mounted table even while a read is staged.
 * @return MMCE_FS_UNSUPPORTED on firmware without GET_SUBQ_AT.
 */
int mmce_fs_get_subq_at(const mc_link_t *link, unsigned slot, uint8_t handle, uint32_t lba,
                        uint8_t loc[8], uint8_t *result);
/**
 * @brief Read count sectors starting at lba in the given format.
 * @param data Required; receives count * mmce_fs_sector_size(format) bytes,
 * at most MMCE_FS_MAX_READ_REQUEST.
 * @param[out] received Optional byte count, partial on failure.
 * @note A request may cross track and file boundaries. A read reaching the
 * lead-out returns the readable prefix with device EOF.
 */
int mmce_fs_read_sectors(const mc_link_t *link, unsigned slot, uint8_t handle, uint32_t lba,
                         uint16_t count, mmce_fs_sector_format_t format, uint8_t *data,
                         uint32_t *received, uint8_t *result);

#endif
/* SPDX-License-Identifier: MIT */
