#include <assert.h>
#include <string.h>
#include "mmce/mcfs.h"
#include "mmce/config.h"

static const char *config;
static uint16_t rate;
static sio_block_ack_t policy;
static unsigned slot, attempts, aborts, failures, closes;
static int pending, config_open, abort_error, seek_error, read_error;
static int close_error;
static unsigned caps_fault;
static uint8_t close_result;
static uint8_t device_read_result;
static uint64_t position, fail_at, starts[256];
static uint32_t config_position;
static uint16_t rates[256];
static sio_block_ack_t policies[256];

static int select_bus(void *ctx, unsigned port) { (void)ctx; (void)port; return 0; }
static int exchange(void *ctx, uint8_t tx, uint8_t *rx, int ack) {
    (void)ctx; (void)tx; (void)ack; *rx = 0; return 0;
}
static void deselect_bus(void *ctx) { (void)ctx; }
static const mc_link_t bus = {.select = select_bus, .xfer = exchange, .deselect = deselect_bus};

void mmce_fs_set_baud(unsigned port, uint16_t value) { assert(port == slot); rate = value; }
void mmce_fs_set_read_ack(unsigned port, sio_block_ack_t value) { assert(port == slot); policy = value; }
int mmce_fs_get_capabilities(const mc_link_t *link, unsigned port,
                            mmce_fs_capabilities_t *caps, uint8_t *result) {
    assert(link == &bus && port == slot);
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
    default: break;
    }
    *result = MMCE_FS_RESULT_OK;
    return 0;
}
int mmce_fs_open_file(const mc_link_t *link, unsigned port, uint8_t flags,
                      const char *path, uint8_t *handle, uint8_t *result) {
    assert(link == &bus && port == slot && rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
    assert(flags == MMCE_FS_OPEN_READ && !strcmp(path, ".mmceps1/config.ini"));
    config_open = config != 0;
    *handle = config_open ? 2 : 0xff;
    *result = config_open ? MMCE_FS_RESULT_OK : MMCE_FS_RESULT_NOT_FOUND;
    return 0;
}
int mmce_fs_close_file(const mc_link_t *link, unsigned port, uint8_t handle, uint8_t *result) {
    if (handle == 7) {
        assert(link == &bus && port == slot && !pending);
        *result = close_result;
        return close_error;
    }
    assert(link == &bus && port == slot && handle == 2 && config_open && !pending);
    assert(rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
    config_open = 0;
    ++closes;
    *result = MMCE_FS_RESULT_OK;
    return 0;
}
int mmce_fs_close_dir(const mc_link_t *link, unsigned port, uint8_t handle, uint8_t *result) {
    assert(link == &bus && port == slot && handle == 3 && !pending);
    *result = close_result;
    return close_error;
}
int mmce_fs_read_file(const mc_link_t *link, unsigned port, uint8_t handle,
                      uint8_t *data, uint32_t length, uint32_t *got, uint8_t *result) {
    uint32_t count;
    int fail;
    assert(link == &bus && port == slot && !pending);
    *result = MMCE_FS_RESULT_OK;
    if (handle == 2) {
        assert(config_open && rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
        count = (uint32_t)strlen(config) - config_position;
        if (count > length) count = length;
        memcpy(data, config + config_position, count);
        config_position += count;
        *got = count;
        *result = count < length ? MMCE_FS_RESULT_EOF : MMCE_FS_RESULT_OK;
        return 0;
    }
    assert(handle == 7 && attempts < 256);
    starts[attempts] = position;
    rates[attempts] = rate;
    policies[attempts++] = policy;
    fail = failures && position >= fail_at;
    count = fail || device_read_result == MMCE_FS_RESULT_EOF ? 17U : length;
    if (device_read_result && device_read_result != MMCE_FS_RESULT_EOF) count = 0;
    if (count > length) count = length;
    for (uint32_t i = 0; i < count; ++i) data[i] = (uint8_t)(position + i);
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
int mmce_fs_abort(const mc_link_t *link, unsigned port) {
    assert(link == &bus && port == slot && rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
    ++aborts;
    if (!abort_error) pending = 0;
    return abort_error;
}
int mmce_fs_seek_file(const mc_link_t *link, unsigned port, uint8_t handle,
                      int64_t offset, uint8_t whence, uint64_t *out, uint8_t *result) {
    assert(link == &bus && port == slot && handle == 7 && !pending);
    assert(rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
    if (seek_error) return seek_error;
    if (whence == MCFS_SEEK_SET) position = (uint64_t)offset;
    else position += (uint64_t)offset;
    *out = position;
    *result = MMCE_FS_RESULT_OK;
    return 0;
}

static void reset(const char *text) {
    config = text;
    slot = 0;
    attempts = aborts = failures = closes = 0;
    pending = config_open = abort_error = seek_error = 0;
    close_error = 0;
    close_result = MMCE_FS_RESULT_OK;
    caps_fault = 0;
    read_error = MMCE_FS_TRANSPORT;
    position = 100;
    config_position = 0;
    fail_at = 0;
    device_read_result = MMCE_FS_RESULT_OK;
    rate = 0x10;
    policy = SIO_BLOCK_ACK_LAST;
}

static void parse(const char *text, int valid, unsigned expected, sio_block_ack_t mode) {
    char buffer[1024];
    uint16_t reload = 0x88;
    sio_block_ack_t ack = SIO_BLOCK_ACK_EACH;
    strcpy(buffer, text);
    assert(mmce_config_parse(buffer, &reload, &ack) == valid);
    assert(reload == (valid ? expected : 0x88));
    assert(ack == (valid ? mode : SIO_BLOCK_ACK_EACH));
}

int main(void) {
    mcfs_t fs;
    mcfs_file_t file = {7};
    uint8_t data[300];
    uint32_t got;
    char oversized[600];
    mcfs_dir_t directory = {.handle = 3};

    parse("[sio]\nfactor=1\nreload=0x13\nread_mode=pipeline\n", 1, 0x12, SIO_BLOCK_ACK_LAST);
    parse("; comment\r\n[other]\nfactor=64\n[sio]\r\n factor = 1 # comment\nreload=136\nread_mode=no_ack\n", 1, 0x88, SIO_BLOCK_ACK_NONE);
    parse("[sio]\nfactor=1\nreload=2\nread_mode=ack_each", 1, 2, SIO_BLOCK_ACK_EACH);
    parse("[sio]\nfactor=16\nreload=20\nread_mode=pipeline", 0, 0, 0);
    parse("[sio]\nfactor=1\nreload=1\nread_mode=pipeline", 0, 0, 0);
    parse("[sio]\nfactor=1\nreload=137\nread_mode=pipeline", 0, 0, 0);
    parse("[sio]\nfactor=1\nreload=20\nread_mode=unknown", 0, 0, 0);
    parse("[sio]\nfactor=1\nreload=20\nreload=22\nread_mode=pipeline", 0, 0, 0);
    parse("[sio]\nreload=20\nread_mode=pipeline", 0, 0, 0);

    reset(0);
    assert(mcfs_init(&fs, &bus, 0) == 0 && fs.adaptive && !fs.config_loaded);
    assert(fs.read_reload == 0x88 && fs.read_ack == SIO_BLOCK_ACK_EACH && closes == 0);
    reset("malformed");
    assert(mcfs_init(&fs, &bus, 0) == 0 && !fs.config_loaded && closes == 1);
    memset(oversized, 'x', sizeof(oversized) - 1);
    oversized[sizeof(oversized) - 1] = 0;
    reset(oversized);
    assert(mcfs_init(&fs, &bus, 0) == 0 && !fs.config_loaded && closes == 1);

    reset("[sio]\nfactor=1\nreload=0x12\nread_mode=pipeline\n");
    assert(mcfs_init(&fs, &bus, 0) == 0 && fs.config_loaded && closes == 1);
    assert(rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
    failures = 3;
    assert(mcfs_read(&fs, &file, data, sizeof(data), &got) == 0 && got == sizeof(data));
    assert(attempts == 5 && aborts == 3 && position == 400);
    assert(policies[0] == SIO_BLOCK_ACK_LAST && policies[1] == SIO_BLOCK_ACK_NONE);
    assert(policies[2] == SIO_BLOCK_ACK_EACH && policies[3] == SIO_BLOCK_ACK_LAST);
    for (unsigned i = 0; i < 4; ++i) assert(starts[i] == 100);
    assert(starts[4] == 356 && rates[0] == 0x12 && rates[3] == 0x14);
    for (unsigned i = 0; i < sizeof(data); ++i) assert(data[i] == (uint8_t)(100 + i));
    assert(fs.read_reload == 0x14 && fs.read_ack == SIO_BLOCK_ACK_LAST);
    assert(rate == 0x88 && policy == SIO_BLOCK_ACK_EACH);
    assert(mcfs_read(&fs, &file, data, 1, &got) == 0 && got == 1);
    assert(rates[5] == 0x14 && starts[5] == 400);

    reset("[sio]\nfactor=1\nreload=0x12\nread_mode=pipeline");
    assert(mcfs_init(&fs, &bus, 0) == 0);
    position = UINT64_C(0x100000064);
    failures = 3;
    assert(mcfs_read(&fs, &file, data, sizeof(data), &got) == 0 && got == sizeof(data));
    for (unsigned i = 0; i < 4; ++i) assert(starts[i] == UINT64_C(0x100000064));
    assert(starts[4] == UINT64_C(0x100000164) && position == UINT64_C(0x100000190));
    assert(aborts == 3 && !pending);

    reset(0);
    assert(mcfs_init(&fs, &bus, 0) == 0);
    failures = 1;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT);
    assert(got == 0 && attempts == 1 && aborts == 1 && position == 100 && !pending);
    reset("[sio]\nfactor=1\nreload=0x12\nread_mode=pipeline");
    assert(mcfs_init(&fs, &bus, 0) == 0);
    failures = 1;
    abort_error = MMCE_FS_TRANSPORT;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT && got == 0);
    assert(attempts == 1 && pending);

    reset("[sio]\nfactor=1\nreload=0x12\nread_mode=no_ack");
    slot = 1;
    assert(mcfs_init(&fs, &bus, 1) == 0 && fs.slot == 1);
    failures = 1;
    read_error = MMCE_FS_REPLY;
    assert(mcfs_read(&fs, &file, data, 30, &got) == 0 && got == 30);
    assert(attempts == 2 && policies[0] == SIO_BLOCK_ACK_NONE && policies[1] == SIO_BLOCK_ACK_EACH);
    assert(starts[0] == starts[1] && fs.read_ack == SIO_BLOCK_ACK_EACH);

    reset(0);
    assert(mcfs_init(&fs, &bus, 0) == 0);
    failures = 1;
    fail_at = 356;
    assert(mcfs_read(&fs, &file, data, 300, &got) == MMCE_FS_TRANSPORT);
    assert(got == 256 && position == 356 && attempts == 2 && aborts == 1);
    for (unsigned i = 0; i < got; ++i) assert(data[i] == (uint8_t)(100 + i));

    reset(0);
    assert(mcfs_init(&fs, &bus, 0) == 0);
    device_read_result = MMCE_FS_RESULT_BAD_HANDLE;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_RESULT_BAD_HANDLE);
    assert(attempts == 1 && !aborts && got == 0);
    device_read_result = MMCE_FS_RESULT_EOF;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_RESULT_EOF && got == 17);
    assert(attempts == 2 && !aborts);

    reset(0);
    assert(mcfs_init(&fs, &bus, 0) == 0);
    seek_error = MMCE_FS_TRANSPORT;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT && got == 0);
    assert(attempts == 0);

    reset(0);
    assert(mcfs_init_raw(&fs, &bus, 0) == 0 && !fs.adaptive && !closes);
    failures = 1;
    assert(mcfs_read(&fs, &file, data, 30, &got) == MMCE_FS_TRANSPORT && got == 17);
    assert(attempts == 1 && !aborts);

    /* Malformed mandatory capabilities stop initialization before file I/O. */
    for (unsigned fault = 1; fault <= 7; ++fault) {
        reset(0);
        caps_fault = fault;
        assert(mcfs_init_raw(&fs, &bus, 0) == MMCE_FS_REPLY && !fs.ready);
        assert(!attempts && !config_open);
    }

    reset(0);
    assert(mcfs_init_raw(&fs, &bus, 0) == 0);
    assert(mcfs_open(&fs, "X", 3, &file) == MMCE_FS_ARGUMENT);
    assert(mcfs_open(&fs, "X", MMCE_FS_OPEN_CREATE, &file) == MMCE_FS_ARGUMENT);
    assert(mcfs_open(&fs, "X", MMCE_FS_OPEN_EXCLUSIVE | MMCE_FS_OPEN_WRITE,
                     &file) == MMCE_FS_ARGUMENT);
    assert(mcfs_open(&fs, "X", 0x100, &file) == MMCE_FS_ARGUMENT);
    assert(file.handle == 7 && !config_open);

    /* Ambiguous replies retain handles; acknowledged release/error consumes them. */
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
    return 0;
}
/* SPDX-License-Identifier: MIT */
