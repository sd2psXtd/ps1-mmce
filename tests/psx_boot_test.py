#!/usr/bin/env python3
"""Host test for tools/psx_boot.py, tools/psx_raw.py and the blob REXE, with small discs made here."""
import pathlib
import struct
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / 'tools'), str(HERE)]
import mmce_disc as md  # noqa: E402
import psx_boot as pb  # noqa: E402
import psx_raw as pr  # noqa: E402
import psx_unpack as pu  # noqa: E402
from psx_unpack_test import RA, SP, T0, T1, T2, T3, addiu, address, bne, exe, jr, lui, lw, real, sw, xori  # noqa: E402

S0 = 16
LOADER, DATA = 0x80010000, 30       # the boot program; LBA of the archive it reads


def lbu(rt, at, rs): return 36 << 26 | rs << 21 | rt << 16 | at
def sb(rt, at, rs): return 40 << 26 | rs << 21 | rt << 16 | at
def andi(rt, rs, value): return 12 << 26 | rs << 21 | rt << 16 | value
def jalr(rs): return rs << 21 | RA << 11 | 9
def bios(table, f): return [addiu(T2, 0, table), jalr(T2), addiu(T1, 0, f)]


def out(index, register, value):
    return [addiu(T0, 0, index), sb(T0, 0, S0), addiu(T0, 0, value), sb(T0, register, S0)]


def wait(kind):
    """Until the drive has said this, and the answer that it was heard."""
    return [addiu(T0, 0, 1), sb(T0, 0, S0), lbu(T1, 3, S0), addiu(T2, 0, kind), andi(T1, T1, 7), bne(T1, T2, -4), 0] + out(1, 3, 7)


def read(lba, to, sectors):
    """The sectors by the drive's registers and DMA."""
    m = lba + 150
    code = lui(S0, 0x1f80), addiu(S0, S0, 0x1800)
    code = [*code, *out(0, 2, 0x80), *out(0, 1, 0x0e), *wait(3)]
    for v in m // 4500, m // 75 % 60, m % 75: code += out(0, 2, pb.bcd(v))
    code += out(0, 1, 2) + wait(3) + out(0, 1, 6) + wait(3)
    loop = wait(1) + out(0, 3, 0x80) + address(T1, 0x1f8010b0) + [sw(9 + 8, 0, T1)] + address(T0, 0x10200) + [sw(T0, 4, T1)]
    loop += address(T0, 0x11000000) + [sw(T0, 8, T1), lw(T0, 8, T1), lui(T2, 0x100), T0 << 21 | T2 << 16 | T0 << 11 | 36, bne(T0, 0, -4), 0]
    loop += out(0, 3, 0) + [addiu(17, 17, 2048), addiu(18, 18, -1)]
    code += address(17, to) + address(18, sectors) + loop + [bne(18, 0, -len(loop) - 1), 0]
    return code + out(0, 1, 9) + wait(3) + wait(2)


def loader(*parts, start=()):
    """A boot program: the parts, then start."""
    code = [w for p in parts for w in p] + list(start) + bios(0xa0, 0x3a) + [0]      # and _exit
    return exe(LOADER, LOADER, code, 0x801ffff0)


def call(to): return address(T3, to) + [jalr(T3), 0]


def decode(at, to, size):
    """Every word at `at` is stored inverted."""
    return address(T0, at) + address(T1, to) + address(T2, to + size) + [
        lw(T3, 0, T0), addiu(T0, T0, 4), xori(T3, T3, 0xffff), sw(T3, 0, T1), addiu(T1, T1, 4), bne(T1, T2, -6), 0] + bios(0xa0, 0x44)


def disc(files, size=2352):
    """An ISO 9660 disc: SYSTEM.CNF, BOOT.EXE at LBA 22 and the files {name: (LBA, bytes)}."""
    files = {'SYSTEM.CNF': (20, b'BOOT = cdrom:\\BOOT.EXE;1\r\n'), **files}
    end = max(lba + (len(data) + 2047) // 2048 for lba, data in files.values()) + 2
    d = bytearray(end * 2048)
    d[16 * 2048:16 * 2048 + 6] = b'\1CD001'
    d[16 * 2048 + 156:16 * 2048 + 190] = struct.pack('<BBI4xI4x7xB6xBx', 34, 0, 18, 2048, 2, 1)
    at = 18 * 2048
    for name, (lba, data) in files.items():
        name = name.encode() + b';1'
        n = 33 + len(name) + 1 & ~1
        struct.pack_into('<BBI4xI', d, at, n, 0, lba, len(data))
        d[at + 32] = len(name)
        d[at + 33:at + 33 + len(name)] = name
        d[lba * 2048:lba * 2048 + len(data)] = data
        at += n
    if size == 2048: return bytes(d), 'MODE1/2048'
    sync = b'\0' + b'\xff' * 10 + b'\0' + bytes(3) + b'\2' + bytes(8)
    return b''.join(sync + d[k:k + 2048] + bytes(280) for k in range(0, len(d), 2048)), 'MODE2/2352'


def blobs(d, files, size=2352):
    """(REXE as a list, UEXE or None, the list of the programs) of an image of this disc"""
    raw, kind = disc(files, size)
    (d / 'game.bin').write_bytes(raw)
    (d / 'game.cue').write_text('FILE "game.bin" BINARY\n  TRACK 01 %s\n    INDEX 01 00:00:00\n' % kind)
    md.pack(d / 'game.cue', d / 'game.mmcd')
    with open(d / 'game.mmcd', 'r+b') as f:
        rexe, uexe, gen = md.get_blob(f, 'REXE'), md.get_blob(f, 'UEXE'), md.read_directory(f)[0]
        found = md.put_programs(f)
        assert md.read_directory(f)[0] == gen       # the same again: nothing is written
    n = struct.unpack_from('<I', rexe)[0] if rexe else 0
    return [struct.unpack_from('<4I', rexe, 4 + 16 * k) for k in range(n)], uexe, found


def words(w): return struct.pack('<%dI' % len(w), *w)


def library(to):
    """Functions that call one another, and the table with the addresses of the CD chip's registers that one of them uses."""
    sizes, starts, code = [24 + k * k % 41 for k in range(40)], [], []
    for n in sizes: starts.append(sum(sizes[:len(starts)]))
    table = to + 4 * sum(sizes)
    for k, n in enumerate(sizes):
        code += [0x27bdffe0, 0x0c000000 | (to & 0xfffffff) + 4 * starts[k * 7 % 40] >> 2] + [0] + ([lui(2, table + 0x8000 >> 16), addiu(2, 2, table & 0xffff)] if k == 5 else [0, 0]) + \
            [0x34020000 | k] * (n - 8) + [0x27bd0020, jr(RA), 0]
    data = words(code + [0x1f801800, 0x1f801801, 0x1f801802, 0x1f801803])
    return data + bytes(-len(data) % 2048)


def main():
    to = 0x80040000
    big = real(to) + [0x55550000 + k for k in range(pb.BIG // 4)]
    text = words(big)
    text += bytes(-len(text) % 2048)
    sectors = len(text) // 2048
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        # the program as it is, in the middle of an archive
        archive = bytes(4096) + text + b'\x77' * 2048
        boot = loader(read(DATA + 2, to, sectors), start=call(to))
        for size in 2352, 2048:
            rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.DAT': (DATA, archive)}, size)
            assert rexe == [(DATA + 2, len(text), to, to)] and uexe is None
        # a file of its own: its size is that of the file
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.BIN': (DATA + 2, words(big))})
        assert rexe == [(DATA + 2, 4 * len(big), to, to)] and uexe is None
        # packed: in UEXE, in the place of the boot program
        packed = words([w ^ 0xffff for w in big])
        boot = loader(read(DATA, 0x80100000, sectors), decode(0x80100000, to, len(packed)), start=call(to))
        start = boot
        rexe, uexe, found = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.DAT': (DATA, packed)})
        lba, at, n, crc = struct.unpack_from('<4I', uexe, 4)
        assert not rexe and uexe[:4] == b'\1\0\0\0' and lba == 22 and found == [(22, len(boot), n)]
        inside = uexe[at:at + n]
        assert crc == md.crc32(inside) and struct.unpack_from('<I', inside, 0x10)[0] == to
        first = struct.unpack_from('<I', inside, 0x18)[0]
        assert inside[2048 + to - first:][:len(packed)] == words(big)
        # it starts another packed one after that, or none that is big enough for a game: nothing is listed
        other = words([w ^ 0xffff for w in real(to + 64) + [0x66660000 + k for k in range(pb.BIG // 4)]])
        boot = loader(read(DATA, 0x80100000, sectors), decode(0x80100000, to, len(packed)), call(to),
                      read(DATA + sectors, 0x80100000, sectors), decode(0x80100000, to, len(other)), start=call(to))
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.DAT': (DATA, packed.ljust(len(text), b'\0') + other)})
        assert not rexe and uexe is None
        boot = loader(read(DATA, 0x80100000, 2), decode(0x80100000, to, 4096), start=call(to))
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.DAT': (DATA, packed)})
        assert not rexe and uexe is None
        # a boot program with a CD library of its own, and one of a disc with other programs, are no loaders
        for files in ({'BOOT.EXE': (22, exe(to, to, real(to)))},
                      {'BOOT.EXE': (22, start), 'GAME.DAT': (DATA, packed), 'OTHER.EXE': (DATA + sectors, exe(to, to, real(to)))}):
            rexe, uexe, _ = blobs(d, files)
            assert not rexe and uexe is None
        # an archive with pieces of a game, one with a CD library: that piece alone, without an entry
        piece = library(0x80100000)
        archive = bytes(range(256)) * 24 + piece + b'\x55' * pr.GAP + library(0x80120000)[:4096]
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, start), 'OTHER.EXE': (DATA, exe(to, to, real(to))), 'GAME.DAT': (DATA + sectors, archive)})
        assert rexe == [(DATA + sectors + 3, len(piece), 0x80100000, 0)] and uexe is None
        # the program behind the boot program uses the boot program's CD library: it is no program of its own
        behind = LOADER + 0x800
        part = words([jr(RA), 0] + [0x55550000 + k for k in range(pb.BIG // 4)])
        code = read(DATA, behind, -(-len(part) // 2048)), address(T0, LOADER + 0x7f0), [sw(T0, 0, T0)]
        boot = loader(*code, start=call(behind))
        assert len(boot) <= 4096
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.DAT': (DATA, part)})
        assert not rexe and uexe is None
        # a packed one that calls many functions of the boot program is a part of the same game; one with data that only looks like it is not
        parts = [read(DATA, 0x80100000, sectors), decode(0x80100000, to, len(packed))]
        end = call(to) + bios(0xa0, 0x3a) + [0]
        first = LOADER + 4 * (sum(map(len, parts)) + len(end))
        for inside, alone in ([jr(RA), 0], False), ([0x34020001, 0], True):
            boot = loader(*parts, start=end + inside * 20)
            game = words([w ^ 0xffff for w in real(to) + [0x0c000000 | (first + 8 * k & 0xfffffff) >> 2 for k in range(20)] + big[len(real(to)) + 20:]])
            assert len(game) == len(packed)
            rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot), 'GAME.DAT': (DATA, game)})
            assert not rexe and (uexe is not None) == alone
        # a loader that never finds what it wants
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, loader()), 'GAME.DAT': (DATA, packed)})
        assert not rexe and uexe is None

    # files that are programs: the load address from the calls
    code = address(2, 0x80030000) + address(3, 0x80030100) + [0xac400000, 0x24420004]
    code[1] = 0x24420000; code[3] = 0x24630100
    sizes, starts, calls = [8 + k * k % 41 for k in range(40)], [], []
    for n in sizes: starts.append(len(code) + sum(sizes[:len(starts)]))
    for k, n in enumerate(sizes):
        calls += [0x27bdffe0, 0x0c000000 | 0x20000 + 4 * starts[k * 7 % 40] >> 2] + [0] + [0x34020000 | k] * (n - 6) + [0x27bd0020, jr(RA), 0]
    program = words(code + calls + [0x1f801800, 0x1f801801, 0x1f801802, 0x1f801803]).ljust(8192, b'\0')
    assert pr.program(program) == (0x80020000, 0x80020000)
    assert pr.program(b'PS-X EXE' + program[8:]) is None and pr.program(program[:4000]) is None
    assert pr.program(words(code + calls).ljust(8192, b'\0')) is None        # nothing of the CD chip
    assert pr.program(program.replace(words([0x24420004]), words([0x24420008]))) == (0x80020000, 0)
    # a program that calls one function of it, not the start-up code: that is the entry
    inside = 0x80020000 + 4 * starts[7]
    body = [0x27bdffe0, *address(2, inside), jalr(2), 0, 0x27bd0020, jr(RA), 0]
    assert pr.called(exe(0x80010000, 0x80010000, body), program, 0x80020000, 0x80020000) == inside
    assert pr.called(exe(0x80010000, 0x80010000, [0x0c000000 | (inside & 0xfffffff) >> 2, 0]), program, 0x80020000, 0x80020000) == inside
    assert pr.called(exe(0x80010000, 0x80010000, body + [0x0c008000, 0]), program, 0x80020000, 0x80020000) is None     # that, too
    assert pr.called(exe(0x80010000, 0x80010000, body + address(2, inside + 4 * (starts[8] - starts[7])) + [jalr(2)]), program, 0x80020000, 0x80020000) is None
    print('psx_boot tests passed')


if __name__ == '__main__':
    main()
