/* SPDX-License-Identifier: MIT */
/**
 * @file mmce_disc.h
 * @brief MMCE disc image commands. EXPERIMENTAL.
 *
 * Mount a single-file disc image (.mmcd, doc/ps1-mmce-image.md) and read
 * its sectors, table of contents, subchannel Q overrides and tagged blobs.
 * Wire format: doc/ps1-mmce-disc.md.
 *
 * @warning Experimental: these commands are part of protocol 1.0 but not of
 * its compatibility promise, and may change in a 1.x release.
 *
 * The calling convention is that of mmce_fs.h. A device without the disc
 * commands rejects them and the call returns #MMCE_FS_UNSUPPORTED with
 * nothing staged.
 */
#ifndef PSX_MMCE_DISC_H
#define PSX_MMCE_DISC_H

#include <stdint.h>

#include "mmce_fs.h"

/** @brief READ_SECTORS formats. */
typedef enum {
    MMCE_FS_SECTOR_DATA = 0,       /**< 2048 bytes: user data (Mode 1, Mode 2 Form 1) */
    MMCE_FS_SECTOR_RAW_NOSYNC = 1, /**< 2340 bytes: header to EDC/ECC (CD mode 0x20) */
    MMCE_FS_SECTOR_RAW = 2,        /**< 2352 bytes: whole sector, also audio */
    MMCE_FS_SECTOR_FORM2 = 3,      /**< 2328 bytes: after the subheader (CD mode 0x10) */
} mmce_fs_sector_format_t;

/** @brief Bytes per sector of a format; 0 for an unknown format. */
uint32_t mmce_fs_sector_size(mmce_fs_sector_format_t format);

/** @brief GET_TOC track types. */
enum { MMCE_FS_TRACK_AUDIO = 0, MMCE_FS_TRACK_MODE1 = 1, MMCE_FS_TRACK_MODE2 = 2 };

/**
 * @brief GET_TOC reply: the summary (track 0) or one track.
 * LBA 0 is MSF 00:02:00, as with libcd's CdPosToInt().
 */
typedef struct {
    uint8_t first; /**< Summary: first track number. Track: MMCE_FS_TRACK_* type. */
    uint8_t last;  /**< Summary: last track number. Track: 0. */
    uint32_t lba;  /**< Summary: lead-out LBA. Track: LBA of INDEX 01. */
} mmce_fs_toc_t;

/** @brief GET_SUBQ reply: one subchannel Q override of the mounted disc. */
typedef struct {
    uint32_t lba;
    /** control/ADR, track, index, relative M S F, 0, absolute M S F (BCD). */
    uint8_t q[10];
    /** Bit 0: the source stored the Q CRC (LSD). */
    uint8_t flags;
    /** Entries in the disc's table; also set on result RANGE. */
    uint16_t count;
} mmce_fs_subq_t;

/** @brief Access modes of mmce_fs_open_disc_blob(). */
enum {
    MMCE_FS_BLOB_READ = 0,    /**< Read only. */
    MMCE_FS_BLOB_REPLACE = 1, /**< Write a new blob; committed by mmce_fs_close_file(). */
    MMCE_FS_BLOB_UPDATE = 2,  /**< Rewrite in place; the size is fixed. */
};

/**
 * @brief Mount a disc image (OPEN_DISC).
 * @param[out] handle The disc handle when the result is OK. File and
 * directory commands reject it; it counts against max_handles.
 * @note One disc can be mounted at a time; a second one reports NO_HANDLES.
 */
int mmce_fs_open_disc(const sio_bus_t *bus, unsigned slot, const char *image_path,
                      uint8_t *handle, uint8_t *result);

/**
 * @brief Unmount a disc (CLOSE_DISC). This ends its blob views; blobs opened
 * with MMCE_FS_BLOB_REPLACE and not yet closed are discarded.
 */
int mmce_fs_close_disc(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                       uint8_t *result);

/**
 * @brief Read the table of contents (GET_TOC, one transfer).
 * @param track 0 for the summary, 1 to 99 for one track (binary, not BCD).
 * @param[out] toc The reply when the result is OK, else zeros. Result RANGE:
 * no such track.
 */
int mmce_fs_get_toc(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint8_t track,
                    mmce_fs_toc_t *toc, uint8_t *result);

/**
 * @brief Read entry @p index of the subchannel Q table (GET_SUBQ, one transfer).
 * @param[out] subq The entry when the result is OK; count is also set on
 * result RANGE (index past the end). Zeros otherwise.
 */
int mmce_fs_get_subq(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint16_t index,
                     mmce_fs_subq_t *subq, uint8_t *result);

/**
 * @brief Look up the Q override of one sector (GET_SUBQ_AT, one transfer).
 * @param[out] loc The 8 CdlGetlocP bytes (track, index, relative M S F,
 * absolute M S F) when the result is OK, else zeros. Result NOT_FOUND: the
 * sector has no override.
 * @note Answered even while a read is staged.
 */
int mmce_fs_get_subq_at(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint32_t lba,
                        uint8_t loc[8], uint8_t *result);

/**
 * @brief Read @p count sectors from @p lba (READ_SECTORS).
 * @param data Required; receives count * mmce_fs_sector_size(format) bytes,
 * at most #MMCE_FS_MAX_READ_REQUEST.
 * @param[out] received Bytes stored; partial on failure.
 * @note A request may cross tracks. A read that reaches the lead-out returns
 * the readable part with result EOF.
 */
int mmce_fs_read_sectors(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint32_t lba,
                         uint16_t count, mmce_fs_sector_format_t format, uint8_t *data,
                         uint32_t *received, uint8_t *result);

/**
 * @brief Open a view on a tagged blob of the mounted image (OPEN_DISC_BLOB).
 * @param tag Four bytes, e.g. "XAPP". "SECT" is the sector data (read only).
 * @param access MMCE_FS_BLOB_*.
 * @param[out] handle A file handle for the read, write, seek, read-at and
 * close-file calls. Views do not count against max_handles; a disc has at
 * most 4, of which one may write.
 */
int mmce_fs_open_disc_blob(const sio_bus_t *bus, unsigned slot, uint8_t disc,
                           const char tag[4], uint8_t access, uint8_t *handle,
                           uint8_t *result);

#endif
