#!/usr/bin/env python3
"""Host test for tools/psx_unpack.py and the blob UEXE, with small programs made here."""
import pathlib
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


def main():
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
    print('psx_unpack tests passed')


if __name__ == '__main__':
    main()
