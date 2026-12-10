/* SPDX-License-Identifier: MIT */
/**
 * @file mcfs.h
 * @brief Stateful MMCE filesystem API on top of mmce_fs.h.
 *
 * Splits reads and writes into requests the device accepts, checks paths
 * against the device limit, and expresses directory and stat operations
 * with plain path strings.
 *
 * Return values: 0 on success, a negative client error (MMCE_FS_* or
 * #MCFS_NOT_READY), or a positive device result (MMCE_FS_RESULT_*, for
 * example MMCE_FS_RESULT_EOF or MMCE_FS_RESULT_NOT_FOUND).
 *
 * A context borrows its bus. Calls are synchronous and allocation-free and
 * need exclusive use of the bus. Call mcfs_init() again after a card or
 * channel switch or a device reset.
 */
#ifndef PSX_MMCE_MCFS_H
#define PSX_MMCE_MCFS_H

#include <stdint.h>

#include "mmce_fs.h"
#include "sio/transport.h"

/** @brief Origins of mcfs_seek(). */
enum { MCFS_SEEK_SET = 0, MCFS_SEEK_CUR = 1, MCFS_SEEK_END = 2 };

/** @brief Longest path (and so name) including the NUL. */
enum { MCFS_NAME_MAX = MMCE_FS_MAX_PATH };

/** @brief A call was made before a successful mcfs_init(). */
enum { MCFS_NOT_READY = -6 };

/**
 * @brief Caller-owned context. Read the fields, but change them only
 * through the functions below.
 */
typedef struct mcfs {
    const sio_bus_t *bus;
    unsigned slot;
    mmce_fs_capabilities_t caps;
    int ready;                 /**< 1 after a successful mcfs_init(). */
    uint16_t reload;           /**< Payload reload of reads and writes. */
    sio_block_ack_t read_ack;  /**< ACK policy of read payloads. */
    int fallback;              /**< Retry failed reads at a slower speed. */
} mcfs_t;

/** @brief An open file. */
typedef struct {
    uint8_t handle;
} mcfs_file_t;

/**
 * @brief An open directory. After mcfs_readdir() it also holds the current
 * entry.
 */
typedef struct {
    uint8_t handle;
    char name[MCFS_NAME_MAX];
    uint8_t type;   /**< MMCE_FS_TYPE_* */
    uint64_t size;
} mcfs_dir_t;

/** @brief Result of mcfs_stat(). */
typedef struct {
    uint8_t type;   /**< MMCE_FS_TYPE_* */
    uint64_t size;
} mcfs_stat_t;

/**
 * @brief Query and check the capabilities on connector 0 or 1.
 *
 * Starts at the standard speed (reload 0x88, ACK EACH, fallback on).
 * @return 0, a client error, or MMCE_FS_RESULT_UNSUPPORTED for a protocol
 * version other than 1.0. Until it succeeds, other calls return
 * #MCFS_NOT_READY.
 */
int mcfs_init(mcfs_t *fs, const sio_bus_t *bus, unsigned slot);

/**
 * @brief Set the speed of file payloads.
 *
 * Commands and metadata always run at the standard rate. Reads and writes
 * switch to @p reload after the command header; reads use @p read_ack for
 * their payload, writes always check every ACK.
 * @param reload 2 to 0x88; odd values are rounded down to the equivalent
 * even divider.
 * @param read_ack SIO_BLOCK_ACK_EACH or SIO_BLOCK_ACK_LAST (pipeline).
 * @param fallback Nonzero (the default): a read request that fails with a
 * transport or reply error is aborted and its starting position restored;
 * then it is sent again one step slower (pipeline -> ACK EACH, then reload
 * + 2 up to 0x88), as long as a slower step is left. The slower setting
 * stays in the context. Zero: one attempt, the failure is reported as is
 * (for calibration). Writes are never retried.
 * @return 0, #MCFS_NOT_READY or MMCE_FS_ARGUMENT.
 */
int mcfs_set_speed(mcfs_t *fs, uint16_t reload, sio_block_ack_t read_ack, int fallback);

/** @brief Open a file with MMCE_FS_OPEN_* flags. */
int mcfs_open(mcfs_t *fs, const char *path, unsigned mode, mcfs_file_t *file);
/**
 * @brief Close a file.
 * @note The handle is released on result OK, BAD_HANDLE or IO_ERROR, and
 * kept on a client error, when it is unknown whether the device closed it.
 */
int mcfs_close(mcfs_t *fs, mcfs_file_t *file);

/**
 * @brief Read and advance the file position.
 * @param data Required unless @p length is 0.
 * @param[out] received Optional; bytes stored, also on failure and EOF.
 * @return 0, a client error, or a device result such as EOF.
 * @note With fallback, a failed request counts no bytes: the position is
 * restored to its start. Corruption without a protocol error is not
 * detected; validate the data where it matters.
 */
int mcfs_read(mcfs_t *fs, mcfs_file_t *file, void *data, uint32_t length,
              uint32_t *received);

/**
 * @brief Write and advance the file position.
 * @param data Required unless @p length is 0.
 * @param[out] written Optional; bytes the device accepted. On failure the
 * uncertain current request is not counted.
 * @warning Never replay a failed write automatically. Acceptance does not
 * imply power-loss durability.
 */
int mcfs_write(mcfs_t *fs, mcfs_file_t *file, const void *data, uint32_t length,
               uint32_t *written);

/**
 * @brief Move the file position by a signed offset from an MCFS_SEEK_* origin.
 * @note The device reports MMCE_FS_RESULT_RANGE for a negative or
 * overflowing position.
 */
int mcfs_seek(mcfs_t *fs, mcfs_file_t *file, int64_t offset, unsigned whence);
/** @brief Get the file position. */
int mcfs_tell(mcfs_t *fs, mcfs_file_t *file, uint64_t *position);

/** @brief Open a directory; "" is the root. */
int mcfs_opendir(mcfs_t *fs, const char *path, mcfs_dir_t *dir);
/** @brief Read the next entry into dir; MMCE_FS_RESULT_EOF after the last one. */
int mcfs_readdir(mcfs_t *fs, mcfs_dir_t *dir);
/** @brief Close a directory. The handle is released as in mcfs_close(). */
int mcfs_closedir(mcfs_t *fs, mcfs_dir_t *dir);

/**
 * @brief Get the type and size of a path; "" is the root.
 * @note Scans the parent directory.
 * @return MMCE_FS_RESULT_NOT_FOUND if there is no such entry.
 */
int mcfs_stat(mcfs_t *fs, const char *path, mcfs_stat_t *stat);
/** @brief Remove a file. */
int mcfs_unlink(mcfs_t *fs, const char *path);
/** @brief Create a directory. */
int mcfs_mkdir(mcfs_t *fs, const char *path);
/** @brief Remove an empty directory. */
int mcfs_rmdir(mcfs_t *fs, const char *path);
/** @brief Rename or move a file or directory. */
int mcfs_rename(mcfs_t *fs, const char *source, const char *destination);

#endif
