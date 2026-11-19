#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fs/mcfs.h"

/* A stateful fake device implementing the staged MMCE FS protocol on the
   wire: it decodes every transfer (params, polls, streams) and answers
   from a small in-memory tree.  Each staged operation answers BUSY once
   (so the client's FS_POLL loop is exercised), and new params arriving
   while an operation is pending get the INTERNAL error frame (the client
   waits and retries). */

static uint8_t caps_frame[] = { 0, 'M', 'F', 'S', '1', 1, 0, 16, 8, 1, 0,
                                  0x10, 0, 0, 0xf0, 4, 0x3f, 0xff };

enum { ST_NONE, ST_OPEN, ST_READ, ST_WRITE, ST_SEEK, ST_PATH, ST_READDIR, ST_CLOSE };

enum { DEV_BLOCK_READY = 0x01, DEV_STREAM_COMPLETE = 0x02, DEV_STATUS_BUSY = 0xf0 };

static uint8_t file_data[5000];
static uint8_t out_data[1024];
static uint32_t out_size;
typedef struct { const char *name; uint8_t type; uint64_t size; } dev_entry_t;
static dev_entry_t entries[4];

static struct {
    unsigned t;          /* exchanges in the current transfer */
    uint8_t sub;
    int term_next;       /* next exchange must be the terminator (ack 0) */
    int stage, busy_once, pending_busy, readdir_pending, pending_status;
    unsigned err_i;
    unsigned pn, cap_i, ph, sph, fph, dirent;
    uint16_t plen[2], chunk;
    unsigned pi[2], sseq;
    int footer;
    uint8_t flags, handle, whence, result, out_handle;
    uint32_t v32, slen, sdone, count;
    uint64_t v64, rpos, cur_size, seek_position;
    char pp[2][240];
    unsigned dirpos[5];
} d;

static void dev_reset(void) {
    memset(&d, 0, sizeof(d));
    for (unsigned i = 0; i < sizeof(file_data); ++i) file_data[i] = (uint8_t)(i * 7);
    entries[0] = (dev_entry_t){ "ONE.BIN", MMCE_FS_TYPE_FILE, sizeof(file_data) };
    entries[1] = (dev_entry_t){ "SUB", MMCE_FS_TYPE_DIRECTORY, 0 };
    entries[2] = (dev_entry_t){ "OUT.TXT", MMCE_FS_TYPE_FILE, 0 };
    entries[3] = (dev_entry_t){ 0, 0, 0 };
}

static uint16_t min_u32(uint32_t a, uint32_t b) { return a < b ? (uint16_t)a : (uint16_t)b; }

/* Collects one params byte into the staged request fields. */
static void collect(uint8_t tx) {
    switch (d.sub) {
    case 0x01: /* OPEN_FILE: flags, length u16, bytes */
        if (d.pn == 0) d.flags = tx;
        else if (d.pn == 1) d.plen[0] = (uint16_t)(tx << 8);
        else if (d.pn == 2) { d.plen[0] |= tx; d.pi[0] = 0; }
        else d.pp[0][d.pi[0]++] = (char)tx;
        break;
    case 0x0a: /* OPEN_DIR: length u16, bytes (empty = root) */
        if (d.pn == 0) d.plen[0] = (uint16_t)(tx << 8);
        else if (d.pn == 1) { d.plen[0] |= tx; d.pi[0] = 0; }
        else d.pp[0][d.pi[0]++] = (char)tx;
        break;
    case 0x02: case 0x0c: case 0x0b: /* CLOSE_*, READ_DIR */
        d.handle = tx;
        break;
    case 0x03: case 0x04: /* READ_FILE uses blocks/final length; WRITE uses u32 */
        if (d.pn == 0) d.handle = tx;
        else d.v32 = (d.v32 << 8) | tx;
        break;
    case 0x05: /* SEEK_FILE: handle, signed offset i64, whence */
        if (d.pn == 0) d.handle = tx;
        else if (d.pn <= 8) d.v64 = (d.v64 << 8) | tx;
        else d.whence = tx;
        break;
    case 0x06: case 0x07: case 0x08: /* REMOVE_FILE / CREATE_DIR / REMOVE_DIR */
        if (d.pn == 0) d.plen[0] = (uint16_t)(tx << 8);
        else if (d.pn == 1) { d.plen[0] |= tx; d.pi[0] = 0; }
        else d.pp[0][d.pi[0]++] = (char)tx;
        break;
    case 0x09: /* RENAME: length u16, bytes, length u16, bytes */
        if (d.pn == 0) d.plen[0] = (uint16_t)(tx << 8);
        else if (d.pn == 1) { d.plen[0] |= tx; d.pi[0] = 0; }
        else if (d.pn < (unsigned)(2 + d.plen[0])) d.pp[0][d.pi[0]++] = (char)tx;
        else if (d.pn == (unsigned)(2 + d.plen[0])) d.plen[1] = (uint16_t)(tx << 8);
        else if (d.pn == (unsigned)(3 + d.plen[0])) { d.plen[1] |= tx; d.pi[1] = 0; }
        else d.pp[1][d.pi[1]++] = (char)tx;
        break;
    default:
        assert(!"unexpected subcommand");
    }
    ++d.pn;
}

static int params_done(void) {
    switch (d.sub) {
    case 0x01: return d.pn == 3u + d.plen[0];
    case 0x0a: return d.pn == 2u + d.plen[0];
    case 0x02: case 0x0c: case 0x0b: return d.pn == 1;
    case 0x03: case 0x04: return d.pn == 5;
    case 0x05: return d.pn == 10;
    case 0x06: case 0x07: case 0x08: return d.pn == 2u + d.plen[0];
    case 0x09: return d.pn == 4u + d.plen[0] + d.plen[1];
    default: return 0;
    }
}

/* Called when the last params byte was consumed: starts the staged op. */
static void start_stage(void) {
    switch (d.sub) {
    case 0x01: case 0x0a:
        d.stage = ST_OPEN;
        d.out_handle = d.sub == 0x01 ? 3 : 4;
        d.result = MMCE_FS_RESULT_OK;
        if (d.sub == 0x0a) d.dirpos[d.out_handle] = 0; /* fresh listing */
        if (d.sub == 0x01) {
            if (!d.plen[0]) d.result = MMCE_FS_RESULT_INVALID;
            else if (strcmp(d.pp[0], "ONE.BIN") && strcmp(d.pp[0], "OUT.TXT"))
                d.result = MMCE_FS_RESULT_NOT_FOUND;
            else {
                d.cur_size = strcmp(d.pp[0], "ONE.BIN") ? out_size : entries[0].size;
                d.rpos = 0;
                if (!strcmp(d.pp[0], "OUT.TXT") && (d.flags & MMCE_FS_OPEN_TRUNCATE)) out_size = 0;
            }
        }
        if (d.result != MMCE_FS_RESULT_OK) d.out_handle = 0xff;
        break;
    case 0x02: case 0x0c: d.stage = ST_CLOSE; d.result = MMCE_FS_RESULT_OK; break;
    case 0x03:
        d.stage = ST_READ;
        d.slen = d.v32 >> 16U ? ((d.v32 >> 16U) - 1U) * MMCE_FS_BLOCK_SIZE + (d.v32 & 0xffffU) : 0U;
        d.sdone = 0;
        d.sseq = 0;
        break;
    case 0x04:
        d.stage = ST_WRITE;
        d.slen = d.v32;
        d.sdone = 0;
        d.sseq = 0;
        break;
    case 0x05: d.stage = ST_SEEK; break;
    case 0x06:
        d.stage = ST_PATH;
        d.result = MMCE_FS_RESULT_OK;
        for (unsigned i = 0; entries[i].name; ++i)
            if (!strcmp(entries[i].name, d.pp[0])) entries[i].name = "";
        break;
    case 0x07: d.stage = ST_PATH; d.result = MMCE_FS_RESULT_OK; break;
    case 0x08:
        d.stage = ST_PATH;
        d.result = strcmp(d.pp[0], "SUB") ? MMCE_FS_RESULT_OK : MMCE_FS_RESULT_NOT_EMPTY;
        break;
    case 0x09: d.stage = ST_PATH; d.result = MMCE_FS_RESULT_OK; break;
    case 0x0b:
        d.stage = ST_READDIR;
        d.dirent = d.dirpos[d.handle];
        break;
    default:
        assert(!"unexpected subcommand");
    }
    d.busy_once = 1;
}

/* INTERNAL error frames for params arriving while an operation is pending. */
static void emit_busy_error(uint8_t *rx) {
    unsigned len = d.sub == 0x01 || d.sub == 0x0a ? 3
                 : d.sub == 0x03 || d.sub == 0x04 ? 7 : 2;
    static const uint8_t open_err[] = { 0xff, 0xff, 0xff };
    static const uint8_t stream_err[] = { 0x02, 0xff, 0, 0, 0, 0, 0xff };
    static const uint8_t plain_err[] = { 0xff, 0xff };
    const uint8_t *seq = (d.sub == 0x01 || d.sub == 0x0a) ? open_err
                       : (d.sub == 0x03 || d.sub == 0x04) ? stream_err : plain_err;
    *rx = seq[d.err_i++];
    if (d.err_i == len) {
        d.term_next = 1;
        d.err_i = 0;
    }
}

/* Emits the stream footer (0x02 marker, result, count u32, terminator). */
static void emit_footer(uint8_t *rx) {
    if (d.fph == 0) *rx = DEV_STREAM_COMPLETE;
    else if (d.fph == 1) *rx = d.result;
    else *rx = (uint8_t)(d.count >> (8 * (5 - d.fph)));
    if (d.fph == 5) { /* last count byte: next exchange is the terminator */
        d.stage = ST_NONE;
        d.footer = 0;
        d.term_next = 1;
        d.ph = 0;
        d.fph = 0;
        return;
    }
    ++d.fph;
}

/* One poll-transfer byte after the accepted marker. */
static void poll_byte(uint8_t *rx, uint8_t tx) {
    unsigned ph = d.ph++;
    if (d.pending_status) { /* status byte after a block, same transfer */
        d.pending_status = 0;
        d.ph = 0;
        if (d.stage == ST_WRITE) { /* a committed block is always acked BUSY */
            *rx = DEV_STATUS_BUSY;
            d.term_next = 1;
        } else {
            *rx = 0; /* availability: this fake yields once per poll */
            d.term_next = 1;
            if (d.sdone >= d.slen) d.stage = ST_NONE;
        }
        return;
    }
    if (d.busy_once) {
        *rx = 0xf0;
        d.term_next = 1;
        d.busy_once = 0;
        d.ph = 0;
        return;
    }
    switch (d.stage) {
    case ST_OPEN:
        *rx = ph == 0 ? d.result : d.out_handle;
        if (ph == 1) { d.stage = ST_NONE; d.term_next = 1; d.ph = 0; }
        break;
    case ST_CLOSE: case ST_PATH:
        *rx = d.result;
        d.stage = ST_NONE;
        d.term_next = 1;
        d.ph = 0;
        break;
    case ST_SEEK:
        if (ph == 0) {
            uint64_t base = d.whence == MCFS_SEEK_SET ? 0 :
                d.whence == MCFS_SEEK_CUR ? d.rpos : d.cur_size;
            uint64_t magnitude = (d.v64 >> 63) ? 0U - d.v64 : d.v64;
            int valid = (d.v64 >> 63) ? magnitude <= base : magnitude <= INT64_MAX - base;
            uint64_t target = (d.v64 >> 63) ? base - magnitude : base + magnitude;
            if (!valid) {
                d.result = MMCE_FS_RESULT_RANGE;
                d.seek_position = 0;
            } else {
                d.result = MMCE_FS_RESULT_OK;
                d.rpos = target;
                d.seek_position = target;
            }
            *rx = d.result;
        } else {
            *rx = (uint8_t)(d.seek_position >> (8 * (8 - ph)));
            if (ph == 8) { d.stage = ST_NONE; d.term_next = 1; d.ph = 0; }
        }
        break;
    case ST_READ:
        if (d.footer) { emit_footer(rx); break; }
        if (ph == 0) {
            uint32_t want = d.slen - d.sdone;
            uint64_t avail = d.cur_size > d.rpos ? d.cur_size - d.rpos : 0;
            d.chunk = min_u32(want, MMCE_FS_BLOCK_SIZE);
            if (d.chunk > avail) d.chunk = (uint16_t)avail;
            if (d.chunk == 0) {
                d.footer = 1;
                d.fph = 0;
                d.result = d.sdone == d.slen ? MMCE_FS_RESULT_OK : MMCE_FS_RESULT_EOF;
                d.count = d.sdone;
                emit_footer(rx);
                break;
            }
            *rx = DEV_BLOCK_READY;
            d.sph = 1;
            break;
        }
        if (d.sph <= 4) {
            unsigned word = d.sph <= 2 ? d.sseq : d.chunk;
            *rx = (d.sph & 1) ? (uint8_t)(word >> 8) : (uint8_t)word;
            ++d.sph;
            break;
        }
        {
            unsigned i = d.sph - 5;
            *rx = (uint8_t)((d.rpos + i) * 7U);
            ++d.sph;
            if (i + 1 == d.chunk) {
                d.rpos += d.chunk;
                d.sdone += d.chunk;
                ++d.sseq;
                d.pending_status = 1;
                d.ph = 0;
                d.sph = 0;
            }
        }
        break;
    case ST_WRITE:
        if (d.footer) { emit_footer(rx); break; }
        if (d.sph == 0) {
            uint32_t remaining = d.slen - d.sdone;
            if (remaining == 0) { /* all data written: report the footer */
                d.footer = 1;
                d.fph = 0;
                d.result = MMCE_FS_RESULT_OK;
                d.count = d.sdone;
                emit_footer(rx);
                break;
            }
            d.chunk = min_u32(remaining, MMCE_FS_BLOCK_SIZE);
            *rx = DEV_BLOCK_READY;
            ++d.sph;
            break;
        }
        if (d.sph <= 4) {
            unsigned expect = d.sph <= 2 ? d.sseq : d.chunk;
            uint8_t eb = (d.sph & 1) ? (uint8_t)(expect >> 8) : (uint8_t)expect;
            assert(tx == eb);
            *rx = 0x00;
            ++d.sph;
            break;
        }
        {
            unsigned i = d.sph - 5;
            assert(d.sdone + i < sizeof(out_data));
            out_data[d.sdone + i] = tx;
            *rx = 0x00;
            if (i + 1 == d.chunk) {
                d.sdone += d.chunk;
                ++d.sseq;
                if (d.sdone >= d.slen) {
                    out_size = d.sdone;
                    entries[2].size = out_size;
                }
                d.pending_status = 1;
                d.ph = 0;
                d.sph = 0;
            }
            ++d.sph;
        }
        break;
    case ST_READDIR: {
        const char *name = entries[d.dirent].name;
        if (ph == 0) {
            if (!name) {
                *rx = MMCE_FS_RESULT_EOF;
                d.stage = ST_NONE;
                d.term_next = 1;
                d.ph = 0;
                break;
            }
            *rx = MMCE_FS_RESULT_OK;
            break;
        }
        uint16_t nl = (uint16_t)(strlen(name) + 1);
        if (ph == 1) *rx = entries[d.dirent].type;
        else if (ph <= 9) *rx = (uint8_t)(entries[d.dirent].size >> (8 * (9 - ph)));
        else if (ph == 10) *rx = (uint8_t)(nl >> 8);
        else if (ph == 11) *rx = (uint8_t)nl;
        else {
            unsigned i = ph - 12;
            *rx = (uint8_t)name[i];
            if (i + 1 == nl) {
                ++d.dirent;
                d.dirpos[d.handle] = d.dirent;
                d.stage = ST_NONE; /* next READ_DIR is queued fresh */
                d.pending_busy = 1; /* answer 0xF0 (next entry queued) */
                d.ph = 0;
            }
        }
        break;
    }
    default:
        assert(!"unexpected stage");
    }
}

static int dev_xfer(void *ctx, uint8_t tx, uint8_t *rx, int ack) {
    (void)ctx;
    *rx = 0xff;
    if (d.term_next) {
        assert(tx == 0 && ack == 0);
        d.term_next = 0;
        d.t = 0;
        d.sub = 0;
        return 0;
    }
    assert(ack == 1);
    unsigned n = d.t++;
    if (n == 0) { assert(tx == 0x81); *rx = 0x00; return 0; }
    if (n == 1) { assert(tx == 0x28); *rx = 0x00; return 0; }
    if (n == 2) { /* subcommand: session values (v32/whence/plen) survive */
        d.sub = tx;
        *rx = 0x5a;
        return 0;
    }
    if (n == 3) { *rx = 0x00; return 0; }
    if (d.readdir_pending) { /* queued READ_DIR is instant: absorb it */
        d.readdir_pending = 0;
        d.stage = ST_NONE;
    }
    if (d.pending_busy) { /* BUSY marker (or the 0xF0 next-entry requeue) */
        *rx = 0xf0;
        d.term_next = 1;
        d.pending_busy = 0;
        return 0;
    }
    if (d.sub == 0x00) { /* GET_CAPABILITIES */
        *rx = caps_frame[d.cap_i++];
        if (d.cap_i == sizeof(caps_frame)) d.term_next = 1;
        return 0;
    }
    if (d.sub == 0x0d) { /* FS_POLL */
        if (n == 4) { *rx = 0x00; return 0; } /* poll accepted */
        poll_byte(rx, tx);
        return 0;
    }
    if (d.stage != ST_NONE) {
        emit_busy_error(rx);
        return 0;
    }
    collect(tx);
    *rx = 0x00;
    if (params_done()) {
        start_stage();
        d.pn = 0;
        d.pending_busy = 1;
    }
    return 0;
}

static int fake_select(void *context, unsigned slot) {
    (void)context;
    assert(slot == 1);
    d.t = 0;
    d.cap_i = 0;
    d.ph = d.sph = d.fph = 0;
    d.footer = 0;
    d.err_i = 0;
    d.pn = 0;
    d.pi[0] = d.pi[1] = 0;
    return 0;
}
static int fake_xfer(void *context, uint8_t tx, uint8_t *rx, int ack) {
    (void)context;
    return dev_xfer(0, tx, rx, ack);
}
static void fake_deselect(void *context) { (void)context; }
static void fake_wait_us(void *context, uint32_t us) { (void)context; (void)us; }

static const mc_link_t fake = { 0, fake_select, fake_xfer, fake_deselect, fake_wait_us, 0, 0, 0, 0, 0 };

int main(void) {
    static mcfs_t fs;
    static mcfs_file_t f;
    static mcfs_dir_t dir;
    static mcfs_stat_t st;
    static uint8_t big[6144];
    uint32_t got, put;
    uint64_t pos;

    dev_reset();

    assert(mcfs_init(&fs, &fake, 1) == 0);
    assert(fs.ready && fs.caps.version == MMCE_FS_PROTOCOL_VERSION && fs.caps.max_transfer == 4096);

    /* Chunked read across the device's 4096 max transfer: 4096 + 904. */
    assert(mcfs_open(&fs, "ONE.BIN", MMCE_FS_OPEN_READ, &f) == 0);
    assert(mcfs_read(&fs, &f, big, 5000, &got) == 0 && got == 5000);
    for (unsigned i = 0; i < 5000; ++i) assert(big[i] == (uint8_t)(i * 7));

    /* EOF mid-chunk and at chunk start. */
    assert(mcfs_seek(&fs, &f, 4990, MCFS_SEEK_SET) == 0);
    assert(mcfs_read(&fs, &f, big, 100, &got) == MMCE_FS_RESULT_EOF && got == 10);
    assert(mcfs_seek(&fs, &f, 0, MCFS_SEEK_SET) == 0);
    assert(mcfs_read(&fs, &f, big, 6000, &got) == MMCE_FS_RESULT_EOF && got == 5000);

    /* Seek / tell. */
    assert(mcfs_seek(&fs, &f, 2000000000LL, MCFS_SEEK_SET) == 0);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == 2000000000u);
    assert(mcfs_seek(&fs, &f, -1999999998LL, MCFS_SEEK_CUR) == 0);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == 2);
    assert(mcfs_seek(&fs, &f, -1, MCFS_SEEK_SET) == MMCE_FS_RESULT_RANGE);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == 2);
    assert(mcfs_close(&fs, &f) == 0);

    /* Write in 256-byte stream blocks. */
    assert(mcfs_open(&fs, "OUT.TXT", MMCE_FS_OPEN_WRITE | MMCE_FS_OPEN_CREATE | MMCE_FS_OPEN_TRUNCATE, &f) == 0);
    for (unsigned i = 0; i < 600; ++i) big[i] = (uint8_t)(255 - i);
    assert(mcfs_write(&fs, &f, big, 600, &put) == 0 && put == 600);
    assert(mcfs_close(&fs, &f) == 0);

    /* Directory iteration over the root. */
    assert(mcfs_opendir(&fs, "", &dir) == 0);
    assert(mcfs_readdir(&fs, &dir) == 0 && !strcmp(dir.name, "ONE.BIN") &&
           dir.type == MMCE_FS_TYPE_FILE && dir.size == 5000);
    assert(mcfs_readdir(&fs, &dir) == 0 && !strcmp(dir.name, "SUB") &&
           dir.type == MMCE_FS_TYPE_DIRECTORY && dir.size == 0);
    assert(mcfs_readdir(&fs, &dir) == 0 && !strcmp(dir.name, "OUT.TXT") && dir.size == 600);
    assert(mcfs_readdir(&fs, &dir) == MMCE_FS_RESULT_EOF);
    assert(mcfs_closedir(&fs, &dir) == 0);

    /* stat via parent-directory scan. */
    assert(mcfs_stat(&fs, "ONE.BIN", &st) == 0 && st.type == MMCE_FS_TYPE_FILE && st.size == 5000);
    assert(mcfs_stat(&fs, "SUB", &st) == 0 && st.type == MMCE_FS_TYPE_DIRECTORY);
    assert(mcfs_stat(&fs, "MISSING", &st) == MMCE_FS_RESULT_NOT_FOUND);

    /* Sparse virtual file: exercise native seeks, metadata and reads beyond
       4 GiB without allocating a large host buffer. */
    entries[0].size = UINT64_C(0x200000011);
    assert(mcfs_stat(&fs, "ONE.BIN", &st) == 0 && st.size == entries[0].size);
    assert(mcfs_open(&fs, "ONE.BIN", MMCE_FS_OPEN_READ, &f) == 0);
    assert(mcfs_seek(&fs, &f, 0, MCFS_SEEK_END) == 0);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == UINT64_C(0x200000011));
    assert(mcfs_seek(&fs, &f, -17, MCFS_SEEK_END) == 0);
    assert(mcfs_read(&fs, &f, big, 32, &got) == MMCE_FS_RESULT_EOF && got == 17);
    for (unsigned i = 0; i < got; ++i) assert(big[i] == (uint8_t)(i * 7U));
    assert(mcfs_seek(&fs, &f, INT64_C(0xfffffffe), MCFS_SEEK_SET) == 0);
    assert(mcfs_read(&fs, &f, big, 8, &got) == 0 && got == 8);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == UINT64_C(0x100000006));
    for (unsigned i = 0; i < got; ++i) assert(big[i] == (uint8_t)((UINT64_C(0xfffffffe) + i) * 7U));
    assert(mcfs_seek(&fs, &f, INT64_MAX, MCFS_SEEK_SET) == 0);
    assert(mcfs_seek(&fs, &f, 1, MCFS_SEEK_CUR) == MMCE_FS_RESULT_RANGE);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == INT64_MAX);
    assert(mcfs_seek(&fs, &f, INT64_MIN, MCFS_SEEK_CUR) == MMCE_FS_RESULT_RANGE);
    assert(mcfs_tell(&fs, &f, &pos) == 0 && pos == INT64_MAX);
    assert(mcfs_close(&fs, &f) == 0);

    /* Mutations. */
    assert(mcfs_mkdir(&fs, "NEW") == 0);
    assert(mcfs_rmdir(&fs, "SUB") == MMCE_FS_RESULT_NOT_EMPTY);
    assert(mcfs_rename(&fs, "ONE.BIN", "TWO.BIN") == 0);

    /* L3 enforces the negotiated path limit before touching the wire. */
    fs.caps.max_path = 8;
    assert(mcfs_open(&fs, "12345678", MMCE_FS_OPEN_READ, &f) ==
           MMCE_FS_RESULT_NAME_TOO_LONG);
    assert(mcfs_open(&fs, "", MMCE_FS_OPEN_READ, &f) == MMCE_FS_ARGUMENT);
    assert(mcfs_mkdir(&fs, 0) == MMCE_FS_ARGUMENT);

    /* Zero-sized mandatory capabilities are malformed. */
    caps_frame[5] = 1;
    caps_frame[6] = 1;
    dev_reset();
    assert(mcfs_init_raw(&fs, &fake, 1) == MMCE_FS_RESULT_UNSUPPORTED && !fs.ready);
    caps_frame[5] = 1;
    caps_frame[6] = 0;
    caps_frame[11] = caps_frame[12] = 0;
    dev_reset();
    assert(mcfs_init(&fs, &fake, 1) == MMCE_FS_REPLY && !fs.ready);

    puts("mcfs tests passed: capabilities, paths, chunked I/O, seek, dirs, stat, mutations");
    return 0;
}
/* SPDX-License-Identifier: MIT */
