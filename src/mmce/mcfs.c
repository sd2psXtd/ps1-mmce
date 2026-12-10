/* SPDX-License-Identifier: MIT */
/**
 * @file mcfs.c
 * @brief Stateful filesystem API: handles, chunking, speed and read recovery.
 */
#include "mcfs.h"

enum { STANDARD_RELOAD = 0x88, NO_HANDLE = 0xff };

/** @brief Fold a client error and a device result into one return value. Call
 *  the command first and pass its error: an argument list that both calls the
 *  command and reads its result has no defined order (x86-64 GCC reads first). */
static int combine(int error, uint8_t result) {
    if (error)
        return error;
    return result == MMCE_FS_RESULT_OK ? 0 : (int)result;
}

static int ready(const mcfs_t *fs) {
    return fs && fs->ready;
}

/** @brief Whether a close released the handle (see mcfs_close()). */
static int handle_released(int error, uint8_t result) {
    return !error && (result == MMCE_FS_RESULT_OK || result == MMCE_FS_RESULT_BAD_HANDLE ||
                      result == MMCE_FS_RESULT_IO_ERROR);
}

/**
 * @brief Check a path against the device's limit.
 * @return 0, MMCE_FS_ARGUMENT, or MMCE_FS_RESULT_NAME_TOO_LONG.
 */
static int check_path(const mcfs_t *fs, const char *path, int root_ok) {
    uint32_t limit = fs->caps.max_path < MCFS_NAME_MAX ? fs->caps.max_path : MCFS_NAME_MAX;
    uint32_t length = 1;

    if (!path || (!root_ok && !*path))
        return MMCE_FS_ARGUMENT;
    for (; *path; ++path, ++length)
        if (length == limit)
            return MMCE_FS_RESULT_NAME_TOO_LONG;
    return 0;
}

/* ---- Speed ---- */

/** @brief Use the context's speed for the next payload command. */
static void apply_speed(const mcfs_t *fs, sio_block_ack_t read_ack) {
    mmce_fs_set_baud(fs->slot, fs->reload);
    mmce_fs_set_read_ack(fs->slot, read_ack);
}

/** @brief Back to the standard rate for commands and metadata. */
static void standard_speed(const mcfs_t *fs) {
    mmce_fs_set_baud(fs->slot, STANDARD_RELOAD);
    mmce_fs_set_read_ack(fs->slot, SIO_BLOCK_ACK_EACH);
}

/** @brief One step slower: pipeline to ACK EACH, then the next even reload. */
static int slow_down(mcfs_t *fs) {
    if (fs->read_ack == SIO_BLOCK_ACK_LAST)
        fs->read_ack = SIO_BLOCK_ACK_EACH;
    else if (fs->reload < STANDARD_RELOAD)
        fs->reload = (uint16_t)(fs->reload + 2U);
    else
        return 0;
    return 1;
}

int mcfs_init(mcfs_t *fs, const sio_bus_t *bus, unsigned slot) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    const mmce_fs_capabilities_t *caps;
    int error;

    if (!fs || !bus || slot > 1U)
        return MMCE_FS_ARGUMENT;
    fs->bus = bus;
    fs->slot = slot;
    fs->ready = 0;
    fs->reload = STANDARD_RELOAD;
    fs->read_ack = SIO_BLOCK_ACK_EACH;
    fs->fallback = 1;
    standard_speed(fs);

    error = mmce_fs_get_capabilities(bus, slot, &fs->caps, &result);
    error = combine(error, result);
    if (error)
        return error;
    caps = &fs->caps;
    if (caps->version != MMCE_FS_PROTOCOL_VERSION)
        return MMCE_FS_RESULT_UNSUPPORTED;
    if (!caps->buffer_count || caps->read_block_size != MMCE_FS_BLOCK_SIZE ||
        !caps->max_read_blocks || caps->max_read_blocks > MMCE_FS_MAX_READ_BLOCKS ||
        !caps->max_transfer || caps->max_transfer > MMCE_FS_MAX_WRITE_TRANSFER ||
        caps->max_path < 2U || caps->max_path > MMCE_FS_MAX_PATH ||
        !caps->max_handles || (caps->flags & ~0x3fU))
        return MMCE_FS_REPLY;
    fs->ready = 1;
    return 0;
}

int mcfs_set_speed(mcfs_t *fs, uint16_t reload, sio_block_ack_t read_ack, int fallback) {
    if (!ready(fs))
        return MCFS_NOT_READY;
    if (reload < 2U || reload > STANDARD_RELOAD ||
        (read_ack != SIO_BLOCK_ACK_EACH && read_ack != SIO_BLOCK_ACK_LAST))
        return MMCE_FS_ARGUMENT;
    fs->reload = (uint16_t)(reload & ~1U);
    fs->read_ack = read_ack;
    fs->fallback = fallback != 0;
    return 0;
}

/* ---- Files ---- */

int mcfs_open(mcfs_t *fs, const char *path, unsigned mode, mcfs_file_t *file) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    uint8_t handle = NO_HANDLE;
    unsigned access = mode & 3U;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!file || (mode & ~fs->caps.flags) || access == 3U)
        return MMCE_FS_ARGUMENT;
    /* Read-only opens cannot create, append or truncate; EXCLUSIVE needs CREATE. */
    if (access == MMCE_FS_OPEN_READ &&
        (mode & (MMCE_FS_OPEN_CREATE | MMCE_FS_OPEN_APPEND | MMCE_FS_OPEN_TRUNCATE)))
        return MMCE_FS_ARGUMENT;
    if ((mode & MMCE_FS_OPEN_EXCLUSIVE) && !(mode & MMCE_FS_OPEN_CREATE))
        return MMCE_FS_ARGUMENT;
    error = check_path(fs, path, 0);
    if (error)
        return error;
    error = mmce_fs_open_file(fs->bus, fs->slot, (uint8_t)mode, path, &handle, &result);
    file->handle = handle;
    return combine(error, result);
}

int mcfs_close(mcfs_t *fs, mcfs_file_t *file) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!file)
        return MMCE_FS_ARGUMENT;
    error = mmce_fs_close_file(fs->bus, fs->slot, file->handle, &result);
    if (handle_released(error, result))
        file->handle = NO_HANDLE;
    return combine(error, result);
}

/**
 * @brief One READ_FILE request at the context's speed.
 *
 * With fallback enabled, a transport or reply error aborts the stream and
 * restores the starting position, so the failed attempt counts no bytes.
 * The request is then sent again one step slower, while one is left.
 */
static int read_request(mcfs_t *fs, mcfs_file_t *file, uint8_t *data, uint32_t length,
                        uint32_t *received, uint8_t *result) {
    uint64_t start = 0;
    int error;

    if (fs->fallback) {
        error = mcfs_tell(fs, file, &start);
        if (error)
            return error;
    }
    for (;;) {
        int recovery;

        apply_speed(fs, fs->read_ack);
        error = mmce_fs_read_file(fs->bus, fs->slot, file->handle, data, length, received,
                                  result);
        standard_speed(fs);
        if (!error && *received > length)
            error = MMCE_FS_REPLY;
        if (!fs->fallback || (error != MMCE_FS_TRANSPORT && error != MMCE_FS_REPLY))
            return error;

        *received = 0;
        recovery = mmce_fs_abort(fs->bus, fs->slot);
        if (!recovery)
            recovery = start > INT64_MAX ? MMCE_FS_RESULT_RANGE
                                         : mcfs_seek(fs, file, (int64_t)start, MCFS_SEEK_SET);
        if (recovery)
            return recovery;
        if (!slow_down(fs))
            return error;
    }
}

/** @brief Largest read request the device accepts. */
static uint32_t read_chunk(const mcfs_t *fs) {
    return (uint32_t)fs->caps.max_read_blocks * fs->caps.read_block_size;
}

int mcfs_read(mcfs_t *fs, mcfs_file_t *file, void *data, uint32_t length, uint32_t *received) {
    uint32_t chunk;
    uint32_t total = 0;

    if (received)
        *received = 0;
    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!file || (!data && length))
        return MMCE_FS_ARGUMENT;
    chunk = read_chunk(fs);
    while (total < length) {
        uint8_t result = MMCE_FS_RESULT_INTERNAL;
        uint32_t got = 0;
        int error;

        if (chunk > length - total)
            chunk = length - total;
        error = read_request(fs, file, (uint8_t *)data + total, chunk, &got, &result);
        total += got;
        if (received)
            *received = total;
        if (error)
            return error;
        if (result != MMCE_FS_RESULT_OK)
            return (int)result;
        if (got == 0)
            return MMCE_FS_REPLY;
        /* A short chunk before the end: the file ended. */
        if (got < chunk && total < length)
            return MMCE_FS_RESULT_EOF;
    }
    return 0;
}

int mcfs_write(mcfs_t *fs, mcfs_file_t *file, const void *data, uint32_t length,
               uint32_t *written) {
    uint32_t chunk;
    uint32_t total = 0;

    if (written)
        *written = 0;
    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!file || (!data && length))
        return MMCE_FS_ARGUMENT;
    chunk = fs->caps.max_transfer;
    while (total < length) {
        uint8_t result = MMCE_FS_RESULT_INTERNAL;
        uint32_t put = 0;
        int error;

        if (chunk > length - total)
            chunk = length - total;
        apply_speed(fs, SIO_BLOCK_ACK_EACH);
        error = mmce_fs_write_file(fs->bus, fs->slot, file->handle,
                                   (const uint8_t *)data + total, chunk, &put, &result);
        standard_speed(fs);
        if (!error && put > chunk)
            error = MMCE_FS_REPLY;
        if (!error)
            total += put;
        if (written)
            *written = total;
        if (error)
            return error;
        if (result != MMCE_FS_RESULT_OK)
            return (int)result;
        if (put == 0)
            return MMCE_FS_REPLY;
    }
    return 0;
}

int mcfs_seek(mcfs_t *fs, mcfs_file_t *file, int64_t offset, unsigned whence) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    uint64_t position;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!file || whence > MCFS_SEEK_END)
        return MMCE_FS_ARGUMENT;
    /* Rejected locally, so a failed seek leaves the position untouched. */
    if (whence == MCFS_SEEK_SET && offset < 0)
        return MMCE_FS_RESULT_RANGE;
    int error = mmce_fs_seek_file(fs->bus, fs->slot, file->handle, offset, (uint8_t)whence, &position, &result);
    return combine(error, result);
}

int mcfs_tell(mcfs_t *fs, mcfs_file_t *file, uint64_t *position) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!file || !position)
        return MMCE_FS_ARGUMENT;
    int error = mmce_fs_seek_file(fs->bus, fs->slot, file->handle, 0, MCFS_SEEK_CUR, position, &result);
    return combine(error, result);
}

/* ---- Directories ---- */

int mcfs_opendir(mcfs_t *fs, const char *path, mcfs_dir_t *dir) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    uint8_t handle = NO_HANDLE;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!dir)
        return MMCE_FS_ARGUMENT;
    error = check_path(fs, path, 1);
    if (error)
        return error;
    dir->name[0] = 0;
    dir->type = MMCE_FS_TYPE_FILE;
    dir->size = 0;
    error = mmce_fs_open_dir(fs->bus, fs->slot, path, &handle, &result);
    dir->handle = handle;
    return combine(error, result);
}

int mcfs_readdir(mcfs_t *fs, mcfs_dir_t *dir) {
    mmce_fs_dir_entry_t entry;
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!dir)
        return MMCE_FS_ARGUMENT;
    entry.type = MMCE_FS_TYPE_FILE;
    entry.size = 0;
    error = mmce_fs_read_dir(fs->bus, fs->slot, dir->handle, &entry, dir->name, MCFS_NAME_MAX, &result);
    error = combine(error, result);
    if (!error) {
        dir->type = entry.type;
        dir->size = entry.size;
    }
    return error;
}

int mcfs_closedir(mcfs_t *fs, mcfs_dir_t *dir) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!dir)
        return MMCE_FS_ARGUMENT;
    error = mmce_fs_close_dir(fs->bus, fs->slot, dir->handle, &result);
    if (handle_released(error, result))
        dir->handle = NO_HANDLE;
    return combine(error, result);
}

/** @brief Split "a/b/c" into the parent "a/b" and the name "c". */
static int split_path(const char *path, char parent[MCFS_NAME_MAX], char name[MCFS_NAME_MAX]) {
    const char *slash = 0;
    unsigned i;

    for (const char *p = path; *p; ++p)
        if (*p == '/')
            slash = p;
    if (!slash) {
        parent[0] = 0;
    } else {
        unsigned parent_length = (unsigned)(slash - path);
        if (parent_length >= MCFS_NAME_MAX)
            return MMCE_FS_RESULT_NAME_TOO_LONG;
        for (i = 0; i < parent_length; ++i)
            parent[i] = path[i];
        parent[i] = 0;
        path = slash + 1;
    }
    for (i = 0; i < MCFS_NAME_MAX - 1U && path[i]; ++i)
        name[i] = path[i];
    name[i] = 0;
    return 0;
}

static int same_name(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

int mcfs_stat(mcfs_t *fs, const char *path, mcfs_stat_t *stat) {
    char parent[MCFS_NAME_MAX];
    char name[MCFS_NAME_MAX];
    mcfs_dir_t dir;
    int error;
    int cleanup;

    if (!ready(fs))
        return MCFS_NOT_READY;
    if (!stat)
        return MMCE_FS_ARGUMENT;
    error = check_path(fs, path, 1);
    if (error)
        return error;
    stat->type = MMCE_FS_TYPE_FILE;
    stat->size = 0;
    if (!*path) {
        stat->type = MMCE_FS_TYPE_DIRECTORY;
        return 0;
    }
    error = split_path(path, parent, name);
    if (!error)
        error = mcfs_opendir(fs, parent, &dir);
    if (error)
        return error;

    while ((error = mcfs_readdir(fs, &dir)) == 0) {
        if (same_name(dir.name, name)) {
            stat->type = dir.type;
            stat->size = dir.size;
            break;
        }
    }
    /* Close the directory on every outcome; abort first if the scan broke
       off mid-transfer. */
    if (error < 0) {
        cleanup = mmce_fs_abort(fs->bus, fs->slot);
        if (cleanup)
            return cleanup;
    }
    cleanup = mcfs_closedir(fs, &dir);
    if (cleanup < 0) {
        cleanup = mmce_fs_abort(fs->bus, fs->slot);
        if (!cleanup)
            cleanup = mcfs_closedir(fs, &dir);
        if (cleanup == MMCE_FS_RESULT_BAD_HANDLE)
            cleanup = 0;
    }
    if (cleanup)
        return cleanup;
    return error == MMCE_FS_RESULT_EOF ? MMCE_FS_RESULT_NOT_FOUND : error;
}

/** @brief A path command with a result. */
typedef int (*path_command_t)(const sio_bus_t *bus, unsigned slot, const char *path,
                              uint8_t *result);

static int run_path(mcfs_t *fs, path_command_t command, const char *path) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    error = check_path(fs, path, 0);
    if (error)
        return error;
    error = command(fs->bus, fs->slot, path, &result);
    return combine(error, result);
}

int mcfs_unlink(mcfs_t *fs, const char *path) {
    return run_path(fs, mmce_fs_remove_file, path);
}

int mcfs_mkdir(mcfs_t *fs, const char *path) {
    return run_path(fs, mmce_fs_create_dir, path);
}

int mcfs_rmdir(mcfs_t *fs, const char *path) {
    return run_path(fs, mmce_fs_remove_dir, path);
}

int mcfs_rename(mcfs_t *fs, const char *source, const char *destination) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (!ready(fs))
        return MCFS_NOT_READY;
    error = check_path(fs, source, 0);
    if (!error)
        error = check_path(fs, destination, 0);
    if (error)
        return error;
    error = mmce_fs_rename(fs->bus, fs->slot, source, destination, &result);
    return combine(error, result);
}
