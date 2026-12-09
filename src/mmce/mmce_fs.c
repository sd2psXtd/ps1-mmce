/**
 * @file mmce_fs.c
 * @brief Staged MFS1 command encoding, polling and reply validation.
 */
#include "mmce_fs.h"

enum {
    MMCE_FS_GET_CAPABILITIES = 0x00,
    MMCE_FS_OPEN_FILE = 0x01,
    MMCE_FS_CLOSE_FILE = 0x02,
    MMCE_FS_READ_FILE = 0x03,
    MMCE_FS_WRITE_FILE = 0x04,
    MMCE_FS_SEEK_FILE = 0x05,
    MMCE_FS_REMOVE_FILE = 0x06,
    MMCE_FS_CREATE_DIR = 0x07,
    MMCE_FS_REMOVE_DIR = 0x08,
    MMCE_FS_RENAME = 0x09,
    MMCE_FS_OPEN_DIR = 0x0a,
    MMCE_FS_READ_DIR = 0x0b,
    MMCE_FS_CLOSE_DIR = 0x0c,
    MMCE_FS_POLL = 0x0d,
    MMCE_FS_ABORT = 0x0e,
    MMCE_FS_OPEN_DISC = 0x10,
    MMCE_FS_GET_TOC = 0x11,
    MMCE_FS_READ_SECTORS = 0x12,
    MMCE_FS_CLOSE_DISC = 0x13,
    MMCE_FS_READ_AT = 0x14,
    MMCE_FS_GET_SUBQ = 0x15,
    MMCE_FS_OPEN_DISC_BLOB = 0x16,
    MMCE_FS_GET_SUBQ_AT = 0x17,
    MMCE_FS_FAST_ACK_REQUEST = 0xa5,
    MMCE_FS_STREAM_BLOCK_READY = 0x01,
    MMCE_FS_STREAM_COMPLETE = 0x02,
    MMCE_FS_STATUS_BUSY = 0xf0,
};

/* Fixed fields always check ACK. Read payloads default to the same policy;
   experimental policies select serial no-ACK or the transport's pipeline. */
#define MMCE_FS_INTER_BYTE_GAP_US 0U

static uint16_t mmce_fs_baud[2] = {0x88, 0x88};
static sio_block_ack_t mmce_fs_read_ack[2];
static uint8_t mmce_fs_fast_ack[2];
static uint32_t mmce_fs_read_repoll_count;
#ifndef MC_LINK_LOADER
static mmce_fs_read_timing_t mmce_fs_read_timing;
#endif

void mmce_fs_set_baud(unsigned slot, uint16_t reload) {
    if (slot < 2)
        mmce_fs_baud[slot] = reload ? reload : 0x88;
}

uint16_t mmce_fs_get_baud(unsigned slot) {
    return slot < 2 ? mmce_fs_baud[slot] : 0x88;
}

void mmce_fs_set_read_ack(unsigned slot, sio_block_ack_t policy) {
    if (slot < 2U && (policy == SIO_BLOCK_ACK_EACH || policy == SIO_BLOCK_ACK_NONE ||
        policy == SIO_BLOCK_ACK_LAST))
        mmce_fs_read_ack[slot] = policy;
}

sio_block_ack_t mmce_fs_get_read_ack(unsigned slot) {
    return slot < 2U ? mmce_fs_read_ack[slot] : SIO_BLOCK_ACK_EACH;
}

void mmce_fs_set_fast_ack(unsigned slot, int enable) {
    if (slot < 2U)
        mmce_fs_fast_ack[slot] = enable != 0;
}

int mmce_fs_get_fast_ack(unsigned slot) {
    return slot < 2U ? mmce_fs_fast_ack[slot] : 0;
}

void mmce_fs_read_stats_reset(void) {
    mmce_fs_read_repoll_count = 0;
#ifndef MC_LINK_LOADER
    mmce_fs_read_timing = (mmce_fs_read_timing_t){0};
#endif
}

uint32_t mmce_fs_read_repolls(void) {
    return mmce_fs_read_repoll_count;
}

#ifndef MC_LINK_LOADER
void mmce_fs_read_timing_get(mmce_fs_read_timing_t* timing) {
    if (timing)
        *timing = mmce_fs_read_timing;
}
#endif

/* Frame shapes delivered by staged commands. */
typedef enum {
    FRAME_RESULT, /* result, terminator */
    FRAME_OPEN,   /* result, handle, terminator */
    FRAME_SEEK,   /* result, position u64, terminator */
    FRAME_FOOTER, /* 0x02 marker, result, count u32, terminator */
} frame_shape_t;

typedef struct {
    const mc_link_t* link;
    int active;
    sio_block_ack_t read_ack;
} transaction_t;

static int exchange(transaction_t* transaction, uint8_t tx, uint8_t* rx, int ack) {
    int error = transaction->link->xfer(transaction->link->ctx, tx, rx, ack);
    if (!error && ack && MMCE_FS_INTER_BYTE_GAP_US && transaction->link->wait_us)
        transaction->link->wait_us(transaction->link->ctx, MMCE_FS_INTER_BYTE_GAP_US);
    return error ? error : MMCE_FS_OK;
}

/** @brief Release selection only after a successful select callback. */
static void close_transaction(transaction_t* transaction) {
    if (transaction->active)
        transaction->link->deselect(transaction->link->ctx);
    transaction->active = 0;
}

/** @brief Select at the standard clock and validate the common command header. */
static int begin_transaction(transaction_t* transaction, const mc_link_t* link,
                             unsigned slot, uint8_t command) {
    uint8_t response;
    uint16_t baud = mmce_fs_get_baud(slot);
    if (!transaction || !link || !link->select || !link->xfer || !link->deselect || slot > 1)
        return MMCE_FS_ARGUMENT;
    transaction->link = link;
    transaction->active = 0;
    transaction->read_ack = mmce_fs_get_read_ack(slot);
    int selected = link->select(link->ctx, slot);
    if (selected)
        return selected == MMCE_FS_BUSY ? MMCE_FS_BUSY : MMCE_FS_TRANSPORT;
    transaction->active = 1;
    if (exchange(transaction, 0x81, &response, 1) || exchange(transaction, 0x28, &response, 1))
        goto transport_error;
    if (exchange(transaction, command, &response, 1))
        goto transport_error;
    if (response != 0x5a)
        goto reply_error;
    /* Each select starts at the standard SIO rate.  The device has now
       acknowledged command 0x28 and its subcommand, so payload/result bytes
       (including every FS_POLL) may use the calibrated per-slot rate. */
    if (baud != 0x88) {
        if (!link->set_baud || link->set_baud(link->ctx, baud))
            goto transport_error;
    }
    /* Reserved byte, the first one at the payload rate: the fast ACK request
       where the rate allows it. A device that does not know the subcommand
       answers terminal FF here and does not ACK it. */
    uint8_t reserved = mmce_fs_get_fast_ack(slot) && baud != 0x88 &&
        baud <= MMCE_FS_FAST_ACK_MAX_RELOAD ? MMCE_FS_FAST_ACK_REQUEST : 0x00;
    int error = exchange(transaction, reserved, &response, 1);
    if (response == 0xff) {
        close_transaction(transaction);
        return MMCE_FS_UNSUPPORTED;
    }
    if (error)
        goto transport_error;
    if (response != 0x00)
        goto reply_error;
    return MMCE_FS_OK;
transport_error:
    close_transaction(transaction);
    return MMCE_FS_TRANSPORT;
reply_error:
    close_transaction(transaction);
    return MMCE_FS_REPLY;
}

/** @brief Consume the no-ACK terminator and release the current selection. */
static int finish_transaction(transaction_t* transaction) {
    uint8_t response;
    int error = exchange(transaction, 0, &response, 0);
    close_transaction(transaction);
    if (error)
        return MMCE_FS_TRANSPORT;
    return response == 0xff ? MMCE_FS_OK : MMCE_FS_REPLY;
}

int mmce_fs_abort_step(const mc_link_t* link, unsigned slot) {
    transaction_t transaction = {0};
    uint8_t response;
    if (!link || !link->select || !link->xfer || !link->deselect || slot > 1)
        return MMCE_FS_ARGUMENT;
    /* ABORT has no reserved byte and always runs at the standard rate. */
    int selected = link->select(link->ctx, slot);
    if (selected)
        return selected == MMCE_FS_BUSY ? MMCE_FS_BUSY : MMCE_FS_TRANSPORT;
    transaction.link = link;
    transaction.active = 1;
    if (exchange(&transaction, 0x81, &response, 1) ||
        exchange(&transaction, 0x28, &response, 1) ||
        exchange(&transaction, MMCE_FS_ABORT, &response, 1)) {
        close_transaction(&transaction);
        return MMCE_FS_TRANSPORT;
    }
    if (response != 0x5a) {
        close_transaction(&transaction);
        return MMCE_FS_REPLY;
    }
    if (exchange(&transaction, 0, &response, 0)) {
        close_transaction(&transaction);
        return MMCE_FS_TRANSPORT;
    }
    if (response == 0xff) {
        close_transaction(&transaction);
        return MMCE_FS_OK;
    }
    if (response != MMCE_FS_STATUS_BUSY) {
        close_transaction(&transaction);
        return MMCE_FS_REPLY;
    }
    int error = finish_transaction(&transaction);
    return error ? error : 1;
}

int mmce_fs_abort(const mc_link_t* link, unsigned slot) {
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        if (attempt && link && link->wait_us)
            link->wait_us(link->ctx, MMCE_FS_POLL_DELAY_US);
        int error = mmce_fs_abort_step(link, slot);
        if (error != 1)
            return error;
    }
    return MMCE_FS_REPLY;
}

/** @brief Send one parameter and require its zero acknowledgement reply. */
static int send_zeroed(transaction_t* transaction, uint8_t value) {
    uint8_t response;
    int error = exchange(transaction, value, &response, 1);
    if (error)
        return MMCE_FS_TRANSPORT;
    return response == 0 ? MMCE_FS_OK : MMCE_FS_REPLY;
}

/** @brief Clock one result byte using the normal ACK policy. */
static int receive_byte(transaction_t* transaction, uint8_t* value) {
    int error = exchange(transaction, 0, value, 1);
    return error ? MMCE_FS_TRANSPORT : MMCE_FS_OK;
}
/** @brief Receive a bounded block through the bus hook or the serial fallback. */
static int receive_block_with_ack(transaction_t* transaction, uint8_t* data,
                                  uint16_t length, mc_link_block_ack_t ack_policy) {
    if (!MMCE_FS_INTER_BYTE_GAP_US && transaction->link->receive_block)
        return transaction->link->receive_block(transaction->link->ctx, data, length,
                                                ack_policy) ? MMCE_FS_TRANSPORT : MMCE_FS_OK;
    for (uint16_t i = 0; i < length; ++i) {
        int ack = ack_policy == MC_LINK_BLOCK_ACK_EACH ||
            (ack_policy == MC_LINK_BLOCK_ACK_LAST && i + 1U == length);
        int error = exchange(transaction, 0, &data[i], ack);
        if (error)
            return MMCE_FS_TRANSPORT;
    }
    if (length && ack_policy == MC_LINK_BLOCK_ACK_NONE && transaction->link->wait_us)
        transaction->link->wait_us(transaction->link->ctx, 8U);
    return MMCE_FS_OK;
}

static int receive_block(transaction_t* transaction, uint8_t* data, uint16_t length) {
    return receive_block_with_ack(transaction, data, length, MC_LINK_BLOCK_ACK_EACH);
}

static int receive_payload(transaction_t* transaction, uint8_t* data, uint16_t length) {
    return receive_block_with_ack(transaction, data, length, transaction->read_ack);
}

static uint16_t be16(const uint8_t* bytes) {
    return ((uint16_t)bytes[0] << 8) | bytes[1];
}

static uint32_t be32(const uint8_t* bytes) {
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | bytes[3];
}

static uint64_t be64(const uint8_t* bytes) {
    return ((uint64_t)be32(bytes) << 32) | be32(bytes + 4);
}
/* Path length including the terminating NUL.  Returns 0 for NULL paths, for
   the empty path (root), and for paths that are too long. */
static uint16_t path_length(const char* path, int* root_ok) {
    uint16_t length = 1;
    *root_ok = 0;
    if (!path)
        return 0;
    if (!*path) {
        *root_ok = 1;
        return 0;
    }
    while (*path++) {
        if (length == MMCE_FS_MAX_PATH)
            return 0;
        ++length;
    }
    return length;
}

/** @brief Validate the bounded path and send its length and terminating NUL. */
static int send_path(transaction_t* transaction, const char* path, int allow_root) {
    int root_ok;
    uint16_t length = path_length(path, &root_ok);
    int error;
    if (!length && !(allow_root && root_ok))
        return MMCE_FS_ARGUMENT;
    error = send_zeroed(transaction, (uint8_t)(length >> 8));
    if (!error)
        error = send_zeroed(transaction, (uint8_t)length);
    for (uint16_t i = 0; !error && i < length; ++i)
        error = send_zeroed(transaction, (uint8_t)path[i]);
    return error;
}

static int send_u32(transaction_t* transaction, uint32_t value) {
    int error = MMCE_FS_OK;
    for (unsigned shift = 24; !error && shift <= 24; shift -= 8)
        error = send_zeroed(transaction, (uint8_t)(value >> shift));
    return error;
}

static int send_u64(transaction_t* transaction, uint64_t value) {
    int error = send_u32(transaction, (uint32_t)(value >> 32));
    if (!error)
        error = send_u32(transaction, (uint32_t)value);
    return error;
}

static int send_u16(transaction_t* transaction, uint16_t value) {
    int error = send_zeroed(transaction, (uint8_t)(value >> 8));
    if (!error)
        error = send_zeroed(transaction, (uint8_t)value);
    return error;
}
/* Parses the body after a stream marker byte: result, then count u32. */

/** @brief Decode the result and confirmed count following a COMPLETE marker. */
static int receive_stream_body(transaction_t* transaction, uint8_t* result, uint32_t* count) {
    uint8_t bytes[5];
    int error = receive_block(transaction, bytes, sizeof(bytes));
    if (error)
        return error;
    if (result)
        *result = bytes[0];
    if (count)
        *count = be32(bytes + 1);
    return MMCE_FS_OK;
}
/* Parses a final frame whose first device byte is `first`, then the
   terminator.  Closes the transaction on parse errors. */
/** @brief Decode a command-specific completion frame, including its terminal byte. */
static int receive_frame(transaction_t* transaction, frame_shape_t shape, uint8_t first,
                         uint8_t* result, uint8_t* handle, uint64_t* count) {
    int error;
    uint32_t stream_count = 0;
    if (shape == FRAME_FOOTER) {
        if (first != MMCE_FS_STREAM_COMPLETE) {
            close_transaction(transaction);
            return MMCE_FS_REPLY;
        }
        error = receive_stream_body(transaction, result, &stream_count);
        if (!error && count)
            *count = stream_count;
    } else if (shape == FRAME_SEEK) {
        uint8_t bytes[8];
        if (result)
            *result = first;
        error = receive_block(transaction, bytes, sizeof(bytes));
        if (!error && count)
            *count = be64(bytes);
    } else {
        uint8_t response;
        if (result)
            *result = first;
        error = MMCE_FS_OK;
        if (shape == FRAME_OPEN) {
            error = receive_byte(transaction, &response);
            if (!error && handle)
                *handle = response;
            if (!error && first != MMCE_FS_RESULT_OK && response != 0xff)
                error = MMCE_FS_REPLY;
        }
    }
    if (error) {
        close_transaction(transaction);
        return error;
    }
    return finish_transaction(transaction);
}

typedef struct op_args {
    uint8_t handle;
    uint8_t flags;  /* open flags; READ_SECTORS: format */
    uint8_t whence;
    uint64_t value; /* READ/WRITE: byte count; SEEK: offset; READ_AT: offset; READ_SECTORS: LBA */
    const char* path[2];
    uint32_t length; /* READ_AT: byte count; READ_SECTORS: sector count */
} op_args_t;

typedef int (*params_fn)(transaction_t* transaction, const op_args_t* args);

static int send_handle_params(transaction_t* transaction, const op_args_t* args) {
    return send_zeroed(transaction, args->handle);
}

static int send_open_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->flags);
    if (!error)
        error = send_path(transaction, args->path[0], 0);
    return error;
}

static int send_open_dir_params(transaction_t* transaction, const op_args_t* args) {
    return send_path(transaction, args->path[0], 1);
}

static int send_blob_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->handle);
    for (unsigned i = 0; i < 4 && !error; ++i)
        error = send_zeroed(transaction, (uint8_t)args->path[0][i]);
    if (!error)
        error = send_zeroed(transaction, args->flags);
    return error;
}

static int send_path_params(transaction_t* transaction, const op_args_t* args) {
    return send_path(transaction, args->path[0], 0);
}

static int send_rename_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_path(transaction, args->path[0], 0);
    if (!error)
        error = send_path(transaction, args->path[1], 0);
    return error;
}

static int send_stream_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->handle);
    if (!error)
        error = send_u32(transaction, args->value);
    return error;
}

/** @brief Block count and final block length of a READ_FILE-style request. */
static int send_read_length(transaction_t* transaction, uint32_t requested) {
    uint16_t blocks = requested ?
        (uint16_t)((requested + MMCE_FS_BLOCK_SIZE - 1U) / MMCE_FS_BLOCK_SIZE) : 0U;
    uint16_t final_length = requested ?
        (uint16_t)(requested - (uint32_t)(blocks - 1U) * MMCE_FS_BLOCK_SIZE) : 0U;
    int error = send_u16(transaction, blocks);
    if (!error)
        error = send_u16(transaction, final_length);
    return error;
}

static int send_read_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->handle);
    if (!error)
        error = send_read_length(transaction, (uint32_t)args->value);
    return error;
}

/* READ_AT: handle, offset:u32, then the READ_FILE length fields. */
static int send_read_at_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->handle);
    if (!error)
        error = send_u32(transaction, (uint32_t)args->value);
    if (!error)
        error = send_read_length(transaction, args->length);
    return error;
}

/* READ_SECTORS: handle, LBA:u32, count:u16, format. */
static int send_read_sectors_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->handle);
    if (!error)
        error = send_u32(transaction, (uint32_t)args->value);
    if (!error)
        error = send_u16(transaction, (uint16_t)args->length);
    if (!error)
        error = send_zeroed(transaction, args->flags);
    return error;
}

static int send_seek_params(transaction_t* transaction, const op_args_t* args) {
    int error = send_zeroed(transaction, args->handle);
    if (!error)
        error = send_u64(transaction, args->value);
    if (!error)
        error = send_zeroed(transaction, args->whence);
    return error;
}

/* Waits the poll delay, then starts a poll transfer and reads the status
   byte.  On error the transaction is closed; on success `*transaction` is
   open and the next exchange returns the frame. */
static int poll_step(const mc_link_t* link, unsigned slot, transaction_t* transaction, uint8_t* status) {
    int error;
    if (link->wait_us)
        link->wait_us(link->ctx, MMCE_FS_POLL_DELAY_US);
    error = begin_transaction(transaction, link, slot, MMCE_FS_POLL);
    if (error)
        return error;
    error = send_zeroed(transaction, 0); /* poll accepted: device replies 0x00 */
    if (!error)
        error = receive_byte(transaction, status);
    if (error)
        close_transaction(transaction);
    return error;
}

/* Polls until the device stops answering BUSY, then parses the final frame
   of `shape`. */
/** @brief Poll a staged operation until completion or the bounded idle-poll limit. */
static int poll_until_frame(const mc_link_t* link, unsigned slot, frame_shape_t shape,
                            uint8_t* result, uint8_t* handle, uint64_t* count) {
    for (unsigned polls = 0; polls < MMCE_FS_POLL_LIMIT; ++polls) {
        transaction_t transaction;
        uint8_t status = 0;
        int error = poll_step(link, slot, &transaction, &status);
        if (error)
            return error;
        if (status == MMCE_FS_STATUS_BUSY) {
            error = finish_transaction(&transaction);
            if (error)
                return error;
            continue;
        }
        return receive_frame(&transaction, shape, status, result, handle, count);
    }
    return MMCE_FS_REPLY;
}

/* Drives one staged command from its params transfer to the final frame:
   sends the params, expects BUSY (+terminator) or an immediate frame, then
   polls until the final frame arrives.  An immediate INTERNAL (device busy
   with another operation) is retried after a short pause. */
/** @brief Submit parameters and decode immediate or subsequently polled results. */
static int staged_run(const mc_link_t* link, unsigned slot, uint8_t command,
                      params_fn send_params, const op_args_t* args, frame_shape_t immediate,
                        frame_shape_t poll_shape, uint8_t* result, uint8_t* handle, uint64_t* count) {
    uint8_t local_result = MMCE_FS_RESULT_INTERNAL;
    if (!result)
        result = &local_result;
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        transaction_t transaction;
        uint8_t first = 0;
        int error = begin_transaction(&transaction, link, slot, command);
        if (error)
            return error;
        error = send_params(&transaction, args);
        if (error) {
            close_transaction(&transaction);
            return error;
        }
        error = receive_byte(&transaction, &first);
        if (error) {
            close_transaction(&transaction);
            return error;
        }
        if (first == MMCE_FS_STATUS_BUSY) {
            error = finish_transaction(&transaction);
            if (error)
                return error;
            return poll_until_frame(link, slot, poll_shape, result, handle, count);
        }
        error = receive_frame(&transaction, immediate, first, result, handle, count);
        if (error)
            return error;
        if (result && *result == MMCE_FS_RESULT_INTERNAL) {
            if (link->wait_us)
                link->wait_us(link->ctx, MMCE_FS_POLL_DELAY_US);
            continue;
        }
        return MMCE_FS_OK;
    }
    return MMCE_FS_REPLY;
}

int mmce_fs_get_capabilities(const mc_link_t* link, unsigned slot,
                             mmce_fs_capabilities_t* capabilities, uint8_t* result) {
    transaction_t transaction;
    uint8_t bytes[18] = {0};
    int error = begin_transaction(&transaction, link, slot, MMCE_FS_GET_CAPABILITIES);
    if (error)
        return error;
    error = receive_block(&transaction, bytes, sizeof(bytes));
    if (!error && bytes[0] != MMCE_FS_RESULT_OK)
        error = MMCE_FS_REPLY;
    if (!error && (bytes[1] != 'M' || bytes[2] != 'F' || bytes[3] != 'S' || bytes[4] != '1'))
        error = MMCE_FS_REPLY;
    if (!error && (bytes[8] >= 16U || bytes[17] != 0xff))
        error = MMCE_FS_REPLY;
    if (error) {
        close_transaction(&transaction);
        if (result)
            *result = MMCE_FS_RESULT_INTERNAL;
        return error;
    }
    if (result)
        *result = error ? MMCE_FS_RESULT_INTERNAL : bytes[0];
    if (!error && capabilities) {
        capabilities->version = be16(bytes + 5);
        capabilities->buffer_count = bytes[7];
        capabilities->read_block_size = (uint16_t)(1U << bytes[8]);
        capabilities->max_read_blocks = be16(bytes + 9);
        capabilities->max_transfer = be16(bytes + 11);
        capabilities->max_path = be16(bytes + 13);
        capabilities->max_handles = bytes[15];
        capabilities->flags = bytes[16];
    }
    int finish = finish_transaction(&transaction);
    return error ? error : finish;
}

int mmce_fs_open_file(const mc_link_t* link, unsigned slot, uint8_t flags, const char* path,
                      uint8_t* handle, uint8_t* result) {
    op_args_t args = {0, flags, 0, 0, {path, 0}, 0};
    return staged_run(link, slot, MMCE_FS_OPEN_FILE, send_open_params, &args,
                      FRAME_OPEN, FRAME_OPEN, result, handle, 0);
}

static int staged_close(const mc_link_t* link, unsigned slot, uint8_t command, uint8_t handle, uint8_t* result) {
    op_args_t args = {handle, 0, 0, 0, {0, 0}, 0};
    return staged_run(link, slot, command, send_handle_params, &args, FRAME_RESULT, FRAME_RESULT, result, 0, 0);
}
int mmce_fs_close_file(const mc_link_t* link, unsigned slot, uint8_t handle, uint8_t* result) {
    return staged_close(link, slot, MMCE_FS_CLOSE_FILE, handle, result);
}

/* Only BUSY accepts a stream request (READ_AT may also start a stream right
   away, handled by the read path). An immediate INTERNAL footer may be
   retried, but exhausted retries must never fall through to an unrelated poll.
   *open_status != 0: the transaction is still selected and that byte, a
   BLOCK_READY, begins the stream. */
/** @brief Start a stream and retry only a complete device INTERNAL rejection. */
static int start_stream(const mc_link_t* link, unsigned slot, uint8_t command,
                        params_fn send_params, const op_args_t* args, uint8_t* result,
                        int* pending, transaction_t* open, uint8_t* open_status) {
    *pending = 0;
    if (open_status)
        *open_status = 0;
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        transaction_t transaction;
        uint8_t first = 0;
        uint64_t count = 0;
        int error = begin_transaction(&transaction, link, slot, command);
        if (error)
            return error;
        error = send_params(&transaction, args);
        if (!error)
            error = receive_byte(&transaction, &first);
        if (error) {
            close_transaction(&transaction);
            return error;
        }
        if (first == MMCE_FS_STATUS_BUSY) {
            *pending = 1;
            return finish_transaction(&transaction);
        }
        if (first == MMCE_FS_STREAM_BLOCK_READY && open_status) {
            *pending = 1;
            *open = transaction;
            *open_status = first;
            return MMCE_FS_OK;
        }
        error = receive_frame(&transaction, FRAME_FOOTER, first, result, 0, &count);
        if (error)
            return error;
        if (count)
            return MMCE_FS_REPLY;
        if (*result != MMCE_FS_RESULT_INTERNAL)
            return MMCE_FS_OK;
        if (link->wait_us)
            link->wait_us(link->ctx, MMCE_FS_POLL_DELAY_US);
    }
    return MMCE_FS_REPLY;
}

typedef struct {
    uint8_t* data;
    mmce_fs_read_sink_t sink;
    void* sink_ctx;
    uint32_t requested;
    uint32_t total;
    uint16_t sequence;
    int done;
    int repoll_pending;
#ifndef MC_LINK_LOADER
    uint32_t command_started;
    uint32_t boundary_started;
    uint32_t sink_gap_ticks;
    int boundary_pending;
#endif
} read_stream_t;

static int receive_read_block(transaction_t* transaction, read_stream_t* stream, uint8_t* available) {
    uint8_t header[4];
    uint32_t remaining = stream->requested - stream->total;
    uint16_t expected = remaining > MMCE_FS_BLOCK_SIZE ? MMCE_FS_BLOCK_SIZE : (uint16_t)remaining;
    int error = receive_block(transaction, header, sizeof(header));
    if (error)
        return error;

    uint16_t length = be16(header + 2);
    if (be16(header) != stream->sequence || !length || length > expected)
        return MMCE_FS_REPLY;
#ifndef MC_LINK_LOADER
    if (transaction->link->ticks32) {
        if (stream->sequence == 0) {
            mmce_fs_read_timing.command_to_data_ticks +=
                transaction->link->ticks32(transaction->link->ctx) - stream->command_started;
            ++mmce_fs_read_timing.command_samples;
        } else if (stream->boundary_pending) {
            uint32_t gap = transaction->link->ticks32(transaction->link->ctx) - stream->boundary_started;
            /* Streaming consumers run between payloads. Exclude their CPU
               work when comparing this bus gap with non-streaming reads. */
            mmce_fs_read_timing.block_gap_ticks +=
                gap >= stream->sink_gap_ticks ? gap - stream->sink_gap_ticks : gap;
            ++mmce_fs_read_timing.block_gap_samples;
            stream->boundary_pending = 0;
        }
    }
#endif
    error = receive_payload(transaction, stream->sink ? stream->data : stream->data + stream->total, length);
#ifndef MC_LINK_LOADER
    if (!error && stream->sequence == 0 && transaction->link->ticks32)
        stream->boundary_started = transaction->link->ticks32(transaction->link->ctx);
    if (!error && stream->total + length < stream->requested && transaction->link->mark_block_ack)
        transaction->link->mark_block_ack(transaction->link->ctx);
#endif
    if (!error)
        error = receive_byte(transaction, available);
    if (error)
        return error;
    /* Short EOF blocks cannot announce another immediately available block. */
    if (*available > 1U || (length < expected && *available))
        return MMCE_FS_REPLY;
    if (stream->sink) {
#ifndef MC_LINK_LOADER
        uint32_t sink_started = stream->sequence == 0 && *available && transaction->link->ticks32 ?
            transaction->link->ticks32(transaction->link->ctx) : 0U;
#endif
        stream->sink(stream->sink_ctx, stream->data, length);
#ifndef MC_LINK_LOADER
        if (stream->sequence == 0 && *available && transaction->link->ticks32)
            stream->sink_gap_ticks = transaction->link->ticks32(transaction->link->ctx) - sink_started;
#endif
    }
    stream->total += length;
#ifndef MC_LINK_LOADER
    if (stream->sequence == 0 && *available && transaction->link->ticks32)
        stream->boundary_pending = 1;
#endif
    ++stream->sequence;
    return MMCE_FS_OK;
}

/* Drain ready blocks within one selection, or finish an EOF/error footer.
   The caller owns cleanup on errors; availability zero ends the selection. */
static int receive_read_transfer(transaction_t* transaction, uint8_t status, read_stream_t* stream, uint8_t* result) {
    while (status == MMCE_FS_STREAM_BLOCK_READY) {
        uint8_t available;
        uint32_t block_start = stream->total;
        int error = receive_read_block(transaction, stream, &available);
        if (error)
            return error;
        if (!available) {
            error = finish_transaction(transaction);
            stream->done = !error && stream->total == stream->requested;
            if (!error && !stream->done && stream->total - block_start == MMCE_FS_BLOCK_SIZE)
                stream->repoll_pending = 1;
            if (stream->done)
                *result = MMCE_FS_RESULT_OK;
            return error;
        }
        error = receive_byte(transaction, &status);
        if (error)
            return error;
        if (status != MMCE_FS_STREAM_BLOCK_READY && status != MMCE_FS_STREAM_COMPLETE)
            return MMCE_FS_REPLY;
    }

    if (status != MMCE_FS_STREAM_COMPLETE) {
        *result = status; /* Lost or aborted session: preserve its result. */
        int error = finish_transaction(transaction);
        return error ? error : MMCE_FS_REPLY;
    }
    uint64_t count = 0;
    int error = receive_frame(transaction, FRAME_FOOTER, status, result, 0, &count);
    if (error)
        return error;
    if (count != stream->total)
        return MMCE_FS_REPLY;
    stream->done = 1;
    return MMCE_FS_OK;
}

/** @brief Share bounded buffered and callback-based read framing for
 * READ_FILE, READ_AT and READ_SECTORS (identical block streams). */
static int read_impl(const mc_link_t* link, unsigned slot, uint8_t command, params_fn send_params,
                     const op_args_t* args, uint8_t* data, uint32_t requested,
                     mmce_fs_read_sink_t sink, void* sink_ctx, uint32_t* received, uint8_t* result) {
    read_stream_t stream;
    /* Field by field: an aggregate initializer of this size becomes a memset
       call, which freestanding consumers need not provide. */
    stream.data = data;
    stream.sink = sink;
    stream.sink_ctx = sink_ctx;
    stream.requested = requested;
    stream.total = 0;
    stream.sequence = 0;
    stream.done = 0;
    stream.repoll_pending = 0;
#ifndef MC_LINK_LOADER
    stream.command_started = 0;
    stream.boundary_started = 0;
    stream.sink_gap_ticks = 0;
    stream.boundary_pending = 0;
#endif
    uint8_t local_result = MMCE_FS_RESULT_INTERNAL;
    unsigned idle_polls = 0;
    int pending;
    transaction_t transaction;
    uint8_t status = 0;

    if (received)
        *received = 0;
    if (!result)
        result = &local_result;
    if ((!data && requested) || requested > MMCE_FS_MAX_READ_REQUEST)
        return MMCE_FS_ARGUMENT;
#ifndef MC_LINK_LOADER
    if (link && link->ticks32)
        stream.command_started = link->ticks32(link->ctx);
#endif
    int error = start_stream(link, slot, command, send_params, args, result, &pending,
                             &transaction, command == MMCE_FS_READ_AT ? &status : 0);
    if (error || !pending)
        return error;
    if (status == MMCE_FS_STREAM_BLOCK_READY) {
        /* READ_AT served from the device's read-ahead ring: same transfer. */
        error = receive_read_transfer(&transaction, status, &stream, result);
        close_transaction(&transaction);
    }

    while (!error && !stream.done) {
        error = poll_step(link, slot, &transaction, &status);
        if (error)
            break;
        if (status == MMCE_FS_STATUS_BUSY) {
            error = finish_transaction(&transaction);
            if (!error && ++idle_polls >= MMCE_FS_POLL_LIMIT)
                error = MMCE_FS_REPLY;
            if (error)
                break;
            continue;
        }
        idle_polls = 0;
        if (stream.repoll_pending) {
            if (status == MMCE_FS_STREAM_BLOCK_READY)
                ++mmce_fs_read_repoll_count;
            stream.repoll_pending = 0;
        }
        error = receive_read_transfer(&transaction, status, &stream, result);
        close_transaction(&transaction);
    }
    if (received)
        *received = stream.total;
    return error;
}

int mmce_fs_read_file(const mc_link_t* link, unsigned slot, uint8_t handle, uint8_t* data,
                      uint32_t requested, uint32_t* received, uint8_t* result) {
    op_args_t args = {handle, 0, 0, requested, {0, 0}, 0};
    return read_impl(link, slot, MMCE_FS_READ_FILE, send_read_params, &args, data, requested,
                     0, 0, received, result);
}

int mmce_fs_read_file_stream(const mc_link_t* link, unsigned slot, uint8_t handle,
                             uint8_t* scratch, uint32_t requested, mmce_fs_read_sink_t sink,
                             void* sink_ctx, uint32_t* received, uint8_t* result) {
    op_args_t args = {handle, 0, 0, requested, {0, 0}, 0};
    if (!scratch || !sink)
        return MMCE_FS_ARGUMENT;
    return read_impl(link, slot, MMCE_FS_READ_FILE, send_read_params, &args, scratch, requested,
                     sink, sink_ctx, received, result);
}

int mmce_fs_read_at(const mc_link_t* link, unsigned slot, uint8_t handle, uint32_t offset,
                    uint8_t* data, uint32_t requested, uint32_t* received, uint8_t* result) {
    op_args_t args = {handle, 0, 0, offset, {0, 0}, requested};
    if (received)
        *received = 0;
    if (requested > UINT32_MAX - offset)
        return MMCE_FS_ARGUMENT;
    return read_impl(link, slot, MMCE_FS_READ_AT, send_read_at_params, &args, data, requested,
                     0, 0, received, result);
}

/** @brief Transmit one sequence-numbered write block without retrying its payload. */
static int send_write_block(transaction_t* transaction, const uint8_t* data,
                            uint32_t requested, uint32_t* total, uint16_t* sequence) {
    if (*total >= requested)
        return MMCE_FS_REPLY;
    uint32_t remaining = requested - *total;
    uint16_t length = remaining > MMCE_FS_BLOCK_SIZE ? MMCE_FS_BLOCK_SIZE : (uint16_t)remaining;
    int error = send_u16(transaction, *sequence);
    if (!error)
        error = send_u16(transaction, length);
    if (error)
        return error;
    for (uint16_t i = 0; i < length; ++i) {
        error = send_zeroed(transaction, data[*total + i]);
        if (error)
            return error;
    }
    *total += length;
    ++*sequence;
    uint8_t status;
    error = receive_byte(transaction, &status);
    if (error)
        return error;
    if (status != MMCE_FS_STATUS_BUSY)
        return MMCE_FS_REPLY;
    return finish_transaction(transaction);
}

int mmce_fs_write_file(const mc_link_t* link, unsigned slot, uint8_t handle,
                       const uint8_t* data, uint32_t requested, uint32_t* written,
                       uint8_t* result) {
    op_args_t args = {handle, 0, 0, requested, {0, 0}, 0};
    uint32_t total = 0;
    uint64_t footer_count = 0;
    uint16_t sequence = 0;
    unsigned idle_polls = 0;
    int done = 0;
    int pending;
    uint8_t local_result = MMCE_FS_RESULT_INTERNAL;

    if (written)
        *written = 0;
    if (!result)
        result = &local_result;
    if ((!data && requested) || requested > MMCE_FS_MAX_WRITE_TRANSFER)
        return MMCE_FS_ARGUMENT;
    int error = start_stream(link, slot, MMCE_FS_WRITE_FILE, send_stream_params, &args, result, &pending, 0, 0);
    if (error || !pending)
        return error;

    while (!done) {
        transaction_t transaction;
        uint8_t status = 0;
        error = poll_step(link, slot, &transaction, &status);
        if (error)
            break;
        if (status == MMCE_FS_STATUS_BUSY) {
            error = finish_transaction(&transaction);
            if (!error && ++idle_polls >= MMCE_FS_POLL_LIMIT)
                error = MMCE_FS_REPLY;
            if (error)
                break;
            continue;
        }
        idle_polls = 0;
        if (status == MMCE_FS_STREAM_BLOCK_READY) {
            error = send_write_block(&transaction, data, requested, &total, &sequence);
            close_transaction(&transaction);
            if (error)
                break;
            continue;
        }
        if (status == MMCE_FS_STREAM_COMPLETE) {
            error = receive_frame(&transaction, FRAME_FOOTER, status, result, 0, &footer_count);
            done = !error;
            if (error)
                break;
            continue;
        }
        /* Bare result frame: the session was lost (INVALID) or aborted. */
        if (result)
            *result = status;
        error = finish_transaction(&transaction);
        if (!error)
            error = MMCE_FS_REPLY;
        break;
    }
    if (!error && done && (footer_count > total ||
        (*result == MMCE_FS_RESULT_OK && footer_count != requested)))
        error = MMCE_FS_REPLY;
    if (!error && done && written)
        *written = (uint32_t)footer_count;
    return error;
}

int mmce_fs_seek_file(const mc_link_t* link, unsigned slot, uint8_t handle, int64_t offset,
                      uint8_t whence, uint64_t* position, uint8_t* result) {
    op_args_t args = {handle, 0, whence, (uint64_t)offset, {0, 0}, 0};
    int error = MMCE_FS_ARGUMENT;
    if (whence <= 2U && (whence != 0U || offset >= 0))
        error = staged_run(link, slot, MMCE_FS_SEEK_FILE, send_seek_params, &args,
                            FRAME_RESULT, FRAME_SEEK, result, 0, position);
    if (!error && position && result && *result != MMCE_FS_RESULT_OK)
        *position = 0;
    return error;
}

int mmce_fs_remove_file(const mc_link_t* link, unsigned slot, const char* path, uint8_t* result) {
    op_args_t args = {0, 0, 0, 0, {path, 0}, 0};
    return staged_run(link, slot, MMCE_FS_REMOVE_FILE, send_path_params, &args,
                      FRAME_RESULT, FRAME_RESULT, result, 0, 0);
}

int mmce_fs_create_dir(const mc_link_t* link, unsigned slot, const char* path, uint8_t* result) {
    op_args_t args = {0, 0, 0, 0, {path, 0}, 0};
    return staged_run(link, slot, MMCE_FS_CREATE_DIR, send_path_params, &args,
                      FRAME_RESULT, FRAME_RESULT, result, 0, 0);
}

int mmce_fs_remove_dir(const mc_link_t* link, unsigned slot, const char* path, uint8_t* result) {
    op_args_t args = {0, 0, 0, 0, {path, 0}, 0};
    return staged_run(link, slot, MMCE_FS_REMOVE_DIR, send_path_params, &args,
                      FRAME_RESULT, FRAME_RESULT, result, 0, 0);
}

int mmce_fs_rename(const mc_link_t* link, unsigned slot, const char* source, const char* destination, uint8_t* result) {
    op_args_t args = {0, 0, 0, 0, {source, destination}, 0};
    return staged_run(link, slot, MMCE_FS_RENAME, send_rename_params, &args, FRAME_RESULT, FRAME_RESULT, result, 0, 0);
}

int mmce_fs_open_dir(const mc_link_t* link, unsigned slot, const char* path, uint8_t* handle, uint8_t* result) {
    op_args_t args = {0, 0, 0, 0, {path, 0}, 0};
    return staged_run(link, slot, MMCE_FS_OPEN_DIR, send_open_dir_params, &args,
                      FRAME_OPEN, FRAME_OPEN, result, handle, 0);
}

/** @brief Consume and validate an entire entry, even when the output buffer is too small. */
static int receive_directory_entry(transaction_t* transaction, mmce_fs_dir_entry_t* entry,
                                    char* name, uint16_t capacity) {
    uint8_t header[11], response;
    int malformed = 0;
    int error = receive_block(transaction, header, sizeof(header));
    if (error)
        return error;

    uint16_t length = be16(header + 9);
    if (!length || length > MMCE_FS_MAX_PATH)
        return MMCE_FS_REPLY;
    malformed = header[0] > MMCE_FS_TYPE_DIRECTORY;
    for (uint16_t i = 0; i < length; ++i) {
        error = receive_byte(transaction, &response);
        if (error)
            return error;
        if ((i + 1U == length) != (response == 0))
            malformed = 1;
        if (name && i < capacity)
            name[i] = (char)response;
    }
    if (name && capacity) {
        uint16_t end = length < capacity ? length - 1U : capacity - 1U;
        name[end] = 0;
    }
    /* The entry ends with BUSY, but the next entry needs a fresh READ_DIR. */
    error = receive_byte(transaction, &response);
    if (error)
        return error;
    if (response != MMCE_FS_STATUS_BUSY)
        return MMCE_FS_REPLY;
    error = finish_transaction(transaction);
    if (error)
        return error;
    if (malformed)
        return MMCE_FS_REPLY;
    if (entry) {
        entry->type = header[0];
        entry->size = be64(header + 1);
        entry->name_length = length - 1U;
    }
    return name && capacity < length ? MMCE_FS_RANGE : MMCE_FS_OK;
}

int mmce_fs_read_dir(const mc_link_t* link, unsigned slot, uint8_t handle,
                     mmce_fs_dir_entry_t* entry, char* name, uint16_t name_capacity,
                     uint8_t* result) {
    op_args_t args = {handle, 0, 0, 0, {0, 0}, 0};
    int pending = 0;
    int error = MMCE_FS_OK;

    if (name && name_capacity)
        name[0] = 0;
    if (!name && name_capacity)
        return MMCE_FS_ARGUMENT;
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        transaction_t transaction;
        uint8_t first = 0;
        error = begin_transaction(&transaction, link, slot, MMCE_FS_READ_DIR);
        if (error)
            return error;
        error = send_handle_params(&transaction, &args);
        if (!error)
            error = receive_byte(&transaction, &first);
        if (error) {
            close_transaction(&transaction);
            return error;
        }
        if (first == MMCE_FS_STATUS_BUSY) {
            error = finish_transaction(&transaction);
            if (error)
                return error;
            pending = 1;
            break; /* enter the poll loop */
        }
        /* Immediate result frame. */
        if (result)
            *result = first;
        error = finish_transaction(&transaction);
        if (error)
            return error;
        if (first == MMCE_FS_RESULT_INTERNAL) {
            /* Device busy (e.g. the next entry is being fetched): retry. */
            if (link->wait_us)
                link->wait_us(link->ctx, MMCE_FS_POLL_DELAY_US);
            continue;
        }
        return MMCE_FS_OK;
    }
    if (!pending)
        return MMCE_FS_REPLY;

    for (unsigned polls = 0; polls < MMCE_FS_POLL_LIMIT; ++polls) {
        transaction_t transaction;
        uint8_t status = 0;
        error = poll_step(link, slot, &transaction, &status);
        if (error)
            break;
        if (status == MMCE_FS_STATUS_BUSY) {
            error = finish_transaction(&transaction);
            if (error)
                break;
            continue;
        }
        if (result)
            *result = status;
        if (status != MMCE_FS_RESULT_OK) {
            /* EOF or error: the session is finished. */
            error = finish_transaction(&transaction);
            return error ? error : MMCE_FS_OK;
        }
        error = receive_directory_entry(&transaction, entry, name, name_capacity);
        close_transaction(&transaction);
        return error;
    }
    return error ? error : MMCE_FS_REPLY;
}

int mmce_fs_close_dir(const mc_link_t* link, unsigned slot, uint8_t handle, uint8_t* result) {
    op_args_t args = {handle, 0, 0, 0, {0, 0}, 0};
    return staged_run(link, slot, MMCE_FS_CLOSE_DIR, send_handle_params, &args,
                      FRAME_RESULT, FRAME_RESULT, result, 0, 0);
}

/* ---- Disc image commands, EXPERIMENTAL (doc/ps1-mmce-disc.md) ---- */

uint32_t mmce_fs_sector_size(mmce_fs_sector_format_t format) {
    switch (format) {
        case MMCE_FS_SECTOR_DATA: return 2048U;
        case MMCE_FS_SECTOR_RAW_NOSYNC: return 2340U;
        case MMCE_FS_SECTOR_RAW: return 2352U;
        case MMCE_FS_SECTOR_FORM2: return 2328U;
    }
    return 0U;
}

int mmce_fs_open_disc(const mc_link_t* link, unsigned slot, const char* image_path,
                      uint8_t* handle, uint8_t* result) {
    op_args_t args = {0, 0, 0, 0, {image_path, 0}, 0};
    return staged_run(link, slot, MMCE_FS_OPEN_DISC, send_path_params, &args,
                      FRAME_OPEN, FRAME_OPEN, result, handle, 0);
}

int mmce_fs_open_disc_blob(const mc_link_t* link, unsigned slot, uint8_t disc, const char tag[4],
                           uint8_t access, uint8_t* handle, uint8_t* result) {
    op_args_t args = {disc, access, 0, 0, {tag, 0}, 0};
    return staged_run(link, slot, MMCE_FS_OPEN_DISC_BLOB, send_blob_params, &args,
                      FRAME_OPEN, FRAME_OPEN, result, handle, 0);
}

int mmce_fs_close_disc(const mc_link_t* link, unsigned slot, uint8_t handle, uint8_t* result) {
    return staged_close(link, slot, MMCE_FS_CLOSE_DISC, handle, result);
}

int mmce_fs_get_toc(const mc_link_t* link, unsigned slot, uint8_t handle, uint8_t track,
                    mmce_fs_toc_t* toc, uint8_t* result) {
    transaction_t transaction;
    uint8_t bytes[7];
    if (toc)
        *toc = (mmce_fs_toc_t){0, 0, 0};
    int error = begin_transaction(&transaction, link, slot, MMCE_FS_GET_TOC);
    if (error)
        return error;
    error = send_zeroed(&transaction, handle);
    if (!error)
        error = send_zeroed(&transaction, track);
    if (!error)
        error = receive_block(&transaction, bytes, sizeof(bytes));
    if (error) {
        close_transaction(&transaction);
        return error;
    }
    if (result)
        *result = bytes[0];
    if (toc && bytes[0] == MMCE_FS_RESULT_OK)
        *toc = (mmce_fs_toc_t){bytes[1], bytes[2], be32(bytes + 3)};
    return finish_transaction(&transaction);
}

int mmce_fs_get_subq(const mc_link_t* link, unsigned slot, uint8_t handle, uint16_t index,
                     mmce_fs_subq_t* subq, uint8_t* result) {
    transaction_t transaction;
    uint8_t bytes[18];
    if (subq)
        *subq = (mmce_fs_subq_t){0};
    int error = begin_transaction(&transaction, link, slot, MMCE_FS_GET_SUBQ);
    if (error)
        return error;
    error = send_zeroed(&transaction, handle);
    if (!error)
        error = send_zeroed(&transaction, (uint8_t)(index >> 8));
    if (!error)
        error = send_zeroed(&transaction, (uint8_t)index);
    if (!error)
        error = receive_block(&transaction, bytes, sizeof(bytes));
    if (error) {
        close_transaction(&transaction);
        return error;
    }
    if (result)
        *result = bytes[0];
    if (subq && (bytes[0] == MMCE_FS_RESULT_OK || bytes[0] == MMCE_FS_RESULT_RANGE)) {
        subq->count = (uint16_t)(bytes[16] << 8 | bytes[17]);
        if (bytes[0] == MMCE_FS_RESULT_OK) {
            subq->lba = be32(bytes + 1);
            for (unsigned i = 0; i < 10; ++i)
                subq->q[i] = bytes[5 + i];
            subq->flags = bytes[15];
        }
    }
    return finish_transaction(&transaction);
}

int mmce_fs_get_subq_at(const mc_link_t* link, unsigned slot, uint8_t handle, uint32_t lba,
                        uint8_t loc[8], uint8_t* result) {
    transaction_t transaction;
    uint8_t bytes[9];
    int error = begin_transaction(&transaction, link, slot, MMCE_FS_GET_SUBQ_AT);
    if (error)
        return error;
    error = send_zeroed(&transaction, handle);
    for (unsigned shift = 24; !error && shift <= 24; shift -= 8)
        error = send_zeroed(&transaction, (uint8_t)(lba >> shift));
    if (!error)
        error = receive_block(&transaction, bytes, sizeof(bytes));
    if (error) {
        close_transaction(&transaction);
        return error;
    }
    if (result)
        *result = bytes[0];
    if (loc)
        for (unsigned i = 0; i < 8; ++i)
            loc[i] = bytes[0] == MMCE_FS_RESULT_OK ? bytes[1 + i] : 0;
    return finish_transaction(&transaction);
}

int mmce_fs_read_sectors(const mc_link_t* link, unsigned slot, uint8_t handle, uint32_t lba,
                         uint16_t count, mmce_fs_sector_format_t format, uint8_t* data,
                         uint32_t* received, uint8_t* result) {
    op_args_t args = {handle, (uint8_t)format, 0, lba, {0, 0}, count};
    uint32_t size = mmce_fs_sector_size(format);
    if (received)
        *received = 0;
    if (!size || !count || !data || (uint32_t)count > MMCE_FS_MAX_READ_REQUEST / size)
        return MMCE_FS_ARGUMENT;
    return read_impl(link, slot, MMCE_FS_READ_SECTORS, send_read_sectors_params, &args, data,
                     (uint32_t)count * size, 0, 0, received, result);
}
