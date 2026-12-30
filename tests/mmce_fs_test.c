/* SPDX-License-Identifier: MIT */
#include "mmce/mmce_disc.h"
#include "mmce/mmce_fs.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Scripted fake device.  A staged operation spans several transfers; each
   transfer is a separate /CS assertion with its own expected byte script.
   Transfers are appended with transfer(); the fake link splits the
   script at the recorded boundaries. */
static uint8_t expected_tx[65536], reply[65536];
static int expected_ack[65536];
static unsigned offset, segment_start;
static unsigned transfer_start[MMCE_FS_POLL_LIMIT + 2], transfer_length[MMCE_FS_POLL_LIMIT + 2], transfer_count, transfer_next;
static unsigned position, base, begins, ends, waits, baud_calls;
static uint32_t waited_us;
static uint16_t last_baud;
static unsigned block_calls, block_bytes, fail_at, noack_at;
static int select_result;
static int allow_early_end;

static int select(void* context, unsigned slot) {
    (void)context;
    assert(slot == 1);
    if (select_result)
        return select_result;
    assert(transfer_next < transfer_count);
    base = transfer_start[transfer_next];
    segment_start = base + transfer_length[transfer_next];
    position = 0;
    ++begins;
    ++transfer_next;
    return 0;
}
static int xfer(void* context, uint8_t tx, uint8_t* rx, int ack) {
    unsigned at = base + position;
    (void)context;
    assert(at < segment_start);
    assert(tx == expected_tx[at]);
    assert(ack == expected_ack[at]);
    *rx = reply[at];
    ++position;
    if (at == noack_at)
        return -3; /* byte received, no ACK */
    return at == fail_at ? -2 : 0;
}
static void deselect(void* context) {
    (void)context;
    assert(position <= segment_start - base);
    if (!allow_early_end)
        assert(position == segment_start - base);
    ++ends;
}
static void wait_us(void* context, uint32_t microseconds) {
    (void)context;
    /* Only poll/retry cadence waits count here. */
    if (microseconds == MMCE_FS_POLL_DELAY_US) {
        ++waits;
        waited_us += microseconds;
    }
}
static int set_baud(void* context, uint16_t baud) {
    (void)context;
    ++baud_calls;
    last_baud = baud;
    return 0;
}
static int receive_block(void* context, uint8_t* data, uint32_t length, sio_block_ack_t ack_policy) {
    assert(ack_policy == SIO_BLOCK_ACK_EACH || ack_policy == SIO_BLOCK_ACK_LAST);
    ++block_calls;
    block_bytes += length;
    for (uint32_t i = 0; i < length; ++i) {
        int ack = ack_policy == SIO_BLOCK_ACK_EACH || i + 1U == length;
        int error = xfer(context, 0, &data[i], ack);
        if (error)
            return error;
    }
    return 0;
}
static sio_bus_t link = {0, select, xfer, deselect, wait_us, set_baud, 0, 0, 0};

static void reset_script(void) {
    memset(expected_tx, 0, sizeof(expected_tx));
    memset(reply, 0, sizeof(reply));
    for (unsigned i = 0; i < sizeof(expected_ack) / sizeof(*expected_ack); ++i)
        expected_ack[i] = 1;
    offset = segment_start = 0;
    transfer_count = transfer_next = 0;
    position = base = 0;
    begins = ends = waits = baud_calls = 0;
    last_baud = 0;
    waited_us = 0;
    block_calls = block_bytes = 0;
    fail_at = noack_at = (unsigned)-1;
    select_result = 0;
    allow_early_end = 0;
}
/* Closes the current transfer segment and starts a new one. */
static void next_transfer(void) {
    assert(transfer_count < sizeof(transfer_start) / sizeof(*transfer_start));
    transfer_start[transfer_count] = segment_start;
    transfer_length[transfer_count++] = offset - segment_start;
    segment_start = offset;
}
/* Appends one exchange: the client sends `tx`, the device answers `rx`. */
static void add(uint8_t tx, uint8_t rx, int ack) {
    assert(offset < sizeof(reply));
    expected_tx[offset] = tx;
    reply[offset] = rx;
    expected_ack[offset] = ack;
    ++offset;
}
/* Standard transfer head: flag, command, 0x5A, 0x00 placeholder. */
static void head(uint8_t command) {
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(command, 0x5a, 1);
    add(0x00, 0x00, 1);
}
/* Device answers BUSY, client terminates the transfer. */
static void busy(void) {
    add(0x00, 0xf0, 1);
    add(0x00, 0xff, 0);
}
/* Client terminates the transfer (terminator byte). */
static void term(void) {
    add(0x00, 0xff, 0);
}
/* Standard poll head: flag, 0x28, 0x0D, placeholder, poll accepted. */
static void poll_head(void) {
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0d, 0x5a, 1);
    add(0x00, 0x00, 1);
    add(0x00, 0x00, 1);
}

static void stream_params(uint8_t command, uint32_t length);
static void block_header(unsigned sequence, unsigned length);

typedef struct {
    unsigned offset;
    unsigned calls;
} sink_state_t;

static void check_stream_sink(void *context, const uint8_t *data, uint16_t length) {
    sink_state_t *state = context;
    for (unsigned i = 0; i < length; ++i)
        assert(data[i] == (uint8_t)(state->offset + i));
    state->offset += length;
    ++state->calls;
}

static void test_stream_sink(sio_block_ack_t policy) {
    uint8_t scratch[MMCE_FS_BLOCK_SIZE];
    uint32_t received;
    uint8_t result;
    sink_state_t sink = {0, 0};

    mmce_fs_set_read_ack(1, policy);
    assert(mmce_fs_get_read_ack(1) == policy);
    assert(mmce_fs_get_read_ack(0) == SIO_BLOCK_ACK_EACH);
    reset_script();
    stream_params(3, 257);
    busy();
    next_transfer();
    poll_head();
    block_header(0, 256);
    for (unsigned i = 0; i < 256; ++i)
        add(0, (uint8_t)i, policy == SIO_BLOCK_ACK_EACH ||
            (policy == SIO_BLOCK_ACK_LAST && i == 255U));
    add(0, 1, 1);
    add(0, 1, 1);
    add(0, 0, 1);
    add(0, 1, 1);
    add(0, 0, 1);
    add(0, 1, 1);
    add(0, 0, 1);
    add(0, 0, 1);
    term();
    next_transfer();
    assert(mmce_fs_read_file_stream(&link, 1, 7, scratch, 257, check_stream_sink,
                                     &sink, &received, &result) == 0);
    assert(result == MMCE_FS_RESULT_OK && received == 257);
    assert(sink.calls == 2 && sink.offset == 257 && scratch[0] == 0);
    reset_script();
    assert(mmce_fs_read_file_stream(&link, 1, 7, scratch, MMCE_FS_MAX_READ_REQUEST + 1U,
                                     check_stream_sink, &sink, &received, &result) == MMCE_FS_ARGUMENT);
    assert(begins == 0);
    mmce_fs_set_read_ack(1, (sio_block_ack_t)99); /* Unsupported values are ignored. */
    mmce_fs_set_read_ack(2, SIO_BLOCK_ACK_LAST);
    assert(mmce_fs_get_read_ack(1) == policy);
    assert(mmce_fs_get_read_ack(2) == SIO_BLOCK_ACK_EACH);
    mmce_fs_set_read_ack(1, SIO_BLOCK_ACK_EACH);
}

static void test_protocol(void) {
    uint8_t fs_result, handle;
    mmce_fs_capabilities_t capabilities;

    /* Capabilities: inline, single transfer. */
    {
        static const uint8_t caps[] = {0, 'M', 'F', 'S', '1', 1, 0, 16, 8, 1, 0, 0x10, 0, 0, 0xf0, 4, 0x3f, 0xff};
        reset_script();
        head(0x00);
        for (unsigned i = 0; i < sizeof(caps); ++i)
            add(0x00, caps[i], 1);
        term();
        next_transfer();
        assert(mmce_fs_get_capabilities(&link, 1, &capabilities, &fs_result) == 0);
        assert(fs_result == 0 && capabilities.version == MMCE_FS_PROTOCOL_VERSION);
        assert(capabilities.buffer_count == 16 && capabilities.max_transfer == 4096);
        assert(capabilities.read_block_size == 256 && capabilities.max_read_blocks == 256);
        assert(capabilities.max_path == 240 && capabilities.max_handles == 4);
        assert(capabilities.flags == 0x3f);
        if (link.receive_block)
            assert(block_calls == 1 && block_bytes == sizeof(caps));
    }

    /* Nonstandard timing is applied only after each acknowledged command
       header, including the staged poll transaction. */
    mmce_fs_set_baud(1, 0x22);

    /* Open the root directory: params transfer (empty path = length 0),
       BUSY, then one poll delivering the open frame. */
    {
        reset_script();
        head(0x0a);
        add(0x00, 0x00, 1); /* path length hi */
        add(0x00, 0x00, 1); /* path length lo (empty = root) */
        busy();
        next_transfer();
        poll_head();
        add(0x00, 0x00, 1); /* status: OK */
        add(0x00, 0x03, 1); /* handle */
        term();
        next_transfer();
        assert(mmce_fs_open_dir(&link, 1, "", &handle, &fs_result) == 0);
        assert(fs_result == 0 && handle == 3);
        assert(begins == 2 && ends == 2 && waits == 1 && waited_us == MMCE_FS_POLL_DELAY_US);
        assert(baud_calls == 2 && last_baud == 0x22);
    }
    mmce_fs_set_baud(1, 0x88);

    /* Read one directory entry: params transfer, then entry + BUSY marker.
       A subsequent entry requires a fresh READ_DIR params transfer. */
    {
        reset_script();
        head(0x0b);
        add(0x03, 0x00, 1); /* handle */
        busy();
        next_transfer();
        poll_head();
        add(0x00, 0x00, 1);              /* status: OK */
        add(0x00, MMCE_FS_TYPE_FILE, 1); /* entry type */
        add(0x00, 0, 1); /* upper size word */
        add(0x00, 0, 1);
        add(0x00, 0, 1);
        add(0x00, 1, 1);
        add(0x00, 0, 1);                 /* size 42, big-endian */
        add(0x00, 0, 1);
        add(0x00, 0, 1);
        add(0x00, 0x2a, 1);
        add(0x00, 0, 1); /* name length 4 (incl. NUL) */
        add(0x00, 0x04, 1);
        add(0x00, 'A', 1);
        add(0x00, 'B', 1);
        add(0x00, 'C', 1);
        add(0x00, 0, 1);
        add(0x00, 0xf0, 1); /* entry complete */
        term();
        next_transfer();
        mmce_fs_dir_entry_t entry;
        char name[8];
        assert(mmce_fs_read_dir(&link, 1, 3, &entry, name, sizeof(name), &fs_result) == 0);
        assert(fs_result == 0 && entry.type == MMCE_FS_TYPE_FILE && entry.size == UINT64_C(0x10000002a));
        assert(entry.name_length == 3 && !strcmp(name, "ABC"));
        assert(begins == 2 && ends == 2 && waits == 1 && waited_us == MMCE_FS_POLL_DELAY_US);
    }

    /* An entry only arrives through POLL: an immediate EOF ends the listing,
       an immediate OK (no entry) is malformed and leaves the entry alone. */
    for (unsigned ok = 0; ok < 2; ++ok) {
        reset_script();
        head(0x0b);
        add(0x03, 0x00, 1);
        add(0x00, ok ? MMCE_FS_RESULT_OK : MMCE_FS_RESULT_EOF, 1);
        term();
        next_transfer();
        mmce_fs_dir_entry_t entry;
        char name[8] = "X";
        entry.size = UINT64_MAX;
        assert(mmce_fs_read_dir(&link, 1, 3, &entry, name, sizeof(name), &fs_result) ==
               (ok ? MMCE_FS_REPLY : MMCE_FS_OK));
        assert(fs_result == (ok ? MMCE_FS_RESULT_OK : MMCE_FS_RESULT_EOF));
        assert(entry.size == UINT64_MAX && !name[0] && begins == 1 && ends == 1);
    }

    /* Read three bytes: params transfer, a poll answered BUSY, then a poll
       carrying block 0 (3 bytes) followed by availability zero. */
    {
        static const uint8_t stream[3] = {0x11, 0x22, 0x33};
        reset_script();
        head(0x03);
        add(0x07, 0x00, 1); /* handle */
        add(0x00, 0x00, 1); /* one block, final length three */
        add(0x01, 0x00, 1);
        add(0x00, 0x00, 1);
        add(0x03, 0x00, 1);
        busy();
        next_transfer();
        poll_head();
        add(0x00, 0xf0, 1); /* not ready yet */
        term();
        next_transfer();
        poll_head();
        add(0x00, 0x01, 1); /* status: block ready */
        add(0x00, 0x00, 1); /* sequence 0 */
        add(0x00, 0x00, 1);
        add(0x00, 0x00, 1); /* length 3 */
        add(0x00, 0x03, 1);
        add(0x00, stream[0], 1);
        add(0x00, stream[1], 1);
        add(0x00, stream[2], 1);
        add(0x00, 0x00, 1); /* no more data available */
        term();
        next_transfer();
        uint8_t readback[3];
        uint32_t count;
        assert(mmce_fs_read_file(&link, 1, 7, readback, sizeof(readback), &count, &fs_result) == 0);
        assert(fs_result == 0 && count == sizeof(stream));
        assert(!memcmp(stream, readback, sizeof(stream)));
        assert(begins == 3 && ends == 3 && waits == 2 && waited_us == 2 * MMCE_FS_POLL_DELAY_US);
    }

    /* A ready availability byte chains a second block under the same /CS
       assertion. The non-final block is 256 bytes; the final block preserves
       an exact three-byte request tail. */
    {
        static uint8_t stream[259], readback[259];
        uint32_t count;

        for (unsigned i = 0; i < sizeof(stream); ++i)
            stream[i] = (uint8_t)i;
        reset_script();
        head(0x03);
        add(0x07, 0x00, 1); /* handle */
        add(0x00, 0x00, 1); /* two blocks */
        add(0x02, 0x00, 1);
        add(0x00, 0x00, 1); /* final length three */
        add(0x03, 0x00, 1);
        busy();
        next_transfer();
        poll_head();
        add(0x00, 0x01, 1); /* block zero */
        add(0x00, 0x00, 1);
        add(0x00, 0x00, 1);
        add(0x00, 0x01, 1);
        add(0x00, 0x00, 1);
        for (unsigned i = 0; i < 256; ++i)
            add(0x00, stream[i], 1);
        add(0x00, 0x01, 1); /* immediately available block one */
        add(0x00, 0x01, 1);
        add(0x00, 0x00, 1);
        add(0x00, 0x01, 1);
        add(0x00, 0x00, 1);
        add(0x00, 0x03, 1);
        add(0x00, stream[256], 1);
        add(0x00, stream[257], 1);
        add(0x00, stream[258], 1);
        add(0x00, 0x00, 1); /* no further block is ready */
        term();
        next_transfer();
        assert(mmce_fs_read_file(&link, 1, 7, readback, sizeof(readback), &count, &fs_result) == 0);
        assert(fs_result == 0 && count == sizeof(stream));
        assert(!memcmp(stream, readback, sizeof(stream)));
        assert(begins == 2 && ends == 2 && waits == 1 && waited_us == MMCE_FS_POLL_DELAY_US);
        if (link.receive_block)
            assert(block_calls == 4 && block_bytes == sizeof(stream) + 8);
    }

    /* Availability zero after a full intermediate block ends the selection;
       the next block therefore requires another FS_POLL transfer. */
    {
        static uint8_t stream[257], readback[257];
        uint32_t count;

        for (unsigned i = 0; i < sizeof(stream); ++i)
            stream[i] = (uint8_t)i;
        reset_script();
        stream_params(3, sizeof(stream));
        busy();
        next_transfer();
        poll_head();
        block_header(0, 256);
        for (unsigned i = 0; i < 256; ++i)
            add(0, stream[i], 1);
        add(0, 0, 1); /* next block not yet available */
        term();
        next_transfer();
        poll_head();
        block_header(1, 1);
        add(0, stream[256], 1);
        add(0, 0, 1); /* request complete */
        term();
        next_transfer();
        assert(mmce_fs_read_file(&link, 1, 7, readback, sizeof(readback), &count, &fs_result) == 0);
        assert(fs_result == 0 && count == sizeof(stream));
        assert(!memcmp(stream, readback, sizeof(stream)));
        assert(begins == 3 && ends == 3 && waits == 2);
    }

    /* Write three bytes: params transfer, a BUSY poll, a poll receiving the
       block (client clocks sequence, length, data), then a footer poll. */
    {
        static const uint8_t stream[3] = {0x11, 0x22, 0x33};
        reset_script();
        head(0x04);
        add(0x07, 0x00, 1); /* handle */
        add(0x00, 0x00, 1); /* length 3, big-endian */
        add(0x00, 0x00, 1);
        add(0x00, 0x00, 1);
        add(0x03, 0x00, 1);
        busy();
        next_transfer();
        poll_head();
        add(0x00, 0xf0, 1); /* validation pass pending */
        term();
        next_transfer();
        poll_head();
        add(0x00, 0x01, 1); /* status: send the next block */
        add(0x00, 0x00, 1); /* sequence 0 */
        add(0x00, 0x00, 1);
        add(0x00, 0x00, 1); /* length 3 */
        add(0x03, 0x00, 1);
        add(stream[0], 0x00, 1);
        add(stream[1], 0x00, 1);
        add(stream[2], 0x00, 1);
        add(0x00, 0xf0, 1); /* block committed */
        term();
        next_transfer();
        poll_head();
        add(0x00, 0x02, 1); /* footer */
        add(0x00, 0x00, 1); /* result OK */
        add(0x00, 0, 1);    /* count 3 */
        add(0x00, 0, 1);
        add(0x00, 0, 1);
        add(0x00, 0x03, 1);
        term();
        next_transfer();
        uint32_t count;
        assert(mmce_fs_write_file(&link, 1, 7, stream, sizeof(stream), &count, &fs_result) == 0);
        assert(fs_result == 0 && count == sizeof(stream));
        assert(begins == 4 && ends == 4 && waits == 3 && waited_us == 3 * MMCE_FS_POLL_DELAY_US);
    }

    /* Close the directory: params transfer, then a poll with the result. */
    {
        reset_script();
        head(0x0c);
        add(0x03, 0x00, 1); /* handle */
        busy();
        next_transfer();
        poll_head();
        add(0x00, 0x00, 1); /* result OK */
        term();
        next_transfer();
        assert(mmce_fs_close_dir(&link, 1, 3, &fs_result) == 0 && fs_result == 0);
        assert(begins == 2 && ends == 2 && waits == 1 && waited_us == MMCE_FS_POLL_DELAY_US);
    }
}

static void stream_params(uint8_t command, uint32_t length) {
    head(command);
    add(7, 0, 1);
    uint32_t value = length;
    if (command == 3 || command == 0x0f) {
        unsigned blocks = (length + MMCE_FS_BLOCK_SIZE - 1) / MMCE_FS_BLOCK_SIZE;
        unsigned final = length ? (length - 1) % MMCE_FS_BLOCK_SIZE + 1 : 0;
        value = blocks << 16 | final;
    }
    for (int shift = 24; shift >= 0; shift -= 8)
        add((uint8_t)(value >> shift), 0, 1);
}

static void block_header(unsigned sequence, unsigned length) {
    add(0, 1, 1);
    add(0, sequence >> 8, 1);
    add(0, sequence, 1);
    add(0, length >> 8, 1);
    add(0, length, 1);
}

static void footer(uint8_t result, uint32_t count) {
    add(0, 2, 1);
    add(0, result, 1);
    for (int shift = 24; shift >= 0; shift -= 8)
        add(0, count >> shift, 1);
    term();
}

static void test_stream_errors(void) {
    uint8_t data[257], result;
    uint32_t count;

    /* A rejected second header preserves the first block's progress. */
    reset_script();
    stream_params(3, sizeof(data));
    busy();
    next_transfer();
    poll_head();
    block_header(0, 256);
    for (unsigned i = 0; i < 256; ++i)
        add(0, i, 1);
    add(0, 1, 1);
    block_header(0, 1); /* duplicate sequence */
    next_transfer();
    assert(mmce_fs_read_file(&link, 1, 7, data, sizeof(data), &count, &result) == MMCE_FS_REPLY);
    assert(count == 256 && begins == 2 && ends == 2);

    /* A partial burst failure deselects without extra clocks or polling. */
    reset_script();
    stream_params(3, 3);
    busy();
    next_transfer();
    poll_head();
    block_header(0, 3);
    fail_at = offset + 1;
    add(0, 0x11, 1);
    add(0, 0x22, 1);
    add(0, 0x33, 1);
    next_transfer();
    allow_early_end = 1;
    assert(mmce_fs_read_file(&link, 1, 7, data, 3, &count, &result) == MMCE_FS_TRANSPORT);
    assert(count == 0 && begins == 2 && ends == 2);

    /* Short EOF data ends its selection, then a later footer confirms count. */
    reset_script();
    stream_params(3, 3);
    busy();
    next_transfer();
    poll_head();
    block_header(0, 1);
    add(0, 0x42, 1);
    add(0, 0, 1);
    term();
    next_transfer();
    poll_head();
    footer(MMCE_FS_RESULT_EOF, 1);
    next_transfer();
    assert(mmce_fs_read_file(&link, 1, 7, data, 3, &count, &result) == 0);
    assert(count == 1 && result == MMCE_FS_RESULT_EOF && data[0] == 0x42);
    assert(begins == 3 && ends == 3);

    /* EOF after a complete block requires a footer poll, not another data
       block, so it is not an inter-block repoll. */
    reset_script();
    stream_params(3, sizeof(data));
    busy();
    next_transfer();
    poll_head();
    block_header(0, 256);
    for (unsigned i = 0; i < 256; ++i)
        add(0, i, 1);
    add(0, 0, 1);
    term();
    next_transfer();
    poll_head();
    footer(MMCE_FS_RESULT_EOF, 256);
    next_transfer();
    assert(mmce_fs_read_file(&link, 1, 7, data, sizeof(data), &count, &result) == 0);
    assert(count == 256 && result == MMCE_FS_RESULT_EOF);

    /* Zero reads and immediate errors also work without an output result. */
    reset_script();
    stream_params(3, 0);
    busy();
    next_transfer();
    poll_head();
    footer(MMCE_FS_RESULT_OK, 0);
    next_transfer();
    assert(mmce_fs_read_file(&link, 1, 7, 0, 0, &count, 0) == 0 && count == 0);

    for (unsigned command = 3; command <= 4; ++command) {
        reset_script();
        stream_params(command, 1);
        footer(MMCE_FS_RESULT_BAD_HANDLE, 0);
        next_transfer();
        int error = command == 3 ? mmce_fs_read_file(&link, 1, 7, data, 1, &count, 0) : mmce_fs_write_file(&link, 1, 7, data, 1, &count, 0);
        assert(error == 0 && count == 0 && begins == 1 && ends == 1);

        /* A malformed footer terminator must not be overwritten by a new poll. */
        reset_script();
        stream_params(command, 1);
        busy();
        next_transfer();
        poll_head();
        footer(MMCE_FS_RESULT_IO_ERROR, 0);
        reply[offset - 1] = 0;
        next_transfer();
        error = command == 3 ? mmce_fs_read_file(&link, 1, 7, data, 1, &count, &result) : mmce_fs_write_file(&link, 1, 7, data, 1, &count, &result);
        assert(error == MMCE_FS_REPLY && count == 0 && begins == 2 && ends == 2);

        /* Bound both rejected params retries and accepted-but-idle polls. */
        for (unsigned pending = 0; pending < 2; ++pending) {
            reset_script();
            if (pending) {
                stream_params(command, 1);
                busy();
                next_transfer();
            }
            for (unsigned i = 0; i < MMCE_FS_POLL_LIMIT; ++i) {
                if (pending) {
                    poll_head();
                    busy();
                } else {
                    stream_params(command, 1);
                    footer(MMCE_FS_RESULT_INTERNAL, 0);
                }
                next_transfer();
            }
            error = command == 3 ? mmce_fs_read_file(&link, 1, 7, data, 1, &count, &result) : mmce_fs_write_file(&link, 1, 7, data, 1, &count, &result);
            assert(error == MMCE_FS_REPLY && count == 0);
            assert(begins == MMCE_FS_POLL_LIMIT + pending && ends == begins);
        }
    }
}

static void test_capability_errors(void) {
    static const uint8_t caps[] = {0, 'M', 'F', 'S', '1', 1, 1, 16, 8, 1, 0, 0x10, 0, 0, 0xf0, 4, 0x1f, 0xff};
    mmce_fs_capabilities_t capabilities;
    uint8_t result;

    for (unsigned i = 0; i < sizeof(caps); ++i) {
        reset_script();
        head(0);
        fail_at = offset + i;
        allow_early_end = 1;
        for (unsigned j = 0; j < sizeof(caps); ++j)
            add(0, caps[j], 1);
        term();
        next_transfer();
        assert(mmce_fs_get_capabilities(&link, 1, &capabilities, &result) == MMCE_FS_TRANSPORT);
        assert(result == MMCE_FS_RESULT_INTERNAL && begins == 1 && ends == 1);
        assert(base + position == fail_at + 1); /* No terminator clock after failure. */
    }

    reset_script();
    head(0);
    for (unsigned i = 0; i < sizeof(caps); ++i)
        add(0, i == 8 ? 32 : caps[i], 1);
    next_transfer();
    assert(mmce_fs_get_capabilities(&link, 1, &capabilities, &result) == MMCE_FS_REPLY);
    assert(result == MMCE_FS_RESULT_INTERNAL && begins == 1 && ends == 1);
}

static void test_abort(void) {
    reset_script();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0e, 0x5a, 1);
    term();
    next_transfer();
    mmce_fs_set_baud(1, 0x0c);
    assert(mmce_fs_abort(&link, 1) == 0);
    assert(begins == 1 && ends == 1 && baud_calls == 0);
    mmce_fs_set_baud(1, 0x88);

    reset_script();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0e, 0x5a, 1);
    add(0, 0xf0, 0);
    term();
    next_transfer();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0e, 0x5a, 1);
    term();
    next_transfer();
    assert(mmce_fs_abort(&link, 1) == 0);
    assert(begins == 2 && ends == 2 && waits == 1);
}

static void test_seek64(void) {
    static const int64_t offsets[] = {0, INT64_C(0x100000000),
        INT64_C(0x123456789abcdef), -INT64_C(0x100000001), INT64_MIN, INT64_MAX};
    const uint64_t expected_position = UINT64_C(0x123456789abcdef);
    uint64_t result_position;
    uint8_t result;
    for (unsigned n = 0; n < sizeof(offsets) / sizeof(*offsets); ++n) {
        reset_script();
        head(5);
        add(7, 0, 1);
        for (int shift = 56; shift >= 0; shift -= 8)
            add((uint8_t)((uint64_t)offsets[n] >> shift), 0, 1);
        add(1, 0, 1); /* current-relative offset */
        busy();
        next_transfer();
        poll_head();
        add(0, MMCE_FS_RESULT_OK, 1);
        for (int shift = 56; shift >= 0; shift -= 8)
            add(0, (uint8_t)(expected_position >> shift), 1);
        term();
        next_transfer();
        result_position = 0;
        assert(mmce_fs_seek_file(&link, 1, 7, offsets[n], 1, &result_position, &result) == 0);
        assert(result == MMCE_FS_RESULT_OK && result_position == expected_position);
        assert(begins == 2 && ends == 2);
        for (unsigned byte = 0; byte < 8; ++byte) {
            transfer_next = begins = ends = 0;
            fail_at = transfer_start[1] + 6U + byte;
            allow_early_end = 1;
            result_position = UINT64_MAX;
            assert(mmce_fs_seek_file(&link, 1, 7, offsets[n], 1, &result_position, &result) == MMCE_FS_TRANSPORT);
            assert(result_position == UINT64_MAX && begins == ends);
        }
    }
    reset_script();
    assert(mmce_fs_seek_file(&link, 1, 7, 0, 3, &result_position, &result) == MMCE_FS_ARGUMENT);
    assert(mmce_fs_seek_file(&link, 1, 7, -1, 0, &result_position, &result) == MMCE_FS_ARGUMENT);
    assert(begins == 0);
}

static void test_directory_validation(void) {
    mmce_fs_dir_entry_t entry;
    char name[4];
    uint8_t result;

    for (unsigned test = 0; test < 6; ++test) {
        reset_script();
        head(0x0b);
        add(3, 0, 1);
        busy();
        next_transfer();
        poll_head();
        add(0, MMCE_FS_RESULT_OK, 1);
        add(0, test == 2 ? 2 : MMCE_FS_TYPE_FILE, 1);
        for (unsigned i = 0; i < 8; ++i)
            add(0, i == 7 ? 42 : 0, 1);
        add(0, 0, 1);
        add(0, 4, 1);
        add(0, 'A', 1);
        add(0, test == 3 ? 0 : 'B', 1);
        add(0, 'C', 1);
        add(0, test == 4 ? 'D' : 0, 1);
        add(0, 0xf0, 1);
        term();
        next_transfer();
        entry.size = UINT64_MAX;
        int error = mmce_fs_read_dir(&link, 1, 3, &entry, test == 5 ? 0 : name,
                                    test == 5 ? 0 : test == 1 ? 3 : sizeof(name), &result);
        assert(begins == 2 && ends == 2 && result == MMCE_FS_RESULT_OK);
        if (test >= 2 && test <= 4) {
            assert(error == MMCE_FS_REPLY && entry.size == UINT64_MAX);
        } else {
            assert(error == (test == 1 ? MMCE_FS_RANGE : MMCE_FS_OK));
            assert(entry.size == 42 && entry.name_length == 3);
            if (test != 5)
                assert(!strcmp(name, test == 1 ? "AB" : "ABC"));
        }
    }
    reset_script();
    assert(mmce_fs_read_dir(&link, 1, 3, &entry, 0, 1, &result) == MMCE_FS_ARGUMENT);
    assert(begins == 0);
}

static void test_confirmed_write_count(void) {
    const uint8_t data[3] = {0x11, 0x22, 0x33};
    uint8_t result;
    uint32_t written;

    for (unsigned test = 0; test < 5; ++test) {
        reset_script();
        stream_params(4, sizeof(data));
        busy();
        next_transfer();
        poll_head();
        add(0, 1, 1);
        add(0, 0, 1);
        add(0, 0, 1);
        add(0, 0, 1);
        add(3, 0, 1);
        for (unsigned i = 0; i < sizeof(data); ++i)
            add(data[i], 0, 1);
        busy();
        next_transfer();
        poll_head();
        footer(test == 1 ? MMCE_FS_RESULT_OK : MMCE_FS_RESULT_IO_ERROR,
               test == 2 ? 4 : 2);
        next_transfer();
        if (test == 3) {
            fail_at = transfer_start[2] + 7U;
            allow_early_end = 1;
        }
        written = UINT32_MAX;
        int error = mmce_fs_write_file(&link, 1, 7, data, sizeof(data), &written,
                                       test == 4 ? 0 : &result);
        assert(error == (test == 3 ? MMCE_FS_TRANSPORT :
                         test == 1 || test == 2 ? MMCE_FS_REPLY : MMCE_FS_OK));
        assert(written == (error ? 0U : 2U));
        if (test == 0)
            assert(result == MMCE_FS_RESULT_IO_ERROR);
        assert(begins == ends);
    }
}

/* Header with an explicit reserved byte (fast ACK request or 0x00). */
static void head_reserved(uint8_t command, uint8_t reserved) {
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(command, 0x5a, 1);
    add(reserved, 0x00, 1);
}

/* A large blob's checksum takes the device longer than any other command may take. */
static void test_long_close(void) {
    uint8_t result = 0xff;
    reset_script();
    head(0x02);
    add(9, 0, 1);
    busy();
    next_transfer();
    for (unsigned i = 0; i < MMCE_FS_POLL_LIMIT; ++i) {
        poll_head();
        busy();
        next_transfer();
    }
    poll_head();
    offset--;             /* this one is ready: status and result */
    add(0x00, 0x00, 1);
    add(0x00, 0x00, 1);
    term();
    next_transfer();
    assert(mmce_fs_close_file(&link, 1, 9, &result) == 0 && result == 0);
    assert(begins == MMCE_FS_POLL_LIMIT + 2 && ends == begins);
}

static void test_fast_ack(void) {
    uint8_t result;
    mmce_fs_set_fast_ack(2, 1); /* invalid slot: ignored */
    assert(!mmce_fs_get_fast_ack(2) && !mmce_fs_get_fast_ack(1));
    mmce_fs_set_fast_ack(1, 1);
    assert(mmce_fs_get_fast_ack(1) && !mmce_fs_get_fast_ack(0));
    /* 0x12: fast enough, every selection (request and POLL) asks for it. */
    mmce_fs_set_baud(1, 0x12);
    reset_script();
    head_reserved(0x02, 0xa5);
    add(9, 0, 1);
    busy();
    next_transfer();
    head_reserved(0x0d, 0xa5);
    add(0x00, 0x00, 1);
    add(0x00, 0x00, 1); /* result OK */
    term();
    next_transfer();
    assert(mmce_fs_close_file(&link, 1, 9, &result) == 0 && result == 0);
    assert(begins == 2 && ends == 2 && last_baud == 0x12);
    /* 0x22: too slow for the short ACK, the reserved byte stays 0x00. */
    mmce_fs_set_baud(1, 0x22);
    reset_script();
    head_reserved(0x02, 0x00);
    add(9, 0, 1);
    add(0x00, 0x00, 1);
    term();
    next_transfer();
    assert(mmce_fs_close_file(&link, 1, 9, &result) == 0 && result == 0);
    /* Standard rate: never. */
    mmce_fs_set_baud(1, 0x88);
    reset_script();
    head_reserved(0x02, 0x00);
    add(9, 0, 1);
    add(0x00, 0x00, 1);
    term();
    next_transfer();
    assert(mmce_fs_close_file(&link, 1, 9, &result) == 0 && baud_calls == 0);
    mmce_fs_set_fast_ack(1, 0);
}

static void test_unsupported_and_busy(void) {
    uint8_t handle = 0x55, result = 0x55;
    /* A 1.0 device answers an unknown subcommand with FF and no ACK. */
    reset_script();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x10, 0x5a, 1);
    add(0x00, 0xff, 1);
    noack_at = offset - 1U;
    next_transfer();
    assert(mmce_fs_open_disc(&link, 1, "a.mmcd", &handle, &result) == MMCE_FS_UNSUPPORTED);
    assert(begins == 1 && ends == 1 && handle == 0x55);
    /* CLOSE_ALL is optional too. */
    reset_script();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0f, 0x5a, 1);
    add(0x00, 0xff, 1);
    noack_at = offset - 1U;
    next_transfer();
    assert(mmce_fs_close_all(&link, 1, &result) == MMCE_FS_UNSUPPORTED);
    /* A device with CLOSE_ALL: framed as CLOSE_FILE with a reserved 00. */
    reset_script();
    head_reserved(0x0f, 0x00);
    add(0x00, 0, 1);
    busy();
    next_transfer();
    head_reserved(0x0d, 0x00);
    add(0x00, 0x00, 1);
    add(0x00, 0x00, 1); /* result OK */
    term();
    next_transfer();
    result = 0x55;
    assert(mmce_fs_close_all(&link, 1, &result) == 0 && result == 0);
    /* A custom bus that cannot take SIO now: nothing selected, nothing sent. */
    reset_script();
    select_result = MMCE_FS_BUSY;
    assert(mmce_fs_close_file(&link, 1, 3, &result) == MMCE_FS_BUSY);
    assert(mmce_fs_abort_step(&link, 1) == MMCE_FS_BUSY);
    assert(begins == 0 && ends == 0);
    select_result = -1;
    assert(mmce_fs_abort_step(&link, 1) == MMCE_FS_TRANSPORT);
    /* abort_step: BUSY -> 1 (call again), idle -> 0. */
    reset_script();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0e, 0x5a, 1);
    add(0, 0xf0, 0);
    term();
    next_transfer();
    add(0x81, 0, 1);
    add(0x28, 0, 1);
    add(0x0e, 0x5a, 1);
    term();
    next_transfer();
    assert(mmce_fs_abort_step(&link, 1) == 1);
    assert(mmce_fs_abort_step(&link, 1) == 0);
    assert(begins == 2 && ends == 2 && waits == 0);
}

static void read_at_params(uint8_t handle, uint32_t at, uint32_t length) {
    unsigned blocks = (length + MMCE_FS_BLOCK_SIZE - 1) / MMCE_FS_BLOCK_SIZE;
    unsigned final = length ? (length - 1) % MMCE_FS_BLOCK_SIZE + 1 : 0;
    head(0x14);
    add(handle, 0, 1);
    for (int shift = 24; shift >= 0; shift -= 8)
        add((uint8_t)(at >> shift), 0, 1);
    add((uint8_t)(blocks >> 8), 0, 1);
    add((uint8_t)blocks, 0, 1);
    add((uint8_t)(final >> 8), 0, 1);
    add((uint8_t)final, 0, 1);
}

static void payload(unsigned length, unsigned first) {
    for (unsigned i = 0; i < length; ++i)
        add(0, (uint8_t)(first + i), 1);
}

static void test_read_at(void) {
    uint8_t data[512], result = 0xee;
    uint32_t received = 99;
    /* Hit: the device streams in the request transfer itself. */
    reset_script();
    read_at_params(4, 0x12345678U, 300);
    block_header(0, 256);
    payload(256, 0);
    add(0, 1, 1);           /* another block follows */
    block_header(1, 44);
    payload(44, 256);
    add(0, 0, 1);           /* stop: request complete, no footer */
    term();
    next_transfer();
    assert(mmce_fs_read_at(&link, 1, 4, 0x12345678U, data, 300, &received, &result) == 0);
    assert(result == MMCE_FS_RESULT_OK && received == 300 && begins == 1);
    for (unsigned i = 0; i < 300; ++i)
        assert(data[i] == (uint8_t)i);
    /* Miss: BUSY, then the stream on POLL. */
    reset_script();
    read_at_params(4, 4096, 256);
    busy();
    next_transfer();
    poll_head();
    block_header(0, 256);
    payload(256, 7);
    add(0, 0, 1);
    term();
    next_transfer();
    assert(mmce_fs_read_at(&link, 1, 4, 4096, data, 256, &received, &result) == 0);
    assert(result == MMCE_FS_RESULT_OK && received == 256 && begins == 2 && data[0] == 7);
    /* Hit that runs into EOF: a short block, then the footer on POLL. */
    reset_script();
    read_at_params(4, 0, 300);
    block_header(0, 100);
    payload(100, 0);
    add(0, 0, 1);
    term();
    next_transfer();
    poll_head();
    add(0, 0x02, 1);        /* COMPLETE */
    add(0, MMCE_FS_RESULT_EOF, 1);
    add(0, 0, 1);
    add(0, 0, 1);
    add(0, 0, 1);
    add(0, 100, 1);
    term();
    next_transfer();
    assert(mmce_fs_read_at(&link, 1, 4, 0, data, 300, &received, &result) == 0);
    assert(result == MMCE_FS_RESULT_EOF && received == 100);
    /* Immediate rejection: completion footer with count 0. */
    reset_script();
    read_at_params(4, 0, 16);
    add(0, 0x02, 1);
    add(0, MMCE_FS_RESULT_BAD_HANDLE, 1);
    add(0, 0, 1);
    add(0, 0, 1);
    add(0, 0, 1);
    add(0, 0, 1);
    term();
    next_transfer();
    assert(mmce_fs_read_at(&link, 1, 4, 0, data, 16, &received, &result) == 0);
    assert(result == MMCE_FS_RESULT_BAD_HANDLE && received == 0 && begins == 1);
    /* Arguments: no I/O. */
    reset_script();
    assert(mmce_fs_read_at(&link, 1, 4, 0xffffff00U, data, 512, &received, &result) == MMCE_FS_ARGUMENT);
    assert(mmce_fs_read_at(&link, 1, 4, 0, 0, 16, &received, &result) == MMCE_FS_ARGUMENT);
    assert(begins == 0);
}

static void test_disc(void) {
    static uint8_t data[2 * 2352];
    uint8_t handle = 0, result = 0xee;
    uint32_t received = 0;
    mmce_fs_toc_t toc;
    const char path[] = "PS1-Games/X.mmcd";
    assert(mmce_fs_sector_size(MMCE_FS_SECTOR_DATA) == 2048 && mmce_fs_sector_size(MMCE_FS_SECTOR_RAW) == 2352);
    assert(mmce_fs_sector_size(MMCE_FS_SECTOR_RAW_NOSYNC) == 2340 && mmce_fs_sector_size(MMCE_FS_SECTOR_FORM2) == 2328);
    assert(mmce_fs_sector_size((mmce_fs_sector_format_t)9) == 0);
    /* OPEN_DISC: path, BUSY, handle frame on POLL. */
    reset_script();
    head(0x10);
    add(0, 0, 1);
    add(sizeof(path), 0, 1);
    for (unsigned i = 0; i < sizeof(path); ++i)
        add((uint8_t)path[i], 0, 1);
    busy();
    next_transfer();
    poll_head();
    add(0, 0x00, 1);
    add(0, 0x05, 1);
    term();
    next_transfer();
    assert(mmce_fs_open_disc(&link, 1, path, &handle, &result) == 0 && result == 0 && handle == 5);
    /* GET_TOC: one selection. Summary, then a track. */
    reset_script();
    head(0x11);
    add(5, 0, 1);
    add(0, 0, 1);
    add(0, 0x00, 1);
    add(0, 1, 1);
    add(0, 2, 1);
    add(0, 0x00, 1);
    add(0, 0x04, 1);
    add(0, 0x5f, 1);
    add(0, 0x10, 1);
    term();
    next_transfer();
    assert(mmce_fs_get_toc(&link, 1, 5, 0, &toc, &result) == 0 && result == 0);
    assert(toc.first == 1 && toc.last == 2 && toc.lba == 0x45f10U && begins == 1);
    reset_script();
    head(0x11);
    add(5, 0, 1);
    add(9, 0, 1);
    add(0, MMCE_FS_RESULT_RANGE, 1);
    for (unsigned i = 0; i < 6; ++i)
        add(0, 0, 1);
    term();
    next_transfer();
    assert(mmce_fs_get_toc(&link, 1, 5, 9, &toc, &result) == 0 && result == MMCE_FS_RESULT_RANGE);
    assert(toc.first == 0 && toc.lba == 0);
    /* READ_SECTORS: 2 RAW sectors = 4704 bytes, 19 blocks, over two POLLs. */
    reset_script();
    head(0x12);
    add(5, 0, 1);
    add(0x00, 0, 1);
    add(0x00, 0, 1);
    add(0x00, 0, 1);
    add(0x10, 0, 1);
    add(0x00, 0, 1);
    add(0x02, 0, 1);
    add(MMCE_FS_SECTOR_RAW, 0, 1);
    busy();
    next_transfer();
    poll_head();
    for (unsigned b = 0; b < 10; ++b) {
        block_header(b, 256);
        payload(256, b * 256U);
        add(0, b < 9 ? 1 : 0, 1);
    }
    term();
    next_transfer();
    poll_head();
    for (unsigned b = 10; b < 19; ++b) {
        unsigned length = b < 18 ? 256U : 2U * 2352U - 18U * 256U;
        block_header(b, length);
        payload(length, b * 256U);
        add(0, b < 18 ? 1 : 0, 1);
    }
    term();
    next_transfer();
    assert(mmce_fs_read_sectors(&link, 1, 5, 16, 2, MMCE_FS_SECTOR_RAW, data, &received, &result) == 0);
    assert(result == MMCE_FS_RESULT_OK && received == sizeof(data) && begins == 3);
    for (unsigned i = 0; i < sizeof(data); ++i)
        assert(data[i] == (uint8_t)i);
    /* Arguments: unknown format, zero count, too large. */
    reset_script();
    assert(mmce_fs_read_sectors(&link, 1, 5, 0, 1, (mmce_fs_sector_format_t)7, data, &received, &result) == MMCE_FS_ARGUMENT);
    assert(mmce_fs_read_sectors(&link, 1, 5, 0, 0, MMCE_FS_SECTOR_DATA, data, &received, &result) == MMCE_FS_ARGUMENT);
    assert(mmce_fs_read_sectors(&link, 1, 5, 0, 513, MMCE_FS_SECTOR_DATA, data, &received, &result) == MMCE_FS_ARGUMENT);
    assert(begins == 0);
    /* CLOSE_DISC */
    reset_script();
    head(0x13);
    add(5, 0, 1);
    add(0, 0x00, 1);
    term();
    next_transfer();
    assert(mmce_fs_close_disc(&link, 1, 5, &result) == 0 && result == 0);
}

/* GET_SUBQ, GET_SUBQ_AT and OPEN_DISC_BLOB wire frames. */
static void test_disc_subq_blob(void) {
    uint8_t handle = 0, result = 0xee, loc[8];
    mmce_fs_subq_t subq;
    static const uint8_t q[10] = {0x41, 1, 1, 0, 3, 0x12, 0, 0, 5, 0x37};
    /* GET_SUBQ entry 3: result, LBA, Q, flags, count; immediate. */
    reset_script();
    head(0x15);
    add(5, 0, 1);
    add(0, 0, 1);
    add(3, 0, 1);
    add(0, 0x00, 1);
    add(0, 0x00, 1); add(0, 0x00, 1); add(0, 0x12, 1); add(0, 0x34, 1);
    for (unsigned i = 0; i < 10; ++i)
        add(0, q[i], 1);
    add(0, 0x01, 1);
    add(0, 0x00, 1); add(0, 0x20, 1);
    term();
    next_transfer();
    assert(mmce_fs_get_subq(&link, 1, 5, 3, &subq, &result) == 0 && result == MMCE_FS_RESULT_OK);
    assert(subq.lba == 0x1234 && subq.flags == 1 && subq.count == 32 && !memcmp(subq.q, q, 10));
    assert(begins == 1);
    /* RANGE still reports the entry count. */
    reset_script();
    head(0x15);
    add(5, 0, 1);
    add(0, 0, 1);
    add(0x40, 0, 1);
    add(0, MMCE_FS_RESULT_RANGE, 1);
    for (unsigned i = 0; i < 15; ++i)
        add(0, 0, 1);
    add(0, 0x00, 1); add(0, 0x20, 1);
    term();
    next_transfer();
    assert(mmce_fs_get_subq(&link, 1, 5, 0x40, &subq, &result) == 0 && result == MMCE_FS_RESULT_RANGE);
    assert(subq.count == 32 && subq.lba == 0);
    /* GET_SUBQ_AT: big-endian LBA, 8 CdlGetlocP bytes on OK. */
    reset_script();
    head(0x17);
    add(5, 0, 1);
    add(0, 0, 1); add(0x01, 0, 1); add(0x23, 0, 1); add(0x45, 0, 1);
    add(0, 0x00, 1);
    for (unsigned i = 0; i < 8; ++i)
        add(0, (uint8_t)(0x10 + i), 1);
    term();
    next_transfer();
    assert(mmce_fs_get_subq_at(&link, 1, 5, 0x012345, loc, &result) == 0 && result == MMCE_FS_RESULT_OK);
    for (unsigned i = 0; i < 8; ++i)
        assert(loc[i] == 0x10 + i);
    reset_script();
    head(0x17);
    add(5, 0, 1);
    add(0, 0, 1); add(0, 0, 1); add(0, 0, 1); add(7, 0, 1);
    add(0, MMCE_FS_RESULT_NOT_FOUND, 1);
    for (unsigned i = 0; i < 8; ++i)
        add(0, 0x55, 1);
    term();
    next_transfer();
    assert(mmce_fs_get_subq_at(&link, 1, 5, 7, loc, &result) == 0 && result == MMCE_FS_RESULT_NOT_FOUND);
    for (unsigned i = 0; i < 8; ++i)
        assert(loc[i] == 0);
    /* OPEN_DISC_BLOB: disc, tag, access; BUSY, handle frame on POLL. */
    reset_script();
    head(0x16);
    add(5, 0, 1);
    add('X', 0, 1); add('A', 0, 1); add('P', 0, 1); add('P', 0, 1);
    add(MMCE_FS_BLOB_REPLACE, 0, 1);
    busy();
    next_transfer();
    poll_head();
    add(0, 0x00, 1);
    add(0, 0x11, 1);
    term();
    next_transfer();
    assert(mmce_fs_open_disc_blob(&link, 1, 5, "XAPP", MMCE_FS_BLOB_REPLACE, &handle, &result) == 0);
    assert(result == MMCE_FS_RESULT_OK && handle == 0x11);
    /* SET_DISC_OVERLAY: disc, tag, guard:u32; BUSY, result frame on POLL. */
    reset_script();
    head(0x19);
    add(5, 0, 1);
    add('X', 0, 1); add('O', 0, 1); add('V', 0, 1); add('L', 0, 1);
    add(0x80, 0, 1); add(0, 0, 1); add(0x01, 0, 1); add(0x02, 0, 1);
    busy();
    next_transfer();
    poll_head();
    add(0, 0x03, 1);
    term();
    next_transfer();
    assert(mmce_fs_set_disc_overlay(&link, 1, 5, "XOVL", 0x80000102U, &result) == 0);
    assert(result == MMCE_FS_RESULT_INVALID);
    assert(mmce_fs_set_disc_overlay(&link, 1, 5, 0, 0, &result) == MMCE_FS_ARGUMENT);
    /* CHANGE_DISC: disc, number; BUSY, result frame on POLL. */
    reset_script();
    head(0x1b);
    add(5, 0, 1); add(3, 0, 1);
    busy();
    next_transfer();
    poll_head();
    add(0, 0x0e, 1);
    term();
    next_transfer();
    assert(mmce_fs_change_disc(&link, 1, 5, 3, &result) == 0 && result == MMCE_FS_RESULT_RANGE);
}

int main(void) {
    test_protocol();
    test_seek64();
    test_stream_sink(SIO_BLOCK_ACK_EACH);
    test_stream_sink(SIO_BLOCK_ACK_LAST);
    test_stream_errors();
    test_capability_errors();
    test_abort();
    test_directory_validation();
    test_confirmed_write_count();
    test_long_close();
    test_fast_ack();
    test_unsupported_and_busy();
    test_read_at();
    test_disc();
    test_disc_subq_blob();
    link.receive_block = receive_block;
    test_protocol();
    test_seek64();
    test_stream_sink(SIO_BLOCK_ACK_EACH);
    test_stream_sink(SIO_BLOCK_ACK_LAST);
    test_stream_errors();
    test_capability_errors();
    test_abort();
    test_directory_validation();
    test_confirmed_write_count();
    test_fast_ack();
    test_unsupported_and_busy();
    test_read_at();
    test_disc();
    test_disc_subq_blob();
    puts("MMCE FS tests passed: reads, framing, chaining, EOF, errors, retries, "
         "fast ACK, unsupported/busy, CLOSE_ALL, READ_AT, disc images, subchannel Q, blob views");
    return 0;
}
