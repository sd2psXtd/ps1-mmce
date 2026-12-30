#!/usr/bin/env python3
"""Host test for tools/psx_unpack.py and the blob UEXE, with small programs made here."""
import pathlib
import random
import struct
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / 'tools'))
import mmce_disc as md  # noqa: E402
import psx_unpack as pu  # noqa: E402

T0, T1, T2, T3, SP, GP, RA = 8, 9, 10, 11, 29, 28, 31


def i(op, rs, rt, value): return op << 26 | rs << 21 | rt << 16 | value & 0xffff
def lui(rt, value): return i(15, 0, rt, value)
def ori(rt, rs, value): return i(13, rs, rt, value)
def addiu(rt, rs, value): return i(9, rs, rt, value)
def lw(rt, at, rs): return i(35, rs, rt, at)
def sw(rt, at, rs): return i(43, rs, rt, at)
def bne(rs, rt, words): return i(5, rs, rt, words)
def xori(rt, rs, value): return i(14, rs, rt, value)
def jr(rs): return rs << 21 | 8
def address(rt, value): return [lui(rt, value >> 16), ori(rt, rt, value)]


def exe(pc, to, words, sp=0):
    text = struct.pack('<%dI' % len(words), *words)
    text += bytes(-len(text) % 2048)
    head = bytearray(2048)
    head[:8] = b'PS-X EXE'
    struct.pack_into('<4I', head, 0x10, pc, 0, to, len(text))
    struct.pack_into('<2I', head, 0x30, sp, 0)
    return bytes(head) + text


def real(to):
    """The program inside: gp, then the CD chip."""
    code = address(GP, to + 0x4000) + address(T0, 0x1f801800) + [i(36, T0, T1, 0), 0, jr(RA), 0]
    return code + [0xbf801800, 0xbf801801, 0xbf801802, 0xbf801803] + [0x12340000 + k for k in range(1000)]


def packed(at, inside, to, key=0xffff):
    """Every word is stored with some of its lower bits inverted; the loop, FlushCache, the jump."""
    code = address(T0, at + 0x100) + address(T1, to) + address(T2, to + 4 * len(inside))
    code += [lw(T3, 0, T0), addiu(T0, T0, 4), xori(T3, T3, key), sw(T3, 0, T1), addiu(T1, T1, 4), bne(T1, T2, -6), 0]
    code += [addiu(T2, 0, 0xa0), T2 << 21 | RA << 11 | 9, addiu(T1, 0, 0x44)]      # jalr, table A, call 44h
    code += address(T0, to) + [jr(T0), 0]
    assert len(code) <= 64
    return code + [0] * (64 - len(code)) + [w ^ key for w in inside]


def lzo(b, first=9):
    """LZO1X, not packed well, but with every kind of match. The first `first` bytes are as they are."""
    out, k, lit, where = bytearray([17 + first]) + b[:first], first, 0, {}
    state = 4                                       # as in psx_unpack.lzo1x

    def longer(v, most): return b'' if v <= most else bytes((v - most - 1) // 255) + bytes([(v - most - 1) % 255 + 1])
    low, seen = None, 0                             # low: where the last match has the count of the up to 3 bytes behind it
    while k < len(b):
        for seen in range(seen, k):
            where.setdefault(b[seen:seen + 3], []).append(seen)
        best, places = (0, 0), where.get(b[k:k + 3], [])
        for q in {*places[-3:], *places[:1]}:
            n = 3
            while k + n < len(b) and b[q + n] == b[k + n]:
                n += 1
            far = k - q > 16384
            best = max(best, (n + 400 * far, k - q))        # rather one from far away
        n, back = best[0] - 400 * (best[1] > 16384), best[1]
        if n < 3:
            lit, k = lit + 1, k + 1
            if k < len(b):
                continue
            n = 0
        if lit:                                     # the bytes before the match
            if low is None:
                out[0] += lit                       # no more than 238 altogether
            elif lit < 4:
                out[low] |= lit
                state = lit
            else:
                out += bytes([lit - 3 if lit <= 18 else 0]) + longer(lit - 3, 15)
                state = 4
            out += b[k - lit:k]
        lit = 0
        if not n:
            break
        if n == 3 and state == 4 and 2049 <= back <= 3072:
            out += bytes([(back - 2049 & 3) << 2, back - 2049 >> 2])
            low = len(out) - 2
        elif n <= 8 and back <= 2048:
            out += bytes([(n - 1) << 5 | (back - 1 & 7) << 2, back - 1 >> 3])
            low = len(out) - 2
        elif back <= 16384:
            out += bytes([32 | (n - 2 if n <= 33 else 0)]) + longer(n - 2, 31) + struct.pack('<H', back - 1 << 2)
            low = len(out) - 2
        else:
            out += bytes([16 | (back - 16384 >> 14) << 3 | (n - 2 if n <= 9 else 0)]) + longer(n - 2, 7) + struct.pack('<H', (back - 16384 & 0x3fff) << 2)
            low = len(out) - 2
        k, state = k + n, 0
    return bytes(out) + bytes([17, 0, 0])


def in_pieces(b):
    out = b''
    for k in range(0, len(b), 0x8000):
        p = lzo(b[k:k + 0x8000])
        out += struct.pack('<2I', len(b[k:k + 0x8000]), len(p)) + p
    return out + bytes(4)


def test_pieces(d, plain):
    chance = random.Random(3)
    b = b''.join(chance.choice([bytes(chance.randrange(1, 900)), chance.randbytes(chance.randrange(1, 60)), b'one of those words', b'abc']) for _ in range(900))[:0xbfff]
    for data in b, b[:0x8000], b[:300], plain:
        p = lzo(data)
        assert pu.lzo1x(b'..' + p + b'..', 2, len(data)) == (data, 2 + len(p))
        assert pu.lzo1x(p, 0, len(data) - 1) is None and pu.lzo1x(p[:-1], 0, len(data)) is None
        assert pu.pieces(in_pieces(data), 0) == (data, len(in_pieces(data))) and pu.pieces(in_pieces(data)[:-4], 0) is None
    program = lambda k: exe(0x80030000, 0x80030000, real(0x80030000) + [k] * 9000)
    stored = lambda e: in_pieces(e[:2048]) + in_pieces(e[2048:])
    assert pu.packed_program(stored(program(1)) + b'more') == program(1)
    assert pu.packed_program(stored(program(1))[:-9]) is None and pu.packed_program(stored(plain[:2048] + plain[2048:3000])) is None
    # in an image: two in a file, the second one's first bytes over the end of a sector, and one without the CD chip
    loader = exe(0x80010000, 0x80010000, [jr(RA), 0, 0x240a00a0, 0x01400008, 0x24090043, 0])
    one, two, other = (stored(e) for e in (program(1), program(2), exe(0x80030000, 0x80030000, [jr(RA), 0] * 40)))
    archive = one + b'\xee' * (-(len(one) + 12) % 2048) + two + other
    for start in loader, exe(0x80010000, 0x80010000, [jr(RA), 0]):
        disc = bytearray(60 * 2048)
        disc[20 * 2048:20 * 2048 + len(start)] = start
        disc[30 * 2048:30 * 2048 + len(archive)] = archive
        (d / 'packed.bin').write_bytes(disc)
        (d / 'packed.cue').write_text('FILE "packed.bin" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n')
        md.pack(d / 'packed.cue', d / 'packed.mmcd')
        with open(d / 'packed.mmcd', 'rb') as f:
            blob = md.get_blob(f, 'EEXE')
        if start != loader:
            assert blob is None                     # nothing on the disc could start them
            continue
        for k, e in enumerate((program(1), program(2))):
            _, lba, size, key = struct.unpack_from('<4I', blob, 1024 + 16 * k)
            at = 2048 + 2048 * (lba - md.SHOWN_AT)
            assert blob[at:at + size] == e and key == md.psx_boot.image_sum(e[0x10:0x20] + e[2048:])
        assert blob[1024 + 32:2048] == bytes(1024 - 32)


def test_bpe():
    # A wrapper with its own CD library and a reduced header. The first
    # block is literal, the second expands symbol 0 into two copies of 1.
    to = 0x80010000
    plain = exe(to, to, real(to))[:4096] + bytes([1]) * 2048
    raw = struct.pack('<I', 2048) + b'\xff\x80\xfe' + plain[2048:4096] + b'\0'
    pair = struct.pack('<I', 2048) + b'\x00\x01\x01\xff\x81\xfd' + bytes(1024)
    pair += bytes(-len(pair) % 4)
    def wrap(packed):
        body = plain[:512] + struct.pack('<I', 4096) + b'BPE\x1a' + packed
        body = body.ljust(6144, b'\0') + struct.pack('<4I', *range(0x1f801800, 0x1f801804))
        return exe(0x80101800, 0x80100000, struct.unpack('<%dI' % (len(body) // 4), body))

    outer = wrap(raw + pair + bytes(4))
    assert pu.cd_words(outer) and pu.unpack(outer) == plain
    assert pu.bpe_program(outer[:-1]) is None
    assert pu.bpe_program(wrap(raw + bytes(4))) is None
    assert pu.bpe_program(wrap(raw + pair + struct.pack('<I', 1))) is None
    assert pu.bpe_program(wrap(raw + struct.pack('<I', 2048) + b'\x01\x01\x01\x00\x00\xff\x82\xfc')) is None
    assert pu.bpe_program(wrap(raw + struct.pack('<I', 2049))) is None
    # The sector after the loader looks like a standalone EXE. PEXE must
    # list only the outer file, with the restored program under that same LBA.
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / 'test.bin').write_bytes(bytes(20 * 2048) + outer + bytes(10 * 2048))
        (d / 'test.cue').write_text('FILE "test.bin" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n')
        md.pack(d / 'test.cue', d / 'test.mmcd')
        with (d / 'test.mmcd').open('r+b') as f:
            assert md.get_blob(f, 'PEXE') == struct.pack('<3I', 1, 20, len(outer))
            assert md.get_blob(f, 'UEXE')[2048:] == plain
            assert md.put_programs(f) == [(20, len(outer), len(plain))]


def main():
    test_bpe()
    inside = real(0x80020000)
    plain = exe(0x80020000, 0x80020000, inside)
    assert pu.cd_words(plain) and pu.unpack(plain) is None
    once = exe(0x80010000, 0x80010000, packed(0x80010000, inside, 0x80020000), 0x801ff000)
    assert not pu.cd_words(once)
    got = pu.unpack(once)
    pc, gp, to, size = struct.unpack_from('<4I', got, 0x10)
    assert (pc, to, size) == (0x80020000, 0x80020000, 4096) and struct.unpack_from('<I', got, 0x30)[0] == 0x801ff000
    assert got[2048:] == plain[2048:]
    # packed twice, the second stage over the first one's program
    twice = exe(0x80100000, 0x80100000, packed(0x80100000, packed(0x80010000, inside, 0x80020000), 0x80010000, 0x5555))
    assert pu.unpack(twice)[2048:] == plain[2048:]
    # Exec, twice: a player that returns, then the program
    other = real(0x80040000)
    code, data = [], []
    for k, (to, words) in enumerate(((0x80040000, other), (0x80020000, inside))):
        head = 0x80010200 + 64 * k
        code += address(T0, 0x80010400 + 0x1800 * k) + address(T1, to) + address(T2, to + 4 * len(words))
        code += [lw(T3, 0, T0), addiu(T0, T0, 4), xori(T3, T3, 0xffff), sw(T3, 0, T1), addiu(T1, T1, 4), bne(T1, T2, -6), 0]
        code += address(4, head) + [addiu(5, 0, 1), addiu(6, 0, 0), addiu(T2, 0, 0xa0), T2 << 21 | RA << 11 | 9, addiu(T1, 0, 0x43)]
        data += [to, 0, to, 4 * len(words), 0, 0, 0, 0, 0x801ff000, 0] + [0] * 6
    code += [0x1000ffff, 0]
    code += [0] * (128 - len(code)) + data
    code += [0] * (256 - len(code)) + [w ^ 0xffff for w in other]
    code += [0] * (256 + 0x600 - len(code)) + [w ^ 0xffff for w in inside]
    found = pu.programs(exe(0x80010000, 0x80010000, code), 1_000_000)
    assert [struct.unpack_from('<I', p, 0x10)[0] for p in found] == [0x80040000, 0x80020000]
    assert found[1][2048:] == plain[2048:]
    # no program inside: one that waits for ever, one with nothing of the CD chip, one that is not whole
    assert pu.unpack(exe(0x80010000, 0x80010000, [0x1000ffff, 0]), 10000) is None
    assert pu.unpack(exe(0x80010000, 0x80010000, packed(0x80010000, [jr(RA), 0] * 40, 0x80020000))) is None
    assert pu.unpack(once[:4096]) is None and pu.unpack(b'PS-X EXE') is None and pu.unpack(bytes(4096)) is None

    # a branch in the delay slot of a branch: if both are taken, one instruction at the first one's target, then on at the second one's
    for first, second, want in (0, 0, 1), (0, 1, 15), (1, 0, 12), (1, 1, 18):
        code = [addiu(2, 0, 0), addiu(T0, 0, first), addiu(T1, 0, second - 1), bne(T0, 0, 5), i(1, T1, 1, 3)]
        code += [addiu(2, 2, 1), bne(RA, 0, 4), 0, addiu(2, 2, 2), addiu(2, 2, 4), addiu(2, 2, 8), jr(RA), 0]
        m = pu.Machine(exe(0x80010000, 0x80010000, code))
        m.run(1000)
        assert m.r[2] == want

    # in an image: a plain program at sector 20, packed ones at 30 and 50, one without usable addresses at 70
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        disc = bytearray(80 * 2048)
        for lba, program in (20, plain), (30, once), (50, twice), (70, b'PS-X EXE'):
            disc[lba * 2048:lba * 2048 + len(program)] = program
        for size, kind, before in (2048, 'MODE1/2048', 0), (2352, 'MODE2/2352', 24):
            raw = b''.join(bytes(before) + disc[k:k + 2048] + bytes(size - before - 2048) for k in range(0, len(disc), 2048))
            (d / 'game.bin').write_bytes(raw)
            (d / 'game.cue').write_text('FILE "game.bin" BINARY\n  TRACK 01 %s\n    INDEX 01 00:00:00\n' % kind)
            md.pack(d / 'game.cue', d / 'game.mmcd')
            with open(d / 'game.mmcd', 'r+b') as f:
                blob = md.get_blob(f, 'UEXE')
                assert struct.unpack_from('<9I', blob) == (2, 30, 2048, 6144, md.crc32(got), 50, 8192, 6144, md.crc32(blob[8192:]))
                assert blob[2048:8192] == got and blob[8192 + 2048:] == plain[2048:]
                gen = md.read_directory(f)[0]
                assert [p[2] for p in md.put_programs(f)] == [0, 6144, 6144, 0] and md.read_directory(f)[0] == gen
            assert md.main(['verify', str(d / 'game.mmcd')]) == 0
        test_pieces(d, plain)
    print('psx_unpack tests passed')


if __name__ == '__main__':
    main()
