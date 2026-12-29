#!/usr/bin/env python3
"""Host test for tools/mmce_disc.py (doc/ps1-mmce-image.md)."""
import hashlib
import pathlib
import struct
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'tools'))
import mmce_disc as md  # noqa: E402


def sector(lba, tag):
    return bytes(((lba * 7 + i + tag) & 0xff) for i in range(2352))


def mode2(user):
    s = bytearray(2352)
    s[24:24 + len(user)] = user
    return bytes(s)


def iso_sectors():
    """LBA 16 PVD, 18 root directory with SYSTEM.CNF, 20 its text."""
    out = {}
    pvd = bytearray(2048)
    pvd[0:6] = b'\x01CD001'
    root = bytearray(34)
    root[0] = 34
    struct.pack_into('<I', root, 2, 18)
    struct.pack_into('<I', root, 10, 2048)
    root[25] = 2
    root[32] = 1
    pvd[156:190] = root
    out[16] = mode2(pvd)
    d = bytearray(2048)
    name = b'SYSTEM.CNF;1'
    rec = bytearray(33 + len(name) + 1)
    rec[0] = len(rec)
    text = b'BOOT = cdrom:\\SLUS_123.45;1\r\nTCB = 4\r\n'
    struct.pack_into('<I', rec, 2, 20)
    struct.pack_into('<I', rec, 10, len(text))
    rec[32] = len(name)
    rec[33:33 + len(name)] = name
    d[0:len(rec)] = rec
    out[18] = mode2(d)
    out[20] = mode2(text)
    # a program no directory names (LBA 25, 1 sector of text) and a header with an impossible address (LBA 28)
    out[25] = mode2(program(0x80010000, 2048))
    out[28] = mode2(program(0x00000400, 2048))
    return out


def program(at, size):
    return b'PS-X EXE' + bytes(8) + struct.pack('<IIII', at, 0, at, size) + bytes(2016)


def main():
    root = pathlib.Path(tempfile.mkdtemp(prefix='mmcd-'))
    iso = iso_sectors()
    # Track 1 data (40 sectors), track 2 audio in the same file with INDEX 00
    # at 30 and INDEX 01 at 32; track 3 in its own file with a 3-sector PREGAP.
    a = b''.join(iso.get(s, sector(s, 0)) for s in range(40))
    b = b''.join(sector(s, 0x40) for s in range(10))
    (root / 'Game (Track 1).bin').write_bytes(a)
    (root / 'Game (Track 3).bin').write_bytes(b)
    cue = ('FILE "Game (Track 1).bin" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n'
           '  TRACK 02 AUDIO\r\n    FLAGS DCP\r\n    INDEX 00 00:00:30\r\n    INDEX 01 00:00:32\r\n'
           'FILE "Game (Track 3).bin" BINARY\r\n  TRACK 03 AUDIO\r\n    PREGAP 00:00:03\r\n'
           '    INDEX 01 00:00:00\r\n')
    (root / 'game.cue').write_text(cue, newline='')
    sbi = bytearray(b'SBI\0')
    for lba in (21, 17):   # unsorted on purpose
        m = lba + 150
        bcd = bytes(((v // 10) << 4) | (v % 10) for v in (m // 4500, m // 75 % 60, m % 75))
        sbi += bcd + b'\x01' + bytes([0x41, 1, 1, 0, 0, 0x17, 0, 0, 2, lba])
    (root / 'game.sbi').write_bytes(bytes(sbi))

    img = md.pack(root / 'game.cue', root / 'game.mmcd')
    h, gen, blobs = md.verify(img)
    assert h['sector_size'] == 2352 and h['sector_count'] == 53, h
    t = h['tracks']
    assert [(x['number'], x['type'], x['lba0'], x['lba1']) for x in t] == [(1, 2, 0, 0), (2, 0, 30, 32), (3, 0, 40, 43)], t
    assert t[1]['control'] == 2 and t[0]['control'] == 4
    assert [(e[0], e[1][9], e[2]) for e in h['subq']] == [(17, 17, 0), (21, 21, 0)], h['subq']
    with open(img, 'rb') as f:
        def at(lba):
            f.seek(h['data_offset'] + lba * 2352)
            return f.read(2352)
        assert at(5) == sector(5, 0) and at(39) == sector(39, 0)
        assert at(40) == at(42) == bytes(2352)        # PREGAP: zeros
        assert at(43) == sector(0, 0x40) and at(52) == sector(9, 0x40)
        assert md.get_blob(f, 'GMID') == b'SLUS_123.45'
        assert md.get_blob(f, 'NAME') == b'game'
        assert md.get_blob(f, 'SBI ') == bytes(sbi)
        assert md.get_blob(f, 'PEXE') == struct.pack('<5I', 2, 25, 4096, 28, 0) and md.get_blob(f, 'UEXE') is None
    # a European game whose code keeps something in the CPU's debug registers, with and without its .sbi
    pal = root / 'pal'
    pal.mkdir()
    code = bytearray(2048)
    struct.pack_into('<4I', code, 100, 0x40821800, 0x40825800, 0, 0x40822800)
    assert md.checks_subchannel(bytes(code)) and not md.checks_subchannel(bytes(code[1:])) and not md.checks_subchannel(bytes(code[:112]))
    data = bytearray(a[:30 * 2352].replace(b'SLUS_123.45', b'SLES_123.45'))
    data[27 * 2352:28 * 2352] = mode2(bytes(code))
    (pal / 'game.bin').write_bytes(data)
    (pal / 'game.cue').write_text('FILE "game.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
    told = []
    md.pack(pal / 'game.cue', pal / 'game.mmcd', warn=told.append)
    assert len(told) == 1 and 'game.sbi' in told[0], told
    (pal / 'game.sbi').write_bytes(bytes(sbi))
    md.pack(pal / 'game.cue', pal / 'game.mmcd', warn=told.append)
    (pal / 'game.sbi').unlink()
    (pal / 'game.bin').write_bytes(data.replace(b'SLES_123.45', b'SLUS_123.45'))
    md.pack(pal / 'game.cue', pal / 'game.mmcd', warn=told.append)
    assert len(told) == 1, told
    # an image without a CUE sheet; the report of what is done; an exception ends it
    seen = []
    text = b'FILE "Game (Track 3).bin" BINARY\r\n  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n'
    alone = md.pack(root / 'Alone.cue', root / 'alone.mmcd', text, lambda done, whole: seen.append((done, whole)))
    assert seen == [(23520, 23520)] and md.verify(alone)[0]['sector_count'] == 10
    with open(alone, 'rb') as f:
        assert md.get_blob(f, 'NAME') == b'Alone' and md.get_blob(f, 'CUE ') == text

    def stop(done, whole):
        raise KeyboardInterrupt
    try:
        md.pack(root / 'Alone.cue', root / 'alone.mmcd', text, stop)
        assert False, 'not stopped'
    except KeyboardInterrupt:
        pass
    with open(img, 'r+b') as f:                       # the same list again: nothing is written
        assert md.put_programs(f) == [(25, 4096, 0), (28, 0, 0)] and md.read_directory(f)[0] == gen
        # the boot program twice, if it has its own name and the BIOS's LoadExec
        stub = struct.pack('<III', 0x240a00a0, 0x01400008, 0x24090051)
        files = {'SYSTEM.CNF': (20, 40), 'SLUS_123.45': (25, 4096)}
        found = [(25, 4096), (28, 0)]
        for text, again in ((stub + b'cdrom:\\SLUS_123.45;1', [(25, 4096)]), (stub + b'cdrom:slus_123.45', [(25, 4096)]),
                            (stub + b'cdrom:\\SLUS_123.46;1', []), (b'cdrom:\\SLUS_123.45;1', [])):
            f.seek(h['data_offset'] + 26 * 2352 + 24)
            f.write(text.ljust(64, b'\0'))
            assert md.restarted_program(f, h, found, files) == again, text
        assert md.restarted_program(f, h, [(28, 0)], files) == [] and md.restarted_program(f, h, found, {}) == []
        f.seek(h['data_offset'] + 26 * 2352)
        f.write(sector(26, 0))
    # put / replace through the A/B directory
    with open(img, 'r+b') as f:
        md.put_blob(f, 'XAPP', b'pack v1')
        md.put_blob(f, 'XAPP', b'pack v2, longer')
        assert md.get_blob(f, 'XAPP') == b'pack v2, longer'
        gen2, at2, _ = md.read_directory(f)
        # a torn write of the newest copy falls back to the older one
        f.seek(at2 + 8)
        f.write(b'\xff\xff\xff\xff')
        gen3, _, _ = md.read_directory(f)
        assert gen3 == gen2 - 1 and md.get_blob(f, 'XAPP') == b'pack v1'
    md.verify(img)
    # compact: the replaced blob's space goes, every live blob stays
    with open(img, 'r+b') as f:
        md.put_blob(f, 'XAPP', b'pack v3' * 3000)       # 21 KB, replaces v1
    before = img.stat().st_size
    with open(img, 'rb') as f:
        live = {t: md.get_blob(f, t) for t, *_ in md.read_directory(f)[2]}
    copy = root / 'copy.mmcd'
    assert md.compact(img, copy) == before - copy.stat().st_size > 0
    assert img.stat().st_size == before                   # -o leaves the source alone
    reclaimed = md.compact(img)
    assert reclaimed > 0 and img.stat().st_size == before - reclaimed
    assert img.read_bytes() == copy.read_bytes()
    assert md.compact(img) == 0                           # nothing left to reclaim
    _, gen4, blobs4 = md.verify(img)
    assert gen4 > gen3
    with open(img, 'rb') as f:
        assert {t: md.get_blob(f, t) for t, *_ in blobs4} == live
    data_end = h['data_offset'] + h['sector_count'] * h['sector_size']
    assert min(o for _, o, _, _ in blobs4) == (data_end + 4095) // 4096 * 4096
    assert not list(root.glob('*.compact-tmp'))
    # a damaged blob is refused, the image is not touched
    with open(img, 'r+b') as f:
        _, _, bl = md.read_directory(f)
        f.seek(next(o for t, o, _, _ in bl if t == b'XAPP') + 5)
        f.write(b'!')
    damaged = img.read_bytes()
    try:
        md.compact(img, root / 'bad-copy.mmcd')
        raise AssertionError('damaged blob compacted')
    except md.DiscError:
        pass
    assert img.read_bytes() == damaged and not (root / 'bad-copy.mmcd').exists()
    with open(img, 'r+b') as f:
        md.put_blob(f, 'XAPP', b'pack v3' * 3000)
    # exact unpack
    out = root / 'out'
    md.unpack(img, out)
    for n in ('Game (Track 1).bin', 'Game (Track 3).bin'):
        assert (out / n).read_bytes() == (root / n).read_bytes(), n
    assert (out / 'game.cue').read_bytes() == (root / 'game.cue').read_bytes()
    assert (out / 'game.sbi').read_bytes() == bytes(sbi)
    # damaged data is caught by verify, damaged header by every reader
    with open(img, 'r+b') as f:
        f.seek(h['data_offset'] + 7 * 2352 + 100)
        f.write(b'\x00\x01')
    try:
        md.verify(img)
        raise AssertionError('corrupt data not detected')
    except md.DiscError:
        pass
    with open(img, 'r+b') as f:
        f.seek(0x300)
        f.write(b'\x55')
    try:
        md.verify(img)
        raise AssertionError('corrupt header not detected')
    except md.DiscError:
        pass
    # a part that is found twice is one program: the library's last register table lies past what the calls of the first find lead to
    end = {20: 0x15000, 16 + 42: 0x15800}
    saved = md.find_register_tables, md.read_program, md.boot_path, md.PART_SECTORS, md.psx_raw.part
    md.find_register_tables, md.read_program = lambda f, h: [(lba, 0) for lba in end], lambda f, h, lba, size: lba
    md.boot_path, md.PART_SECTORS = lambda f, files: '', 1000      # part() gets the data from sector 0 on
    md.psx_raw.part = lambda data, table: (16 * 2048, 16 * 2048 + end[table // 2048], 0x80110000)
    b = md.raw_programs(None, {'tracks': [{'lba0': 0}], 'sector_count': 1000}, [], {}, [])
    assert struct.unpack_from('<5I', b) == (1, 16, 0x15800, 0x80110000, 0), b[:36]
    md.find_register_tables, md.read_program, md.boot_path, md.PART_SECTORS, md.psx_raw.part = saved
    # unsupported input is refused
    (root / 'bad.cue').write_text('FILE "x.bin" BINARY\n  TRACK 01 MODE2/2336\n    INDEX 01 00:00:00\n')
    try:
        md.pack(root / 'bad.cue', root / 'bad.mmcd')
        raise AssertionError('MODE2/2336 accepted')
    except md.DiscError:
        pass
    print('mmce_disc tests passed')


if __name__ == '__main__':
    main()
