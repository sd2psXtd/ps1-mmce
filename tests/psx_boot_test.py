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


EXEC = LOADER + 0x1000              # its own BIOS stub, and what it needs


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


def started(name, to, size, twice):
    """The program from this file by the BIOS: open, read, decode, Exec; what it does after the last one: once more, or it waits."""
    exec_, names = LOADER + 0x700, LOADER + 0x710
    once = address(4, names + name * 16) + address(5, 1) + bios(0xa0, 0) + [0, addiu(4, 2, 0)] + address(5, 0x80100000) + address(6, size) + bios(0xa0, 2) + [0]
    once += decode(0x80100000, to - 2048, size) + [0] + address(4, to - 2048 + 0x10) + address(5, 0) + [addiu(6, 0, 0), 0x0c000000 | (exec_ & 0xfffffff) >> 2, 0]
    return once * (1 + twice)


def taken(lba, to, size, most):
    """The program from these sectors by the drive's registers, and the same; `most` bytes are decoded."""
    code = read(lba, 0x80100000, -(-size // 2048)) + decode(0x80100000, to - 2048, most) + [0]
    return code + address(4, to - 2048 + 0x10) + address(5, 0) + [addiu(6, 0, 0), 0x0c000000 | (EXEC & 0xfffffff) >> 2, 0]


def sought(row, to, size):
    """The program from the place in the file A.PAK that this row of the loader's table names, by the BIOS."""
    code = address(4, EXEC + 0x10) + address(5, 1) + bios(0xa0, 0) + [0, addiu(17, 2, 0), addiu(4, 2, 0)] + address(T0, EXEC + 0x20 + 8 * row)
    code += [lw(5, 0, T0), addiu(6, 0, 0)] + bios(0xa0, 1) + [0, addiu(4, 17, 0)] + address(5, 0x80100000) + address(6, size) + bios(0xa0, 2) + [0]
    code += decode(0x80100000, to - 2048, size) + [0]
    return code + address(4, to - 2048 + 0x10) + address(5, 0) + [addiu(6, 0, 0), 0x0c000000 | (EXEC & 0xfffffff) >> 2, 0]


def handed(d):
    """The blob EEXE of that image: [(key, program)]"""
    with open(d / 'game.mmcd', 'rb') as f:
        blob = md.get_blob(f, 'EEXE')
        if blob is None or not any(blob): return []
        magic, runs, data, crc, first, count, index = struct.unpack_from('<4sIIIIHH', blob)
        assert (magic, runs, data, index) == (b'OVL1', 1, 2048, 0) and crc == md.crc32(blob[:12] + bytes(4) + blob[16:24])
        assert first + count <= md.read_header(f)['sector_count'] and len(blob) == 2048 * (1 + count)
        table = [r for r in struct.iter_unpack('<4I', blob[1024:2048]) if r[2]]
        return [(key, blob[2048 * (1 + lba - first):][:n]) for _, lba, n, key in table]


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
        # one that hands them to the BIOS's Exec: all of them, those that it starts only after a button was pressed, too, by what
        # they are in memory; and sectors in which nothing is
        def inverted(exe): return words([w ^ 0xffff for w in struct.unpack('<%dI' % (len(exe) // 4), exe)])
        one, two = (exe(to, to, real(to) + [k] * 600) for k in (1, 2))
        code = started(0, to, len(one), True) + bios(0xa0, 0x3a) + [0]
        boot = lambda *more: exe(LOADER, LOADER, code + [0] * (0x1c0 - len(code)) + [0x240a00a0, 0x01400008, 0x24090043, 0] +
                                 list(struct.unpack('<8I', b''.join((b'cdrom:%s;1' % n).ljust(16, b'\0') for n in (b'A.PAK', *more, b'')[:2]))), 0x801ffff0)
        files = {'A.PAK': (DATA, inverted(one)), 'B.PAK': (DATA + 8, inverted(two)), 'C.PAK': (DATA + 16, inverted(two)[:-4] + b'\1\0\0\0')}
        rexe, uexe, found = blobs(d, {'BOOT.EXE': (22, boot(b'B.PAK')), **files})
        def same(programs):                              # what they are in memory, and the name of each
            got = handed(d)
            return len(got) == len(programs) and all(sum_ == pb.image_sum(p[0x10:0x20] + p[2048:]) and x[0x10:] == p[0x10:] for (sum_, x), p in zip(got, programs))
        assert not rexe and uexe is None and same((one, two))
        # only one, and too small for a game (main)
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot()), **files})
        assert not rexe and uexe is None and same((one,))
        # an archive with more than it starts by itself: by its table, forwards and backwards, and by the sectors if there is none and
        # a longer one than the first shows that this works
        three, four = exe(to, to, real(to) + [3] * 600), exe(to, to, real(to) + [4] * 3000)
        def loader_of(code, table=()):
            code = code + bios(0xa0, 0x3a) + [0]
            assert len(code) <= (EXEC - LOADER) // 4
            return exe(LOADER, LOADER, code + [0] * ((EXEC - LOADER) // 4 - len(code)) + [0x240a00a0, 0x01400008, 0x24090043, 0] +
                       list(struct.unpack('<4I', b'cdrom:A.PAK;1'.ljust(16, b'\0'))) + list(table), 0x801ffff0)
        n = len(one) // 2048
        places = 0, n, 2 * n, 3 * n
        archive = b''.join(inverted(x) for x in (one, two, three, four))
        for way in 1, -1:
            table = [v for k in places[::way] for v in (2048 * k, 7)]
            first, second = (0, 1) if way == 1 else (3, 2)
            rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, loader_of(sought(first, to, len(one)) + sought(second, to, len(one)), table)), 'A.PAK': (DATA, archive[:3 * len(one)] + bytes(len(four)))})
            assert not rexe and uexe is None and same((one, two, three))
        for second, more in (four, True), (two, False):
            code = taken(DATA, to, len(one), len(four)) + taken(DATA + (3 * n if more else n), to, len(second), len(four))
            blobs(d, {'BOOT.EXE': (22, loader_of(code)), 'A.PAK': (DATA, archive)})
            assert same((one, four, two, three) if more else (one, two))
        # the second one only when cross is pressed: from the BIOS's buffer (and it is no other *.PAK)
        pad = LOADER + 0x780
        code = started(0, to, len(one), False) + address(4, pad) + [addiu(5, 0, 34), addiu(6, 4, 34), addiu(7, 0, 34)] + bios(0xb0, 0x12) + [0] + bios(0xb0, 0x13) + [0]
        code += address(T0, pad) + [lbu(T1, 3, T0), 0, andi(T1, T1, 0x40), bne(T1, 0, -4), 0] + started(1, to, len(two), False) + bios(0xa0, 0x3a) + [0]
        assert len(code) <= 0x1c0
        rexe, uexe, _ = blobs(d, {'BOOT.EXE': (22, boot(b'B.BIN')), 'A.PAK': files['A.PAK'], 'B.BIN': files['B.PAK']})
        assert not rexe and uexe is None and same((one, two))
        console = pb.Console(loader(), lambda lba: None)
        # and what a controller says on the wire: only if it is asked, in port 1, and only while it is selected
        def ask(control, *data):
            got = []
            console.set_register(0x1f801048, 0, 0xffff0000); console.set_register(0x1f801048, control << 16, 0xffff0000)
            for v in data:
                console.istat = 0
                console.set_register(0x1f801040, v, 0xff)
                assert console.register(0x1f801044) & 2
                got.append(console.register(0x1f801040) & 0xff)
                console.steps += 400; console.tick()
                got.append(console.istat >> 7 & 1)
            return got
        console.frame = 50                              # nothing is pressed
        assert ask(3, 1) == [0xff, 0] if not console.plugged else False
        console.plugged = True
        assert ask(3, 1, 0x42, 0, 0, 0, 0) == [0xff, 1, 0x41, 1, 0x5a, 1, 0xff, 1, 0xff, 0, 0xff, 0]
        console.frame = 90 * pb.BUTTONS.index(8)
        assert ask(3, 1, 0x42, 0, 0, 0)[6:] == [0xf7, 1, 0xff, 0]
        assert ask(0x2003, 1) == ask(3, 0x81) == ask(0, 1) == [0xff, 0] and ask(3, 1, 0x43, 0) == [0xff, 1, 0xff, 0, 0xff, 0]
        # root counter 1 goes on over many pictures, from what was written to it, or begins again with each if it is told to
        console.frame, console.steps, console.vblank = 0, 0, pb.FRAME
        console.set_register(0x1f801114, 0, 0xffff)
        console.frame = 2
        assert console.register(0x1f801110) == 526
        console.set_register(0x1f801110, 5, 0xffff)
        assert console.register(0x1f801110) == 5
        console.set_register(0x1f801114, 3, 0xffff)
        console.frame = 3
        assert console.register(0x1f801110) == 0
        # what is read from the screen is black, and only that
        console.put(0x80000, b'\x11' * 32)
        console.set_register(0x1f8010a0, 0x80080008, pb.M); console.set_register(0x1f8010a4, 0x20002, pb.M)
        console.set_register(0x1f8010a8, 0x01000201, pb.M)
        assert console.mem[0x80000:0x80020] == b'\x11' * 32
        console.set_register(0x1f8010a8, 0x01000200, pb.M)
        assert console.mem[0x80000:0x80020] == b'\x11' * 8 + bytes(16) + b'\x11' * 8
        # the BIOS's memory: the size in front of a block, what is free is used again, and with its neighbours; none is left
        def bios_call(f, *a):
            console.r[4:4 + len(a)] = a
            return console.function(0xa0, f, console.r[4:8])
        heap = 0x80100000
        assert bios_call(0x33, 16) == 0                 # no InitHeap yet
        bios_call(0x39, heap, 0x100)
        blocks = [bios_call(0x33, n) for n in (0x1d, 0x20, 0x20)]
        assert blocks == [heap + 4, heap + 0x28, heap + 0x4c] and console.load(heap, 4) == 0x20
        assert bios_call(0x33, 0x100) == 0
        bios_call(0x34, blocks[0]); bios_call(0x34, blocks[1])
        assert bios_call(0x33, 0x44) == heap + 4 and bios_call(0x33, 0x90) == heap + 0x70 and bios_call(0x33, 1) == 0
        bios_call(0x34, 0)
        # a sector that is late does not come before the program has fetched the last one
        drive = pb.Console(loader(), lambda lba: bytes(15) + b'\2' + bytes(8) + bytes([lba]) * 2328)
        drive.reading, drive.steps = 10, 10
        drive.tick()
        drive.steps = 10 + 2 * pb.SECTOR
        drive.cd_store(0, 1); drive.cd_store(3, 7); drive.cd_store(0, 0)
        drive.tick()
        drive.cd_store(3, 0x80)
        assert drive.fifo_from[0] == 0 and drive.flag == 0
        drive.steps += pb.SECTOR // 2
        drive.tick()
        assert drive.buffer[0] == 1 and drive.flag == 1
        # an interrupt that does not end: only someone who wants to know is told
        for inside in 0, None:
            waits = pb.Console(loader(), lambda lba: None)
            waits.inside, waits.depth, waits.heard = inside, 1, 1 << 30
            try:
                for k in range(2 * pb.STUCK): waits.steps = waits.vblank; waits.interrupts = lambda bits: None; waits.tick()
            except pb.Stop: assert inside == 0
            assert waits.stuck == (inside == 0)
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
