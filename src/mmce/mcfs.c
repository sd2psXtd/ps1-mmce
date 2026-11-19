/**
 * @file mcfs.c
 * @brief Stateful handles, configuration, chunking and read recovery.
 */
#include "mcfs.h"
#include "config.h"

/** @brief Find the last path separator without a libc dependency. */
static const char *mcfs_last_slash(const char *path) {
    const char *slash = 0;
    while (*path) {
        if (*path == '/')
            slash = path;
        ++path;
    }
    return slash;
}

/** @brief Compare two NUL-terminated names exactly. */
static int mcfs_str_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/** @brief Combine transport status and device result into the stateful convention. */
static int finish(int client_error, uint8_t device_result) {
    if (client_error != MMCE_FS_OK)
        return client_error;
    return device_result == MMCE_FS_RESULT_OK ? 0 : (int)device_result;
}

static int not_ready(const mcfs_t *fs) {
    return !fs || !fs->ready;
}

static uint32_t write_chunk_limit(const mcfs_t *fs) {
    uint32_t limit = fs->caps.max_transfer;
    return limit < 4096U ? limit : 4096U;
}

static uint32_t read_chunk_limit(const mcfs_t *fs) {
    uint32_t blocks = fs->caps.max_read_blocks;
    uint32_t block_size = fs->caps.read_block_size;
    return blocks && block_size && blocks <= UINT32_MAX / block_size ? blocks * block_size : 0U;
}

static int check_path(const mcfs_t *fs, const char *path, int allow_root) {
    uint32_t limit;
    uint32_t length = 1;

    if (!path || (!allow_root && !*path))
        return MMCE_FS_ARGUMENT;
    if (!*path)
        return 0;
    limit = fs->caps.max_path;
    if (limit > MCFS_NAME_MAX)
        limit = MCFS_NAME_MAX;
    while (*path++) {
        if (length == limit)
            return MMCE_FS_RESULT_NAME_TOO_LONG;
        ++length;
    }
    return 0;
}

int mcfs_init_raw(mcfs_t *fs, const mc_link_t *link, unsigned slot) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (!fs || slot > 1U || !link || !link->select || !link->xfer || !link->deselect)
        return MMCE_FS_ARGUMENT;
    fs->link = link;
    fs->slot = slot;
    fs->ready = 0;
    fs->read_reload = 0x88U;
    fs->read_ack = SIO_BLOCK_ACK_EACH;
    fs->adaptive = 0;
    fs->config_loaded = 0;
    {
        uint8_t *raw = (uint8_t *)&fs->caps;
        for (unsigned i = 0; i < sizeof(fs->caps); ++i)
            raw[i] = 0;
    }
    error = mmce_fs_get_capabilities(link, slot, &fs->caps, &result);
    if (error != MMCE_FS_OK || result != MMCE_FS_RESULT_OK)
        return error != MMCE_FS_OK ? error : (int)result;
    if (fs->caps.version != MMCE_FS_PROTOCOL_VERSION)
        return MMCE_FS_RESULT_UNSUPPORTED;
    if (!fs->caps.buffer_count || fs->caps.read_block_size != MMCE_FS_BLOCK_SIZE ||
        !fs->caps.max_read_blocks || fs->caps.max_read_blocks > MMCE_FS_MAX_READ_BLOCKS ||
        !fs->caps.max_transfer || fs->caps.max_transfer > MMCE_FS_MAX_WRITE_TRANSFER ||
        fs->caps.max_path < 2U || fs->caps.max_path > MMCE_FS_MAX_PATH ||
        !fs->caps.max_handles || (fs->caps.flags & ~0x3fU))
        return MMCE_FS_REPLY;
    fs->ready = 1;
    return 0;
}

static void standard_rate(const mcfs_t *fs) {
    mmce_fs_set_baud(fs->slot, 0x88U);
    mmce_fs_set_read_ack(fs->slot, SIO_BLOCK_ACK_EACH);
}

/** @brief Read optional configuration conservatively and close its handle on every outcome. */
static int load_config(mcfs_t *fs) {
    char text[514];
    mcfs_file_t file;
    uint8_t handle = 0xffU;
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    uint32_t received = 0;
    int error;
    int cleanup = 0;
    int recovery;

    error = mmce_fs_open_file(fs->link, fs->slot, MMCE_FS_OPEN_READ,
                             ".mmceps1/config.ini", &handle, &result);
    error = finish(error, result);
    if (error == MMCE_FS_RESULT_NOT_FOUND && handle == 0xffU) {
        error = 0;
    } else if (!error) {
        file.handle = handle;
        error = mcfs_read(fs, &file, text, sizeof(text) - 1U, &received);
        if (error == MMCE_FS_RESULT_EOF)
            error = 0;
    }
    if (error < 0)
        cleanup = mmce_fs_abort(fs->link, fs->slot);
    if (!cleanup && handle != 0xffU) {
        cleanup = mmce_fs_close_file(fs->link, fs->slot, handle, &result);
        cleanup = finish(cleanup, result);
        if (cleanup < 0) {
            recovery = mmce_fs_abort(fs->link, fs->slot);
            if (!recovery) {
                recovery = mmce_fs_close_file(fs->link, fs->slot, handle, &result);
                recovery = finish(recovery, result);
                if (recovery == MMCE_FS_RESULT_BAD_HANDLE)
                    recovery = 0;
            }
            if (recovery)
                cleanup = recovery;
        }
    }
    if (!error && !cleanup && handle != 0xffU && received < sizeof(text) - 1U) {
        text[received] = 0;
        fs->config_loaded = mmce_config_parse(text, &fs->read_reload, &fs->read_ack);
    }
    if (cleanup)
        error = cleanup;
    return error;
}

int mcfs_init(mcfs_t *fs, const mc_link_t *link, unsigned slot) {
    int error;

    mmce_fs_set_baud(slot, 0x88U);
    mmce_fs_set_read_ack(slot, SIO_BLOCK_ACK_EACH);
    error = mcfs_init_raw(fs, link, slot);
    if (!error)
        error = load_config(fs);
    if (!error)
        fs->adaptive = 1;
    if (fs && error)
        fs->ready = 0;
    return error;
}

int mcfs_open(mcfs_t *fs, const char *path, unsigned mode, mcfs_file_t *file) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL, handle = 0xff;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!file)
        return MMCE_FS_ARGUMENT;
    if ((mode & ~fs->caps.flags) || (mode & 3U) == 3U ||
        (!(mode & 3U) && (mode & (MMCE_FS_OPEN_CREATE | MMCE_FS_OPEN_APPEND | MMCE_FS_OPEN_TRUNCATE))) ||
        ((mode & MMCE_FS_OPEN_EXCLUSIVE) && !(mode & MMCE_FS_OPEN_CREATE)))
        return MMCE_FS_ARGUMENT;
    error = check_path(fs, path, 0);
    if (error)
        return error;
    error = mmce_fs_open_file(fs->link, fs->slot, (uint8_t)mode, path, &handle, &result);
    file->handle = handle;
    return finish(error, result);
}

int mcfs_close(mcfs_t *fs, mcfs_file_t *file) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs) || !file)
        return fs && fs->ready ? MMCE_FS_ARGUMENT : MCFS_NOT_READY;
    error = mmce_fs_close_file(fs->link, fs->slot, file->handle, &result);
    if (!error && (result == MMCE_FS_RESULT_OK || result == MMCE_FS_RESULT_BAD_HANDLE ||
                   result == MMCE_FS_RESULT_IO_ERROR))
        file->handle = 0xff;
    return finish(error, result);
}

/** @brief Downgrade payload policy before advancing to the next even reload. */
static int slower_read(mcfs_t *fs) {
    int available = 1;

    if (fs->read_ack == SIO_BLOCK_ACK_LAST) {
        fs->read_ack = SIO_BLOCK_ACK_NONE;
    } else if (fs->read_ack == SIO_BLOCK_ACK_NONE) {
        fs->read_ack = SIO_BLOCK_ACK_EACH;
    } else if (fs->read_reload < 0x88U) {
        fs->read_reload = (uint16_t)(fs->read_reload + 2U);
        fs->read_ack = SIO_BLOCK_ACK_LAST;
    } else {
        available = 0;
    }
    return available;
}

/** @brief Retry a read only after checked ABORT and restoration of its 64-bit starting position. */
static int read_request(mcfs_t *fs, mcfs_file_t *file, uint8_t *data,
                        uint32_t length, uint32_t *received, uint8_t *result) {
    uint64_t start = 0;
    uint32_t got = 0;
    int error = 0;
    int recovery;
    int retry = 1;

    if (fs->adaptive) {
        standard_rate(fs);
        error = mcfs_tell(fs, file, &start);
    }
    while (!error && retry) {
        if (fs->adaptive) {
            mmce_fs_set_baud(fs->slot, fs->read_reload);
            mmce_fs_set_read_ack(fs->slot, fs->read_ack);
        }
        /* Every attempt submits a fresh READ_FILE, including recovered requests. */
        error = mmce_fs_read_file(fs->link, fs->slot, file->handle,
                                 data, length, &got, result);
        if (!error && got > length)
            error = MMCE_FS_REPLY;
        retry = fs->adaptive && (error == MMCE_FS_TRANSPORT || error == MMCE_FS_REPLY);
        if (fs->adaptive)
            standard_rate(fs);
        if (retry) {
            recovery = mmce_fs_abort(fs->link, fs->slot);
            if (!recovery && start > INT64_MAX)
                recovery = MMCE_FS_RESULT_RANGE;
            if (!recovery)
                recovery = mcfs_seek(fs, file, (int64_t)start, MCFS_SEEK_SET);
            got = 0;
            if (recovery)
                error = recovery;
            else if (slower_read(fs))
                error = 0;
        }
    }
    *received = got;
    return error;
}

int mcfs_read(mcfs_t *fs, mcfs_file_t *file, void *data, uint32_t length, uint32_t *received) {
    uint32_t total = 0;
    uint32_t chunk;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    chunk = read_chunk_limit(fs);
    if (!chunk)
        return MMCE_FS_REPLY;
    if (received)
        *received = 0;
    if (!file || (!data && length))
        return MMCE_FS_ARGUMENT;

    while (total < length) {
        uint32_t remaining = length - total;
        uint32_t got = 0;
        uint8_t result = MMCE_FS_RESULT_INTERNAL;
        int error;

        if (remaining < chunk)
            chunk = remaining;
        error = read_request(fs, file, (uint8_t *)data + total, chunk, &got, &result);
        if (got > chunk)
            error = MMCE_FS_REPLY;
        total += got;
        if (received)
            *received = total;
        if (error != MMCE_FS_OK)
            return error;
        if (result != MMCE_FS_RESULT_OK)
            return (int)result;
        if (got == 0)
            return MMCE_FS_REPLY;
        if (total < length) {
            /* Short chunk before the end: stream hit EOF. */
            if (got < chunk)
                return MMCE_FS_RESULT_EOF;
        }
    }
    if (received)
        *received = total;
    return 0;
}

int mcfs_write(mcfs_t *fs, mcfs_file_t *file, const void *data, uint32_t length, uint32_t *written) {
    uint32_t total = 0;
    uint32_t chunk;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    chunk = write_chunk_limit(fs);
    if (written)
        *written = 0;
    if (!file || (!data && length))
        return MMCE_FS_ARGUMENT;

    while (total < length) {
        uint32_t remaining = length - total;
        uint32_t put = 0;
        uint8_t result = MMCE_FS_RESULT_INTERNAL;
        int error;

        if (remaining < chunk)
            chunk = remaining;
        error = mmce_fs_write_file(fs->link, fs->slot, file->handle,
                                   (const uint8_t *)data + total, chunk, &put, &result);
        if (put > chunk)
            error = MMCE_FS_REPLY;
        total += put;
        if (written)
            *written = total;
        if (error != MMCE_FS_OK)
            return error;
        if (result != MMCE_FS_RESULT_OK) {
            return (int)result;
        }
        if (put == 0)
            return MMCE_FS_REPLY;
    }
    if (written)
        *written = total;
    return 0;
}

int mcfs_seek(mcfs_t *fs, mcfs_file_t *file, int64_t offset, unsigned whence) {
    uint64_t position = 0;
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!file || whence > MCFS_SEEK_END)
        return MMCE_FS_ARGUMENT;
    /* A SET to a negative position can be rejected without touching the
       device, so a failed seek leaves the position untouched. */
    if (whence == MCFS_SEEK_SET && offset < 0)
        return MMCE_FS_RESULT_RANGE;

    error = mmce_fs_seek_file(fs->link, fs->slot, file->handle, offset,
                              (uint8_t)whence, &position, &result);
    return finish(error, result);
}

int mcfs_tell(mcfs_t *fs, mcfs_file_t *file, uint64_t *position) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!file || !position)
        return MMCE_FS_ARGUMENT;
    error = mmce_fs_seek_file(fs->link, fs->slot, file->handle, 0, MCFS_SEEK_CUR, position, &result);
    if (error != MMCE_FS_OK)
        return error;
    if (result != MMCE_FS_RESULT_OK)
        return (int)result;
    return 0;
}

int mcfs_opendir(mcfs_t *fs, const char *path, mcfs_dir_t *dir) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL, handle = 0xff;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!dir)
        return MMCE_FS_ARGUMENT;
    error = check_path(fs, path, 1);
    if (error)
        return error;
    dir->handle = 0xff;
    dir->name[0] = 0;
    dir->type = MMCE_FS_TYPE_FILE;
    dir->size = 0;
    error = mmce_fs_open_dir(fs->link, fs->slot, path, &handle, &result);
    dir->handle = handle;
    return finish(error, result);
}

int mcfs_readdir(mcfs_t *fs, mcfs_dir_t *dir) {
    mmce_fs_dir_entry_t entry = { 0, 0, 0 };
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!dir)
        return MMCE_FS_ARGUMENT;
    error = mmce_fs_read_dir(fs->link, fs->slot, dir->handle, &entry, dir->name,
                             MCFS_NAME_MAX, &result);
    if (error != MMCE_FS_OK)
        return error;
    if (result != MMCE_FS_RESULT_OK)
        return (int)result; /* EOF or error */
    dir->type = entry.type;
    dir->size = entry.size;
    return 0;
}

int mcfs_closedir(mcfs_t *fs, mcfs_dir_t *dir) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!dir)
        return MMCE_FS_ARGUMENT;
    error = mmce_fs_close_dir(fs->link, fs->slot, dir->handle, &result);
    if (!error && (result == MMCE_FS_RESULT_OK || result == MMCE_FS_RESULT_BAD_HANDLE ||
                   result == MMCE_FS_RESULT_IO_ERROR))
        dir->handle = 0xff;
    return finish(error, result);
}

/**
 * @brief Resolve metadata by scanning the parent directory and checking cleanup.
 * @note The empty root path exists without an on-wire directory lookup.
 */
int mcfs_stat(mcfs_t *fs, const char *path, mcfs_stat_t *stat) {
    const char *slash;
    char parent[MCFS_NAME_MAX];
    char name[MCFS_NAME_MAX];
    mcfs_dir_t dir;
    int error;
    int cleanup;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    if (!stat)
        return MMCE_FS_ARGUMENT;
    error = check_path(fs, path, 1);
    if (error)
        return error;
    stat->type = MMCE_FS_TYPE_FILE;
    stat->size = 0;

    if (!path || !*path) {
        stat->type = MMCE_FS_TYPE_DIRECTORY;
        return 0;
    }

    slash = mcfs_last_slash(path);
    if (!slash) {
        /* Copying at most MCFS_NAME_MAX-1 bytes keeps name NUL-safe. */
        unsigned i;
        for (i = 0; i < MCFS_NAME_MAX - 1 && path[i]; ++i)
            name[i] = path[i];
        name[i] = 0;
        parent[0] = 0;
    } else {
        unsigned i;
        unsigned parent_length = (unsigned)(slash - path);
        if (parent_length >= MCFS_NAME_MAX)
            return MMCE_FS_RESULT_NAME_TOO_LONG;
        for (i = 0; i < parent_length; ++i)
            parent[i] = path[i];
        parent[i] = 0;
        for (i = 0; i < MCFS_NAME_MAX - 1 && slash[1 + i]; ++i)
            name[i] = slash[1 + i];
        name[i] = 0;
    }

    error = mcfs_opendir(fs, parent, &dir);
    if (error != 0)
        return error;

    for (;;) {
        error = mcfs_readdir(fs, &dir);
        if (error != 0) {
            break;
        }
        if (mcfs_str_eq(dir.name, name)) {
            stat->type = dir.type;
            stat->size = dir.size;
            break;
        }
    }
    if (error < 0) {
        cleanup = mmce_fs_abort(fs->link, fs->slot);
        if (cleanup)
            return cleanup;
    }
    cleanup = mcfs_closedir(fs, &dir);
    if (cleanup < 0) {
        int recovery = mmce_fs_abort(fs->link, fs->slot);
        if (!recovery)
            recovery = mcfs_closedir(fs, &dir);
        if (recovery && recovery != MMCE_FS_RESULT_BAD_HANDLE)
            return recovery;
    }
    if (cleanup)
        return cleanup;
    return error == MMCE_FS_RESULT_EOF ? MMCE_FS_RESULT_NOT_FOUND : error;
}

int mcfs_unlink(mcfs_t *fs, const char *path) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    error = check_path(fs, path, 0);
    if (error)
        return error;
    error = mmce_fs_remove_file(fs->link, fs->slot, path, &result);
    return finish(error, result);
}

int mcfs_mkdir(mcfs_t *fs, const char *path) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    error = check_path(fs, path, 0);
    if (error)
        return error;
    error = mmce_fs_create_dir(fs->link, fs->slot, path, &result);
    return finish(error, result);
}

int mcfs_rmdir(mcfs_t *fs, const char *path) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    error = check_path(fs, path, 0);
    if (error)
        return error;
    error = mmce_fs_remove_dir(fs->link, fs->slot, path, &result);
    return finish(error, result);
}

int mcfs_rename(mcfs_t *fs, const char *source, const char *destination) {
    uint8_t result = MMCE_FS_RESULT_INTERNAL;
    int error;

    if (not_ready(fs))
        return MCFS_NOT_READY;
    error = check_path(fs, source, 0);
    if (error)
        return error;
    error = check_path(fs, destination, 0);
    if (error)
        return error;
    error = mmce_fs_rename(fs->link, fs->slot, source, destination, &result);
    return finish(error, result);
}
