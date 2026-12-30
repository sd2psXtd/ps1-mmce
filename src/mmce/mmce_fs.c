/* SPDX-License-Identifier: MIT */
/**
 * @file mmce_fs.c
 * @brief MFS1 transfer engine and the core filesystem commands.
 *
 * Wire terms used below (doc/ps1-mmce-fs.md):
 * - transfer: one selection, 81 28 <command> <reserved> ... terminator.
 * - parameter byte: sent by the client, answered 0x00 by the device.
 * - terminator: the last byte of a transfer, clocked without ACK, answered FF.
 * - staged command: the device answers BUSY, the client polls (FS_POLL)
 *   until the final frame.
 * - stream: READ_FILE/READ_AT/READ_SECTORS deliver numbered 256-byte blocks,
 *   WRITE_FILE accepts them; both end with a footer (result, count).
 */
#include "mfs_wire.h"

enum {
    STANDARD_RELOAD = 0x88,
    /** Reserved header byte value that requests the short ACK delay. */
    FAST_ACK_REQUEST = 0xa5,
    /** Stream status: a block follows. */
    STREAM_BLOCK = 0x01,
    /** Stream status: the footer follows. */
    STREAM_FOOTER = 0x02,
    /** Status: the command is still running, poll again. */
    STATUS_BUSY = 0xf0,
    /** Header reply to the subcommand byte. */
    HEADER_ACCEPTED = 0x5a,
    /** Reply of a terminator or of an unknown subcommand. */
    TERMINATOR = 0xff,
};

/* ---- Per-connector settings ---- */

static uint16_t baud_setting[2] = {STANDARD_RELOAD, STANDARD_RELOAD};
static sio_block_ack_t read_ack_setting[2];
static uint8_t fast_ack_setting[2];

void mmce_fs_set_baud(unsigned slot, uint16_t reload) {
    if (slot < 2U)
        baud_setting[slot] = reload ? reload : STANDARD_RELOAD;
}

uint16_t mmce_fs_get_baud(unsigned slot) {
    return slot < 2U ? baud_setting[slot] : STANDARD_RELOAD;
}

void mmce_fs_set_read_ack(unsigned slot, sio_block_ack_t policy) {
    if (slot < 2U && (policy == SIO_BLOCK_ACK_EACH || policy == SIO_BLOCK_ACK_LAST))
        read_ack_setting[slot] = policy;
}

sio_block_ack_t mmce_fs_get_read_ack(unsigned slot) {
    return slot < 2U ? read_ack_setting[slot] : SIO_BLOCK_ACK_EACH;
}

void mmce_fs_set_fast_ack(unsigned slot, int enable) {
    if (slot < 2U)
        fast_ack_setting[slot] = enable != 0;
}

int mmce_fs_get_fast_ack(unsigned slot) {
    return slot < 2U ? fast_ack_setting[slot] : 0;
}

/* ---- Byte level ---- */

/** @brief One selection. */
typedef struct {
    const sio_bus_t *bus;
    int active;                /**< Selected; deselect on close. */
    sio_block_ack_t read_ack;  /**< ACK policy for read payloads. */
} transfer_t;

static int bus_ok(const sio_bus_t *bus, unsigned slot) {
    return bus && bus->select && bus->xfer && bus->deselect && slot < 2U;
}

static void pause(const sio_bus_t *bus, uint32_t microseconds) {
    if (bus->wait_us)
        bus->wait_us(bus->ctx, microseconds);
}

static int exchange(transfer_t *t, uint8_t tx, uint8_t *rx, int ack) {
    return t->bus->xfer(t->bus->ctx, tx, rx, ack) ? MMCE_FS_TRANSPORT : MMCE_FS_OK;
}

/** @brief Deselect if selected. Safe to call more than once. */
static void close_transfer(transfer_t *t) {
    if (t->active)
        t->bus->deselect(t->bus->ctx);
    t->active = 0;
}

/** @brief Close the transfer and pass the error through. */
static int fail(transfer_t *t, int error) {
    close_transfer(t);
    return error;
}

/** @brief Send a parameter byte; the device answers 0x00. */
static int send_byte(transfer_t *t, uint8_t value) {
    uint8_t reply;
    int error = exchange(t, value, &reply, 1);
    if (error)
        return error;
    return reply == 0x00 ? MMCE_FS_OK : MMCE_FS_REPLY;
}

static int send_u16(transfer_t *t, uint16_t value) {
    int error = send_byte(t, (uint8_t)(value >> 8));
    return error ? error : send_byte(t, (uint8_t)value);
}

/** @brief Receive one reply byte with ACK. */
static int receive_byte(transfer_t *t, uint8_t *value) {
    return exchange(t, 0x00, value, 1);
}

/**
 * @brief Receive length bytes with the given ACK policy, through the bus's
 * receive_block() when it has one.
 */
static int receive_with(transfer_t *t, uint8_t *data, uint16_t length, sio_block_ack_t ack) {
    if (t->bus->receive_block)
        return t->bus->receive_block(t->bus->ctx, data, length, ack) ? MMCE_FS_TRANSPORT
                                                                     : MMCE_FS_OK;
    for (uint16_t i = 0; i < length; ++i) {
        int last = i + 1U == length;
        int error = exchange(t, 0x00, &data[i], ack == SIO_BLOCK_ACK_EACH || last);
        if (error)
            return error;
    }
    return MMCE_FS_OK;
}

/** @brief Receive a fixed field; every byte is ACKed. */
static int receive_fixed(transfer_t *t, uint8_t *data, uint16_t length) {
    return receive_with(t, data, length, SIO_BLOCK_ACK_EACH);
}

/** @brief Clock the terminator, check it and end the transfer. */
static int finish(transfer_t *t) {
    uint8_t reply;
    int error = exchange(t, 0x00, &reply, 0);
    close_transfer(t);
    if (error)
        return error;
    return reply == TERMINATOR ? MMCE_FS_OK : MMCE_FS_REPLY;
}

static uint16_t be16(const uint8_t *bytes) {
    return (uint16_t)((bytes[0] << 8) | bytes[1]);
}

static uint32_t be32(const uint8_t *bytes) {
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

static uint64_t be64(const uint8_t *bytes) {
    return ((uint64_t)be32(bytes) << 32) | be32(bytes + 4);
}

/* ---- Transfer level ---- */

/**
 * @brief Select and send the header 81 28 <command> <reserved>.
 *
 * The header runs at the standard rate. Once the device has accepted the
 * subcommand, the rest of the transfer uses the slot's payload reload. The
 * reserved byte carries the fast ACK request where the rate allows it; a
 * device that does not know the subcommand answers FF there.
 */
static int begin(transfer_t *t, const sio_bus_t *bus, unsigned slot, uint8_t command) {
    uint16_t reload = mmce_fs_get_baud(slot);
    uint8_t reserved = 0x00;
    uint8_t reply;
    int error;

    t->bus = bus;
    t->active = 0;
    t->read_ack = mmce_fs_get_read_ack(slot);
    if (!bus_ok(bus, slot))
        return MMCE_FS_ARGUMENT;
    error = bus->select(bus->ctx, slot);
    if (error)
        return error == MMCE_FS_BUSY ? MMCE_FS_BUSY : MMCE_FS_TRANSPORT;
    t->active = 1;

    if (exchange(t, 0x81, &reply, 1) || exchange(t, 0x28, &reply, 1) ||
        exchange(t, command, &reply, 1))
        return fail(t, MMCE_FS_TRANSPORT);
    if (reply != HEADER_ACCEPTED)
        return fail(t, MMCE_FS_REPLY);
    if (reload != STANDARD_RELOAD && (!bus->set_baud || bus->set_baud(bus->ctx, reload)))
        return fail(t, MMCE_FS_TRANSPORT);

    if (mmce_fs_get_fast_ack(slot) && reload != STANDARD_RELOAD &&
        reload <= MMCE_FS_FAST_ACK_MAX_RELOAD)
        reserved = FAST_ACK_REQUEST;
    error = exchange(t, reserved, &reply, 1);
    /* Checked before the error: the device does not ACK an unknown command. */
    if (reply == TERMINATOR)
        return fail(t, MMCE_FS_UNSUPPORTED);
    if (error)
        return fail(t, error);
    return reply == 0x00 ? MMCE_FS_OK : fail(t, MMCE_FS_REPLY);
}

/* ---- Requests ---- */

void mfs_request(mfs_request_t *request, uint8_t command) {
    request->command = command;
    request->length = 0;
    request->paths = 0;
}

void mfs_put8(mfs_request_t *request, uint8_t value) {
    if (request->length < sizeof(request->params))
        request->params[request->length++] = value;
}

void mfs_put16(mfs_request_t *request, uint16_t value) {
    mfs_put8(request, (uint8_t)(value >> 8));
    mfs_put8(request, (uint8_t)value);
}

void mfs_put32(mfs_request_t *request, uint32_t value) {
    mfs_put16(request, (uint16_t)(value >> 16));
    mfs_put16(request, (uint16_t)value);
}

void mfs_put64(mfs_request_t *request, uint64_t value) {
    mfs_put32(request, (uint32_t)(value >> 32));
    mfs_put32(request, (uint32_t)value);
}

void mfs_put_path(mfs_request_t *request, const char *path, int root_ok) {
    if (request->paths < 2U) {
        request->path[request->paths] = path;
        request->root_ok[request->paths] = root_ok != 0;
        ++request->paths;
    }
}

/** @brief Wire length of a path including the NUL; 0 for the root or if invalid. */
static uint16_t path_length(const char *path) {
    uint16_t length = 1;
    if (!*path)
        return 0;
    while (*path++) {
        if (length == MMCE_FS_MAX_PATH)
            return 0;
        ++length;
    }
    return length;
}

/** @brief Check the paths of a request, so a bad one is rejected before any I/O. */
static int request_valid(const mfs_request_t *request) {
    for (unsigned i = 0; i < request->paths; ++i) {
        const char *path = request->path[i];
        if (!path || (!path_length(path) && !(request->root_ok[i] && !*path)))
            return 0;
    }
    return 1;
}

/** @brief Send the parameters and paths of a request. */
static int send_request(transfer_t *t, const mfs_request_t *request) {
    int error = MMCE_FS_OK;
    for (unsigned i = 0; !error && i < request->length; ++i)
        error = send_byte(t, request->params[i]);
    for (unsigned i = 0; !error && i < request->paths; ++i) {
        const char *path = request->path[i];
        uint16_t length = path_length(path);
        error = send_u16(t, length);
        for (uint16_t j = 0; !error && j < length; ++j)
            error = send_byte(t, (uint8_t)path[j]);
    }
    return error;
}

/** @brief Begin a transfer and send the request. */
static int begin_request(transfer_t *t, const sio_bus_t *bus, unsigned slot,
                         const mfs_request_t *request) {
    int error = begin(t, bus, slot, request->command);
    if (!error)
        error = send_request(t, request);
    return error ? fail(t, error) : MMCE_FS_OK;
}

/* ---- Frames ---- */

/**
 * @brief Receive the rest of a final frame whose result byte is @p first,
 * then the terminator. Closes the transfer.
 */
static int receive_frame(transfer_t *t, mfs_frame_t shape, uint8_t first, uint8_t *result,
                         uint8_t *handle, uint64_t *position) {
    uint8_t bytes[8];
    int error = MMCE_FS_OK;

    *result = first;
    if (shape == MFS_FRAME_HANDLE) {
        error = receive_byte(t, bytes);
        if (!error && handle)
            *handle = bytes[0];
        /* A failed open carries handle FF. */
        if (!error && first != MMCE_FS_RESULT_OK && bytes[0] != 0xff)
            error = MMCE_FS_REPLY;
    } else if (shape == MFS_FRAME_POSITION) {
        error = receive_fixed(t, bytes, sizeof(bytes));
        if (!error && position)
            *position = be64(bytes);
    }
    return error ? fail(t, error) : finish(t);
}

/**
 * @brief Receive a stream footer (marker already read): result, count:u32,
 * then the terminator. Closes the transfer.
 */
static int receive_footer(transfer_t *t, uint8_t marker, uint8_t *result, uint32_t *count) {
    uint8_t bytes[5];
    int error;

    if (marker != STREAM_FOOTER)
        return fail(t, MMCE_FS_REPLY);
    error = receive_fixed(t, bytes, sizeof(bytes));
    if (error)
        return fail(t, error);
    *result = bytes[0];
    *count = be32(bytes + 1);
    return finish(t);
}

/**
 * @brief Wait the poll delay, start an FS_POLL transfer and read its status.
 * On success the transfer stays open for the frame that follows the status.
 */
static int poll(transfer_t *t, const sio_bus_t *bus, unsigned slot, uint8_t *status) {
    int error;

    pause(bus, MMCE_FS_POLL_DELAY_US);
    error = begin(t, bus, slot, MFS_POLL);
    if (error)
        return error;
    error = send_byte(t, 0x00);
    if (!error)
        error = receive_byte(t, status);
    return error ? fail(t, error) : MMCE_FS_OK;
}

/**
 * @brief Poll until the status is not BUSY.
 * @return With the transfer open and *status set, or a client error.
 */
static int poll_until_ready(transfer_t *t, const sio_bus_t *bus, unsigned slot,
                            uint8_t *status, unsigned limit) {
    for (unsigned polls = 0; polls < limit; ++polls) {
        int error = poll(t, bus, slot, status);
        if (error)
            return error;
        if (*status != STATUS_BUSY)
            return MMCE_FS_OK;
        error = finish(t);
        if (error)
            return error;
    }
    return MMCE_FS_REPLY;
}

/* ---- Staged commands ---- */

int mfs_run(const sio_bus_t *bus, unsigned slot, const mfs_request_t *request,
            mfs_frame_t immediate, mfs_frame_t polled, uint8_t *result,
            uint8_t *handle, uint64_t *position) {
    uint8_t local_result;

    if (!result)
        result = &local_result;
    if (!request_valid(request))
        return MMCE_FS_ARGUMENT;
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        transfer_t t;
        uint8_t first;
        int error = begin_request(&t, bus, slot, request);
        if (!error)
            error = receive_byte(&t, &first);
        if (error)
            return fail(&t, error);
        if (first == STATUS_BUSY) {
            error = finish(&t);
            if (!error)
                error = poll_until_ready(&t, bus, slot, &first,
                                         request->command == MFS_CLOSE_FILE ? MMCE_FS_CLOSE_POLL_LIMIT : MMCE_FS_POLL_LIMIT);
            return error ? error : receive_frame(&t, polled, first, result, handle, position);
        }
        error = receive_frame(&t, immediate, first, result, handle, position);
        /* INTERNAL at once: the device is busy with another command. */
        if (error || *result != MMCE_FS_RESULT_INTERNAL)
            return error;
        pause(bus, MMCE_FS_POLL_DELAY_US);
    }
    return MMCE_FS_REPLY;
}

int mfs_query(const sio_bus_t *bus, unsigned slot, const mfs_request_t *request,
              uint8_t *reply, uint8_t length) {
    transfer_t t;
    int error;

    if (!request_valid(request))
        return MMCE_FS_ARGUMENT;
    error = begin_request(&t, bus, slot, request);
    if (!error)
        error = receive_fixed(&t, reply, length);
    return error ? fail(&t, error) : finish(&t);
}

/* ---- Streams ---- */

/**
 * @brief Submit a stream request.
 *
 * The device accepts it with BUSY (*pending = 1). An immediate footer is a
 * rejection; an INTERNAL one is retried, any other is final (*pending = 0).
 * READ_AT may also start streaming at once: then *pending = 1, @p t stays
 * open and *status is STREAM_BLOCK.
 */
static int start_stream(transfer_t *t, const sio_bus_t *bus, unsigned slot,
                        const mfs_request_t *request, uint8_t *result, int *pending,
                        uint8_t *status) {
    *pending = 0;
    *status = 0;
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        uint8_t first;
        uint32_t count;
        int error = begin_request(t, bus, slot, request);
        if (!error)
            error = receive_byte(t, &first);
        if (error)
            return fail(t, error);
        if (first == STATUS_BUSY) {
            *pending = 1;
            return finish(t);
        }
        if (first == STREAM_BLOCK && request->command == MFS_READ_AT) {
            *pending = 1;
            *status = first;
            return MMCE_FS_OK;
        }
        error = receive_footer(t, first, result, &count);
        if (error)
            return error;
        if (count)
            return MMCE_FS_REPLY;
        if (*result != MMCE_FS_RESULT_INTERNAL)
            return MMCE_FS_OK;
        pause(bus, MMCE_FS_POLL_DELAY_US);
    }
    return MMCE_FS_REPLY;
}

/** @brief Progress of one read stream. */
typedef struct {
    uint8_t *data;
    mmce_fs_read_sink_t sink;
    void *sink_ctx;
    uint32_t requested;
    uint32_t total;     /**< Bytes received so far. */
    uint16_t sequence;  /**< Number of the next block. */
    int done;
} read_stream_t;

/**
 * @brief Receive one block: sequence:u16, length:u16, payload, then the
 * availability byte (1: another block follows in this transfer).
 */
static int receive_block(transfer_t *t, read_stream_t *stream, uint8_t *available) {
    uint32_t remaining = stream->requested - stream->total;
    uint16_t expected = remaining > MMCE_FS_BLOCK_SIZE ? MMCE_FS_BLOCK_SIZE : (uint16_t)remaining;
    uint8_t header[4];
    uint16_t length;
    int error;

    error = receive_fixed(t, header, sizeof(header));
    if (error)
        return error;
    length = be16(header + 2);
    if (be16(header) != stream->sequence || !length || length > expected)
        return MMCE_FS_REPLY;
    error = receive_with(t, stream->sink ? stream->data : stream->data + stream->total,
                         length, t->read_ack);
    if (!error)
        error = receive_byte(t, available);
    if (error)
        return error;
    /* A short (final) block cannot announce another one. */
    if (*available > 1U || (length < expected && *available))
        return MMCE_FS_REPLY;
    if (stream->sink)
        stream->sink(stream->sink_ctx, stream->data, length);
    stream->total += length;
    ++stream->sequence;
    return MMCE_FS_OK;
}

/**
 * @brief Receive the blocks that are ready in this transfer, or the footer.
 * Availability 0 ends the transfer; the caller polls for more.
 * The caller closes the transfer on errors.
 */
static int receive_ready_blocks(transfer_t *t, uint8_t status, read_stream_t *stream,
                                uint8_t *result) {
    uint32_t count;
    int error;

    while (status == STREAM_BLOCK) {
        uint8_t available;
        error = receive_block(t, stream, &available);
        if (error)
            return error;
        if (!available) {
            error = finish(t);
            stream->done = !error && stream->total == stream->requested;
            if (stream->done)
                *result = MMCE_FS_RESULT_OK;
            return error;
        }
        error = receive_byte(t, &status);
        if (error)
            return error;
        if (status != STREAM_BLOCK && status != STREAM_FOOTER)
            return MMCE_FS_REPLY;
    }
    if (status != STREAM_FOOTER) {
        /* A bare result: the session was lost or aborted. */
        *result = status;
        error = finish(t);
        return error ? error : MMCE_FS_REPLY;
    }
    error = receive_footer(t, status, result, &count);
    if (error)
        return error;
    if (count != stream->total)
        return MMCE_FS_REPLY;
    stream->done = 1;
    return MMCE_FS_OK;
}

int mfs_read(const sio_bus_t *bus, unsigned slot, const mfs_request_t *request,
             uint8_t *data, uint32_t requested, mmce_fs_read_sink_t sink, void *sink_ctx,
             uint32_t *received, uint8_t *result) {
    read_stream_t stream;
    uint8_t local_result;
    transfer_t t;
    uint8_t status;
    unsigned idle_polls = 0;
    int pending;
    int error;

    if (received)
        *received = 0;
    if (!result)
        result = &local_result;
    if ((!data && requested) || requested > MMCE_FS_MAX_READ_REQUEST)
        return MMCE_FS_ARGUMENT;
    /* Field by field: an aggregate initializer of this size can compile to a
       memset call, which freestanding consumers need not provide. */
    stream.data = data;
    stream.sink = sink;
    stream.sink_ctx = sink_ctx;
    stream.requested = requested;
    stream.total = 0;
    stream.sequence = 0;
    stream.done = 0;

    error = start_stream(&t, bus, slot, request, result, &pending, &status);
    if (error || !pending)
        return error;
    if (status == STREAM_BLOCK) {
        /* READ_AT served from the read-ahead ring in the same transfer. */
        error = receive_ready_blocks(&t, status, &stream, result);
        close_transfer(&t);
    }
    while (!error && !stream.done) {
        error = poll(&t, bus, slot, &status);
        if (error)
            break;
        if (status == STATUS_BUSY) {
            error = finish(&t);
            if (!error && ++idle_polls >= MMCE_FS_POLL_LIMIT)
                error = MMCE_FS_REPLY;
            continue;
        }
        idle_polls = 0;
        error = receive_ready_blocks(&t, status, &stream, result);
        close_transfer(&t);
    }
    if (received)
        *received = stream.total;
    return error;
}

/* ---- Session ---- */

int mmce_fs_abort_step(const sio_bus_t *bus, unsigned slot) {
    transfer_t t;
    uint8_t reply;
    int error;

    if (!bus_ok(bus, slot))
        return MMCE_FS_ARGUMENT;
    /* ABORT has no reserved byte and always runs at the standard rate. */
    error = bus->select(bus->ctx, slot);
    if (error)
        return error == MMCE_FS_BUSY ? MMCE_FS_BUSY : MMCE_FS_TRANSPORT;
    t.bus = bus;
    t.active = 1;
    if (exchange(&t, 0x81, &reply, 1) || exchange(&t, 0x28, &reply, 1) ||
        exchange(&t, MFS_ABORT, &reply, 1))
        return fail(&t, MMCE_FS_TRANSPORT);
    if (reply != HEADER_ACCEPTED)
        return fail(&t, MMCE_FS_REPLY);
    if (exchange(&t, 0x00, &reply, 0))
        return fail(&t, MMCE_FS_TRANSPORT);
    if (reply == TERMINATOR) {
        close_transfer(&t);
        return MMCE_FS_OK; /* idle */
    }
    if (reply != STATUS_BUSY)
        return fail(&t, MMCE_FS_REPLY);
    error = finish(&t);
    return error ? error : 1;
}

int mmce_fs_abort(const sio_bus_t *bus, unsigned slot) {
    for (unsigned attempt = 0; attempt < MMCE_FS_POLL_LIMIT; ++attempt) {
        int error;
        if (attempt && bus)
            pause(bus, MMCE_FS_POLL_DELAY_US);
        error = mmce_fs_abort_step(bus, slot);
        if (error != 1)
            return error;
    }
    return MMCE_FS_REPLY;
}

int mmce_fs_get_capabilities(const sio_bus_t *bus, unsigned slot,
                             mmce_fs_capabilities_t *capabilities, uint8_t *result) {
    transfer_t t;
    uint8_t bytes[18];
    int error;

    if (result)
        *result = MMCE_FS_RESULT_INTERNAL;
    error = begin(&t, bus, slot, MFS_GET_CAPABILITIES);
    if (error)
        return error;
    error = receive_fixed(&t, bytes, sizeof(bytes));
    /* bytes: result, "MFS1", version:u16, buffers, block shift,
       max blocks:u16, max write:u16, max path:u16, handles, flags, FF */
    if (!error && (bytes[0] != MMCE_FS_RESULT_OK || bytes[1] != 'M' || bytes[2] != 'F' ||
                   bytes[3] != 'S' || bytes[4] != '1' || bytes[8] >= 16U || bytes[17] != 0xff))
        error = MMCE_FS_REPLY;
    if (error)
        return fail(&t, error);
    if (result)
        *result = bytes[0];
    if (capabilities) {
        capabilities->version = be16(bytes + 5);
        capabilities->buffer_count = bytes[7];
        capabilities->read_block_size = (uint16_t)(1U << bytes[8]);
        capabilities->max_read_blocks = be16(bytes + 9);
        capabilities->max_transfer = be16(bytes + 11);
        capabilities->max_path = be16(bytes + 13);
        capabilities->max_handles = bytes[15];
        capabilities->flags = bytes[16];
    }
    return finish(&t);
}

/* ---- Files ---- */

/** @brief A staged command with a path and a result frame. */
static int run_path(const sio_bus_t *bus, unsigned slot, uint8_t command, const char *path,
                    uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, command);
    mfs_put_path(&request, path, 0);
    return mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_RESULT, result, 0, 0);
}

/** @brief A staged command with a handle and a result frame. */
static int run_handle(const sio_bus_t *bus, unsigned slot, uint8_t command, uint8_t handle,
                      uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, command);
    mfs_put8(&request, handle);
    return mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_RESULT, result, 0, 0);
}

/** @brief READ_FILE and READ_AT length fields: block count, final block length. */
static void put_read_length(mfs_request_t *request, uint32_t requested) {
    uint16_t blocks = (uint16_t)((requested + MMCE_FS_BLOCK_SIZE - 1U) / MMCE_FS_BLOCK_SIZE);
    uint16_t final_length = blocks ? (uint16_t)(requested - (blocks - 1U) * MMCE_FS_BLOCK_SIZE) : 0U;
    mfs_put16(request, blocks);
    mfs_put16(request, final_length);
}

int mmce_fs_open_file(const sio_bus_t *bus, unsigned slot, uint8_t flags, const char *path,
                      uint8_t *handle, uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, MFS_OPEN_FILE);
    mfs_put8(&request, flags);
    mfs_put_path(&request, path, 0);
    return mfs_run(bus, slot, &request, MFS_FRAME_HANDLE, MFS_FRAME_HANDLE, result, handle, 0);
}

int mmce_fs_close_file(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint8_t *result) {
    return run_handle(bus, slot, MFS_CLOSE_FILE, handle, result);
}

int mmce_fs_read_file(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint8_t *data,
                      uint32_t requested, uint32_t *received, uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, MFS_READ_FILE);
    mfs_put8(&request, handle);
    put_read_length(&request, requested);
    return mfs_read(bus, slot, &request, data, requested, 0, 0, received, result);
}

int mmce_fs_read_file_stream(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                             uint8_t *scratch, uint32_t requested,
                             mmce_fs_read_sink_t sink, void *sink_ctx,
                             uint32_t *received, uint8_t *result) {
    mfs_request_t request;
    if (!scratch || !sink)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_READ_FILE);
    mfs_put8(&request, handle);
    put_read_length(&request, requested);
    return mfs_read(bus, slot, &request, scratch, requested, sink, sink_ctx, received, result);
}

int mmce_fs_read_at(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint32_t offset,
                    uint8_t *data, uint32_t requested, uint32_t *received,
                    uint8_t *result) {
    mfs_request_t request;
    if (received)
        *received = 0;
    if (requested > UINT32_MAX - offset)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_READ_AT);
    mfs_put8(&request, handle);
    mfs_put32(&request, offset);
    put_read_length(&request, requested);
    return mfs_read(bus, slot, &request, data, requested, 0, 0, received, result);
}

/**
 * @brief Send one write block (sequence:u16, length:u16, payload) in a
 * transfer opened by a poll. The device answers BUSY after the payload.
 */
static int send_write_block(transfer_t *t, const uint8_t *data, uint32_t requested,
                            uint32_t *total, uint16_t *sequence) {
    uint32_t remaining = requested - *total;
    uint16_t length = remaining > MMCE_FS_BLOCK_SIZE ? MMCE_FS_BLOCK_SIZE : (uint16_t)remaining;
    uint8_t status;
    int error;

    if (*total >= requested)
        return MMCE_FS_REPLY;
    error = send_u16(t, *sequence);
    if (!error)
        error = send_u16(t, length);
    for (uint16_t i = 0; !error && i < length; ++i)
        error = send_byte(t, data[*total + i]);
    if (error)
        return error;
    *total += length;
    ++*sequence;
    error = receive_byte(t, &status);
    if (error)
        return error;
    return status == STATUS_BUSY ? finish(t) : MMCE_FS_REPLY;
}

int mmce_fs_write_file(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                       const uint8_t *data, uint32_t requested, uint32_t *written,
                       uint8_t *result) {
    mfs_request_t request;
    uint8_t local_result;
    uint32_t total = 0;
    uint32_t accepted = 0;
    uint16_t sequence = 0;
    unsigned idle_polls = 0;
    transfer_t t;
    uint8_t status;
    int pending;
    int error;

    if (written)
        *written = 0;
    if (!result)
        result = &local_result;
    if ((!data && requested) || requested > MMCE_FS_MAX_WRITE_TRANSFER)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_WRITE_FILE);
    mfs_put8(&request, handle);
    mfs_put32(&request, requested);
    error = start_stream(&t, bus, slot, &request, result, &pending, &status);
    if (error || !pending)
        return error;

    /* The device asks for each block with STREAM_BLOCK, then sends the footer. */
    for (;;) {
        error = poll(&t, bus, slot, &status);
        if (error)
            return error;
        if (status == STATUS_BUSY) {
            error = finish(&t);
            if (!error && ++idle_polls >= MMCE_FS_POLL_LIMIT)
                error = MMCE_FS_REPLY;
            if (error)
                return error;
            continue;
        }
        idle_polls = 0;
        if (status == STREAM_BLOCK) {
            error = send_write_block(&t, data, requested, &total, &sequence);
            close_transfer(&t);
            if (error)
                return error;
            continue;
        }
        if (status == STREAM_FOOTER)
            break;
        /* A bare result: the session was lost or aborted. */
        *result = status;
        error = finish(&t);
        return error ? error : MMCE_FS_REPLY;
    }
    error = receive_footer(&t, status, result, &accepted);
    if (!error && (accepted > total || (*result == MMCE_FS_RESULT_OK && accepted != requested)))
        error = MMCE_FS_REPLY;
    if (!error && written)
        *written = accepted;
    return error;
}

int mmce_fs_seek_file(const sio_bus_t *bus, unsigned slot, uint8_t handle, int64_t offset,
                      uint8_t whence, uint64_t *position, uint8_t *result) {
    mfs_request_t request;
    uint8_t local_result;
    int error;

    if (!result)
        result = &local_result;
    if (whence > 2U || (whence == 0U && offset < 0))
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_SEEK_FILE);
    mfs_put8(&request, handle);
    mfs_put64(&request, (uint64_t)offset);
    mfs_put8(&request, whence);
    error = mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_POSITION, result, 0,
                    position);
    if (!error && position && *result != MMCE_FS_RESULT_OK)
        *position = 0;
    return error;
}

int mmce_fs_remove_file(const sio_bus_t *bus, unsigned slot, const char *path, uint8_t *result) {
    return run_path(bus, slot, MFS_REMOVE_FILE, path, result);
}

int mmce_fs_rename(const sio_bus_t *bus, unsigned slot, const char *source,
                   const char *destination, uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, MFS_RENAME);
    mfs_put_path(&request, source, 0);
    mfs_put_path(&request, destination, 0);
    return mfs_run(bus, slot, &request, MFS_FRAME_RESULT, MFS_FRAME_RESULT, result, 0, 0);
}

/* ---- Directories ---- */

int mmce_fs_create_dir(const sio_bus_t *bus, unsigned slot, const char *path, uint8_t *result) {
    return run_path(bus, slot, MFS_CREATE_DIR, path, result);
}

int mmce_fs_remove_dir(const sio_bus_t *bus, unsigned slot, const char *path, uint8_t *result) {
    return run_path(bus, slot, MFS_REMOVE_DIR, path, result);
}

int mmce_fs_open_dir(const sio_bus_t *bus, unsigned slot, const char *path, uint8_t *handle,
                     uint8_t *result) {
    mfs_request_t request;
    mfs_request(&request, MFS_OPEN_DIR);
    mfs_put_path(&request, path, 1);
    return mfs_run(bus, slot, &request, MFS_FRAME_HANDLE, MFS_FRAME_HANDLE, result, handle, 0);
}

/**
 * @brief Receive a directory entry after its OK status: type, size:u64,
 * name length:u16, name with NUL, then BUSY and the terminator. The whole
 * entry is consumed even when the name does not fit.
 */
static int receive_entry(transfer_t *t, mmce_fs_dir_entry_t *entry, char *name,
                         uint16_t capacity) {
    uint8_t header[11];
    uint8_t byte;
    uint16_t length;
    int malformed;
    int error;

    error = receive_fixed(t, header, sizeof(header));
    if (error)
        return error;
    length = be16(header + 9);
    if (!length || length > MMCE_FS_MAX_PATH)
        return MMCE_FS_REPLY;
    malformed = header[0] > MMCE_FS_TYPE_DIRECTORY;
    for (uint16_t i = 0; i < length; ++i) {
        error = receive_byte(t, &byte);
        if (error)
            return error;
        /* Exactly the last name byte is the NUL. */
        if ((i + 1U == length) != (byte == 0))
            malformed = 1;
        if (name && i < capacity)
            name[i] = (char)byte;
    }
    if (name && capacity)
        name[length < capacity ? length - 1U : capacity - 1U] = 0;
    /* The device then prepares the next entry; a new READ_DIR fetches it. */
    error = receive_byte(t, &byte);
    if (error)
        return error;
    if (byte != STATUS_BUSY)
        return MMCE_FS_REPLY;
    error = finish(t);
    if (error)
        return error;
    if (malformed)
        return MMCE_FS_REPLY;
    if (entry) {
        entry->type = header[0];
        entry->size = be64(header + 1);
        entry->name_length = (uint16_t)(length - 1U);
    }
    return name && capacity < length ? MMCE_FS_RANGE : MMCE_FS_OK;
}

int mmce_fs_read_dir(const sio_bus_t *bus, unsigned slot, uint8_t handle,
                     mmce_fs_dir_entry_t *entry, char *name, uint16_t name_capacity,
                     uint8_t *result) {
    mfs_request_t request;
    uint8_t local_result;
    transfer_t t;
    uint8_t status;
    int error;

    if (!result)
        result = &local_result;
    if (name && name_capacity)
        name[0] = 0;
    if (!name && name_capacity)
        return MMCE_FS_ARGUMENT;
    mfs_request(&request, MFS_READ_DIR);
    mfs_put8(&request, handle);

    /* Unlike other commands, an entry only ever arrives through POLL. */
    for (unsigned attempt = 0;; ++attempt) {
        if (attempt == MMCE_FS_POLL_LIMIT)
            return MMCE_FS_REPLY;
        error = begin_request(&t, bus, slot, &request);
        if (!error)
            error = receive_byte(&t, &status);
        if (error)
            return fail(&t, error);
        if (status == STATUS_BUSY)
            break;
        /* An immediate bare result; INTERNAL: busy fetching, retry. OK
           without an entry is malformed. */
        *result = status;
        error = finish(&t);
        if (!error && status == MMCE_FS_RESULT_OK)
            error = MMCE_FS_REPLY;
        if (error || status != MMCE_FS_RESULT_INTERNAL)
            return error;
        pause(bus, MMCE_FS_POLL_DELAY_US);
    }
    error = finish(&t);
    if (!error)
        error = poll_until_ready(&t, bus, slot, &status, MMCE_FS_POLL_LIMIT);
    if (error)
        return error;
    *result = status;
    if (status != MMCE_FS_RESULT_OK)
        return finish(&t); /* EOF or an error */
    error = receive_entry(&t, entry, name, name_capacity);
    close_transfer(&t);
    return error;
}

int mmce_fs_close_dir(const sio_bus_t *bus, unsigned slot, uint8_t handle, uint8_t *result) {
    return run_handle(bus, slot, MFS_CLOSE_DIR, handle, result);
}

int mmce_fs_close_all(const sio_bus_t *bus, unsigned slot, uint8_t *result) {
    return run_handle(bus, slot, MFS_CLOSE_ALL, 0, result);
}
