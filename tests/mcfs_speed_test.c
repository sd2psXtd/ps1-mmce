/* SPDX-License-Identifier: MIT */
/* mcfs against a mocked mmce_fs layer: capability checks, speed settings,
   read fallback, handle release rules. */
#include <assert.h>
#include <string.h>

#include "mmce/mcfs.h"

static uint16_t rate;
static sio_block_ack_t policy;
static unsigned slot, attempts, aborts, failures, writes;
static int pending, abort_error, seek_error, read_error, close_error;
static unsigned caps_fault;
static uint8_t close_result, device_read_result;
static uint64_t position, fail_at, starts[256];
static uint16_t rates[256];
static sio_block_ack_t policies[256];

static int select_bus(void *ctx, unsigned port) { (void)ctx; (void)port; return 0; }
static int exchange(void *ctx, uint8_t tx, uint8_t *rx, int ack) {
    (void)ctx; (void)tx; (void)ack; *rx = 0; return 0;
}
static void deselect_bus(void *ctx) { (void)ctx; }
static const sio_bus_t bus = {.select = select_bus, .xfer = exchange, .deselect = deselect_bus};

/* Commands and metadata must run at the standard speed. */
static void assert_standard(void) {
    assert(rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
}

void mmce_fs_set_baud(unsigned port, uint16_t value) { assert(port == slot); rate = value; }
void mmce_fs_set_read_ack(unsigned port, sio_block_ack_t value) { assert(port == slot); policy = value; }

int mmce_fs_get_capabilities(const sio_bus_t *b, unsigned port, mmce_fs_capabilities_t *caps,
                             uint8_t *result) {
    assert(b == &bus && port == slot);
    assert_standard();
    memset(caps, 0, sizeof(*caps));
    caps->version = MMCE_FS_PROTOCOL_VERSION;
    caps->max_transfer = 4096;
    caps->max_path = 240;
    caps->read_block_size = 256;
    caps->max_read_blocks = 1;
    caps->buffer_count = 2;
    caps->max_handles = 4;
    caps->flags = 0x3f;
    switch (caps_fault) {
    case 1: caps->read_block_size = 128; break;
    case 2: caps->max_read_blocks = 4097; break;
    case 3: caps->max_transfer = 4097; break;
    case 4: caps->max_path = 1; break;
    case 5: caps->flags = 0x40; break;
    case 6: caps->buffer_count = 0; break;
    case 7: caps->max_handles = 0; break;
    case 8: caps->version = 0x0200; break;
    default: break;
    }
    *result = MMCE_FS_RESULT_OK;
    return 0;
}

int mmce_fs_open_file(const sio_bus_t *b, unsigned port, uint8_t flags, const char *path,
                      uint8_t *handle, uint8_t *result) {
    (void)b; (void)port; (void)flags; (void)path; (void)handle; (void)result;
    assert(!"mcfs_open must reject these modes locally");
    return 0;
}

int mmce_fs_close_file(const sio_bus_t *b, unsigned port, uint8_t handle, uint8_t *result) {
    assert(b == &bus && port == slot && handle == 7 && !pending);
    *result = close_result;
    return close_error;
}

int mmce_fs_close_dir(const sio_bus_t *b, unsigned port, uint8_t handle, uint8_t *result) {
    assert(b == &bus && port == slot && handle == 3 && !pending);
    *result = close_result;
    return close_error;
}

/* Device stand-in: data byte i of the file is (uint8_t)i. A failing
   attempt delivers 17 bytes, then the error. */
int mmce_fs_read_file(const sio_bus_t *b, unsigned port, uint8_t handle, uint8_t *data,
                      uint32_t length, uint32_t *got, uint8_t *result) {
    uint32_t count;
    int fail;

    assert(b == &bus && port == slot && handle == 7 && !pending && attempts < 256);
    starts[attempts] = position;
    rates[attempts] = rate;
    policies[attempts++] = policy;
    fail = failures && position >= fail_at;
    count = fail || device_read_result == MMCE_FS_RESULT_EOF ? 17U : length;
    if (device_read_result && device_read_result != MMCE_FS_RESULT_EOF)
        count = 0;
    if (count > length)
        count = length;
    for (uint32_t i = 0; i < count; ++i)
        data[i] = (uint8_t)(position + i);
    position += count;
    *got = count;
    *result = device_read_result;
    if (fail) {
        --failures;
        pending = 1;
        return read_error;
    }
    return 0;
}

int mmce_fs_write_file(const sio_bus_t *b, unsigned port, uint8_t handle, const uint8_t *data,
                       uint32_t length, uint32_t *written, uint8_t *result) {
    (void)data;
    assert(b == &bus && port == slot && handle == 7 && !pending);
    /* Writes use the context's reload and always check every ACK. */
    assert(rate == 0x12 && policy == SIO_BLOCK_ACK_EACH);
    ++writes;
    *written = length;
    *result = MMCE_FS_RESULT_OK;
    return 0;
}

int mmce_fs_abort(const sio_bus_t *b, unsigned port) {
    assert(b == &bus && port == slot);
    assert_standard();
    ++aborts;
    if (!abort_error)
        pending = 0;
    return abort_error;
}

int mmce_fs_seek_file(const sio_bus_t *b, unsigned port, uint8_t handle, int64_t offset,
                      uint8_t whence, uint64_t *out, uint8_t *result) {
    assert(b == &bus && port == slot && handle == 7 && !pending);
    assert_standard();
    if (seek_error)
        return seek_error;
    if (whence == MCFS_SEEK_SET)
        position = (uint64_t)offset;
    else
        position += (uint64_t)offset;
    *out = position;
    *result = MMCE_FS_RESULT_OK;
    return 0;
}

static void reset(void) {
    slot = 0;
    attempts = aborts = failures = writes = 0;
    pending = abort_error = seek_error = close_error = 0;
    close_result = MMCE_FS_RESULT_OK;
    caps_fault = 0;
    read_error = MMCE_FS_TRANSPORT;
    position = 100;
    fail_at = 0;
    device_read_result = MMCE_FS_RESULT_OK;
    rate = 0x10; /* mcfs_init must reset the per-slot settings */
    policy = SIO_BLOCK_ACK_LAST;
}

static void test_init_and_settings(void) {
    mcfs_t fs;

    memset(&fs, 0, sizeof(fs));
    assert(mcfs_set_speed(&fs, 0x20, SIO_BLOCK_ACK_EACH, 1) == MCFS_NOT_READY);
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0 && fs.ready);
    assert(fs.reload == 0x88 && fs.read_ack == SIO_BLOCK_ACK_EACH && fs.fallback);
    assert_standard();

    assert(mcfs_set_speed(&fs, 0, SIO_BLOCK_ACK_EACH, 1) == MMCE_FS_ARGUMENT);
    assert(mcfs_set_speed(&fs, 1, SIO_BLOCK_ACK_EACH, 1) == MMCE_FS_ARGUMENT);
    assert(mcfs_set_speed(&fs, 0x89, SIO_BLOCK_ACK_EACH, 1) == MMCE_FS_ARGUMENT);
    assert(mcfs_set_speed(&fs, 0x20, (sio_block_ack_t)7, 1) == MMCE_FS_ARGUMENT);
    assert(fs.reload == 0x88);
    assert(mcfs_set_speed(&fs, 0x13, SIO_BLOCK_ACK_LAST, 0) == 0);
    assert(fs.reload == 0x12 && fs.read_ack == SIO_BLOCK_ACK_LAST && !fs.fallback);

    /* Malformed or unsupported capabilities stop initialization. */
    for (unsigned fault = 1; fault <= 8; ++fault) {
        reset();
        caps_fault = fault;
        assert(mcfs_init(&fs, &bus, 0) ==
               (fault == 8 ? MMCE_FS_RESULT_UNSUPPORTED : MMCE_FS_REPLY));
        assert(!fs.ready);
    }
    assert(mcfs_init(0, &bus, 0) == MMCE_FS_ARGUMENT);
    assert(mcfs_init(&fs, &bus, 2) == MMCE_FS_ARGUMENT);
}

static void test_fallback(void) {
    mcfs_t fs;
    mcfs_file_t file = {7};
    uint8_t data[300];
    uint32_t got;

    /* Pipeline -> ACK EACH -> next reload; each retry restarts the request. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    assert(mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 1) == 0);
    failures = 3;
    assert(mcfs_read(&fs, &file, data, sizeof(data), &got) == 0 && got == sizeof(data));
    assert(attempts == 5 && aborts == 3 && position == 400);
    assert(policies[0] == SIO_BLOCK_ACK_LAST && rates[0] == 0x12);
    assert(policies[1] == SIO_BLOCK_ACK_EACH && rates[1] == 0x12);
    assert(policies[2] == SIO_BLOCK_ACK_EACH && rates[2] == 0x14);
    assert(policies[3] == SIO_BLOCK_ACK_EACH && rates[3] == 0x16);
    for (unsigned i = 0; i < 4; ++i)
        assert(starts[i] == 100);
    assert(starts[4] == 356 && rates[4] == 0x16);
    for (unsigned i = 0; i < sizeof(data); ++i)
        assert(data[i] == (uint8_t)(100 + i));
    assert(fs.reload == 0x16 && fs.read_ack == SIO_BLOCK_ACK_EACH);
    assert_standard();

    /* Positions above 4 GiB are restored exactly. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    assert(mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 1) == 0);
    position = UINT64_C(0x100000064);
    failures = 3;
    assert(mcfs_read(&fs, &file, data, sizeof(data), &got) == 0 && got == sizeof(data));
    for (unsigned i = 0; i < 4; ++i)
        assert(starts[i] == UINT64_C(0x100000064));
    assert(starts[4] == UINT64_C(0x100000164) && position == UINT64_C(0x100000190));
    assert(aborts == 3 && !pending);

    /* A reply error on slot 1 falls back the same way. */
    reset();
    slot = 1;
    assert(mcfs_init(&fs, &bus, 1) == 0);
    assert(mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 1) == 0);
    failures = 1;
    read_error = MMCE_FS_REPLY;
    assert(mcfs_read(&fs, &file, data, 30, &got) == 0 && got == 30);
    assert(attempts == 2 && policies[1] == SIO_BLOCK_ACK_EACH && starts[0] == starts[1]);

    /* At the standard speed nothing is slower: abort, restore, report. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    failures = 1;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT);
    assert(got == 0 && attempts == 1 && aborts == 1 && position == 100 && !pending);

    /* The first chunk stays counted when the second one fails. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    failures = 1;
    fail_at = 356;
    assert(mcfs_read(&fs, &file, data, 300, &got) == MMCE_FS_TRANSPORT);
    assert(got == 256 && position == 356 && attempts == 2 && aborts == 1);

    /* A failed abort ends the read. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    assert(mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 1) == 0);
    failures = 1;
    abort_error = MMCE_FS_TRANSPORT;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT && got == 0);
    assert(attempts == 1 && pending);

    /* Device results are final, never retried. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    device_read_result = MMCE_FS_RESULT_BAD_HANDLE;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_RESULT_BAD_HANDLE);
    assert(attempts == 1 && !aborts && got == 0);
    device_read_result = MMCE_FS_RESULT_EOF;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_RESULT_EOF && got == 17);
    assert(attempts == 2 && !aborts);

    /* Without a restart point there is no read. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    seek_error = MMCE_FS_TRANSPORT;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT && got == 0);
    assert(attempts == 0);

    /* Fallback off: one attempt, the partial count and error are reported. */
    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    assert(mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 0) == 0);
    failures = 1;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT && got == 17);
    assert(attempts == 1 && !aborts && rates[0] == 0x12 && policies[0] == SIO_BLOCK_ACK_LAST);
    assert_standard();
}

static void test_write_speed(void) {
    mcfs_t fs;
    mcfs_file_t file = {7};
    uint8_t data[5000] = {0};
    uint32_t written;

    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    assert(mcfs_set_speed(&fs, 0x12, SIO_BLOCK_ACK_LAST, 1) == 0);
    assert(mcfs_write(&fs, &file, data, sizeof(data), &written) == 0);
    assert(written == sizeof(data) && writes == 2);
    assert_standard();
}

static void test_handles(void) {
    mcfs_t fs;
    mcfs_file_t file = {7};
    mcfs_dir_t directory = {.handle = 3};

    reset();
    assert(mcfs_init(&fs, &bus, 0) == 0);
    assert(mcfs_open(&fs, "X", 3, &file) == MMCE_FS_ARGUMENT);
    assert(mcfs_open(&fs, "X", MMCE_FS_OPEN_CREATE, &file) == MMCE_FS_ARGUMENT);
    assert(mcfs_open(&fs, "X", MMCE_FS_OPEN_EXCLUSIVE | MMCE_FS_OPEN_WRITE, &file) ==
           MMCE_FS_ARGUMENT);
    assert(mcfs_open(&fs, "X", 0x100, &file) == MMCE_FS_ARGUMENT);
    assert(file.handle == 7);

    /* An ambiguous close keeps the handle; a device answer releases it. */
    close_error = MMCE_FS_TRANSPORT;
    assert(mcfs_close(&fs, &file) == MMCE_FS_TRANSPORT && file.handle == 7);
    assert(mcfs_closedir(&fs, &directory) == MMCE_FS_TRANSPORT && directory.handle == 3);
    close_error = 0;
    close_result = MMCE_FS_RESULT_ACCESS;
    assert(mcfs_close(&fs, &file) == MMCE_FS_RESULT_ACCESS && file.handle == 7);
    close_result = MMCE_FS_RESULT_IO_ERROR;
    assert(mcfs_close(&fs, &file) == MMCE_FS_RESULT_IO_ERROR && file.handle == 0xff);
    assert(mcfs_closedir(&fs, &directory) == MMCE_FS_RESULT_IO_ERROR && directory.handle == 0xff);
    file.handle = 7;
    directory.handle = 3;
    close_result = MMCE_FS_RESULT_BAD_HANDLE;
    assert(mcfs_close(&fs, &file) == MMCE_FS_RESULT_BAD_HANDLE && file.handle == 0xff);
    assert(mcfs_closedir(&fs, &directory) == MMCE_FS_RESULT_BAD_HANDLE && directory.handle == 0xff);
}

int main(void) {
    test_init_and_settings();
    test_fallback();
    test_write_speed();
    test_handles();
    return 0;
}
