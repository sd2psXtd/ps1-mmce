#ifndef MCFS_H
#define MCFS_H

/**
 * @file
 * @brief Stateful MMCE filesystem API over staged MFS1 commands.
 *
 * Hides the device limits from callers: reads and writes are chunked to the
 * device's max transfer size, paths honor the reported device limit, seeks
 * take native 64-bit wire offsets, and directory/stat operations
 * are expressed with plain path strings.
 *
 * Error convention: 0 = success, negative = client error (MMCE_FS_*),
 * positive = device result code (MMCE_FS_RESULT_*).
 * @note Borrows a SIO bus for its lifetime. Calls are synchronous, allocation-free,
 * and require exclusive ownership. Initialize first and reinitialize after a
 * device/card switch or reset. Output counts may be partial on failure/EOF.
 */
#include <stdint.h>

#include "mmce/mmce_fs.h"
#include "sio/transport.h"

enum { MCFS_SEEK_SET = 0, MCFS_SEEK_CUR = 1, MCFS_SEEK_END = 2 };

/* Longest path (and therefore name) the protocol carries, including NUL. */
enum { MCFS_NAME_MAX = MMCE_FS_MAX_PATH };

typedef mmce_fs_capabilities_t mcfs_caps_t;

/** @brief Caller-owned context and cached capabilities. */
typedef struct mcfs {
    const mc_link_t *link;
    unsigned slot;
    mcfs_caps_t caps;
    int ready; /* 1 after a successful mcfs_init */
    uint16_t read_reload; /**< Preferred read reload; metadata stays at 0x88. */
    sio_block_ack_t read_ack; /**< Preferred payload policy, updated after recovery. */
    int adaptive; /**< Configured initialization enables position-preserving retries. */
    int config_loaded; /**< 1 when a valid .mmceps1/config.ini was loaded. */
} mcfs_t;

typedef struct {
    uint8_t handle;
} mcfs_file_t;

/* An open directory. Also the readdir result: after mcfs_readdir, name,
   type and size describe the current entry. */
typedef struct {
    uint8_t handle;
    char name[MCFS_NAME_MAX];
    uint8_t type;
    uint64_t size;
} mcfs_dir_t;

typedef struct {
    uint8_t type;
    uint64_t size;
} mcfs_stat_t;

/** @brief Initialize at 0x88/ACK EACH and load .mmceps1/config.ini on connector 0/1.
 * @note Missing or malformed configuration uses conservative defaults. Supports
 * [sio] factor=1, reload=2..0x88, and read_mode=pipeline/no_ack/ack_each.
 * Odd reloads are normalized down to the equivalent even divider. Configuration
 * is read and closed at standard speed before applying the preferred read policy.
 * @note Pass sio_bus_default() for hardware. All other calls fail with
 * MCFS_NOT_READY (-5) until this succeeds. Requires MFS1 1.0; other versions
 * return MMCE_FS_RESULT_UNSUPPORTED before any file commands. */
int mcfs_init(mcfs_t *fs, const mc_link_t *link, unsigned slot);
/** @brief Query capabilities without config loading or automatic read retries.
 * @note Uses the explicit per-slot mmce_fs_set_baud/read_ack settings. Intended
 * for calibration, protocol diagnostics, and callers managing their own recovery. */
int mcfs_init_raw(mcfs_t *fs, const mc_link_t *link, unsigned slot);

/** @brief Open nonempty path with MMCE_FS_OPEN_* flags into required file. */
int mcfs_open(mcfs_t *fs, const char *path, unsigned mode, mcfs_file_t *file);
/** @brief Close file; retain its handle on an ambiguous negative client error.
 * @note Validated OK, BAD_HANDLE or IO_ERROR releases the handle. */
int mcfs_close(mcfs_t *fs, mcfs_file_t *file);
/**
 * @brief Read using capability-bounded requests and advance the file position.
 * @param data Required for nonzero length; zero length is a no-op.
 * @param[out] received Optional count, zero initially, partial on failure/EOF.
 * @return Zero, negative client error, or positive device result including EOF.
 * @note Configured contexts retry transport/framing failures in order: pipeline,
 * serial NO ACK, ACK EACH, then reload +2 (up to 0x88), restarting the mode order.
 * Recovery aborts, restores the request's starting offset at standard speed, and
 * issues a NEW READ_FILE command. Failed attempt bytes are overwritten, not added
 * to received. Successful fallback settings remain in this context, not on disk.
 * Device errors/EOF are not retried. Raw contexts retain one-attempt semantics.
 * Payload corruption without a protocol error requires caller-side validation.
 */
int mcfs_read(mcfs_t *fs, mcfs_file_t *file, void *data, uint32_t length,
              uint32_t *received);
/**
 * @brief Write using capability-bounded requests and advance the file position.
 * @param data Required for nonzero length; zero length is a no-op.
 * @param[out] written Optional count, zero initially; sums validated storage
 * acceptance footers. On failure it excludes the uncertain current request.
 * @note Acceptance does not guarantee persistence after power loss. Never
 * automatically replay an interrupted write.
 */
int mcfs_write(mcfs_t *fs, mcfs_file_t *file, const void *data, uint32_t length,
               uint32_t *written);
/**
 * @brief Seek with a signed 64-bit offset and MCFS_SEEK_* origin in one wire request.
 * @note The device validates the resulting position and reports RANGE on overflow
 * or a negative position. Absolute offsets and automatic recovery support 0..INT64_MAX.
 */
int mcfs_seek(mcfs_t *fs, mcfs_file_t *file, int64_t offset, unsigned whence);
/** @brief Store current position in required position. */
int mcfs_tell(mcfs_t *fs, mcfs_file_t *file, uint64_t *position);

/** @brief Open directory into required dir; empty path means root. */
int mcfs_opendir(mcfs_t *fs, const char *path, mcfs_dir_t *dir);
/** @brief Update dir's current entry on success; EOF is a positive return. */
int mcfs_readdir(mcfs_t *fs, mcfs_dir_t *dir);
/** @brief Close directory; retain its handle on ambiguous negative errors.
 * @note Validated OK, BAD_HANDLE or IO_ERROR releases the handle. */
int mcfs_closedir(mcfs_t *fs, mcfs_dir_t *dir);

/** @brief Look up required metadata by scanning parent; empty path means root. */
int mcfs_stat(mcfs_t *fs, const char *path, mcfs_stat_t *stat);
/** @brief Remove file at nonempty path. */
int mcfs_unlink(mcfs_t *fs, const char *path);
/** @brief Create directory at nonempty path. */
int mcfs_mkdir(mcfs_t *fs, const char *path);
/** @brief Remove empty directory at nonempty path. */
int mcfs_rmdir(mcfs_t *fs, const char *path);
/** @brief Rename nonempty source to nonempty destination. */
int mcfs_rename(mcfs_t *fs, const char *source, const char *destination);

enum {
    MCFS_NOT_READY = -5, /* mcfs_init not called / failed */
};

#endif
/* SPDX-License-Identifier: MIT */
