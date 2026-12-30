#!/usr/bin/env python3
"""Single-file disc image (.mmcd) tool, format in doc/ps1-mmce-image.md.

  mmce_disc.py pack GAME.cue [-o GAME.mmcd]   CUE + BIN files (+ .lsd/.sbi beside the CUE)
  mmce_disc.py unpack GAME.mmcd -o DIR        the original CUE/BIN (+ SBI/LSD) byte for byte
  mmce_disc.py verify GAME.mmcd               header, tables, directory, blobs, source hashes
  mmce_disc.py info GAME.mmcd
  mmce_disc.py put GAME.mmcd TAG FILE         add or replace a blob (append + A/B directory)
  mmce_disc.py get GAME.mmcd TAG FILE
  mmce_disc.py compact GAME.mmcd [-o OUT]       drop the space of replaced blobs
  mmce_disc.py programs GAME.mmcd             find the programs on the disc again (blobs PEXE, UEXE, EEXE, REXE; pack does it too)

The CUE subset and the LBA mapping (LBA 0 is MSF 00:02:00, see
doc/ps1-mmce-disc.md): PREGAP sectors are inserted right before their
track's INDEX 01 and stored as zero bytes.
"""
import argparse
import array
import hashlib
import itertools
import os
import pathlib
import re
import struct
import sys
import zlib

try:
    import psx_boot
    import psx_raw
    import psx_unpack
except ImportError:  # python3 -I does not look beside this file
    import importlib.util

    def _beside(name):
        spec = importlib.util.spec_from_file_location(name, pathlib.Path(__file__).with_name(name + '.py'))
        module = sys.modules[name] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    psx_unpack, psx_raw, psx_boot = _beside('psx_unpack'), _beside('psx_raw'), _beside('psx_boot')

MAGIC = b'MMCEDISC'
VERSION = 1
DATA_OFFSET = 0x4000
TRACKS_AT, SUBQ_AT, DIR_A, DIR_B = 0x200, 0xa00, 0x2000, 0x3000
PART_SECTORS = 128                                  # looked at on both sides of such a table
MAX_TRACKS, MAX_SUBQ, MAX_BLOBS, MAX_PROGRAMS, MAX_RAW = 99, 256, 255, 255, 127
SHOWN_AT = 16                   # EEXE: the first sector that shows it
MAX_ARCHIVED = 60               # programs in one file; a client has no room for more
MAX_PACKED = 0x200000           # bytes of a packed program
EXEC_STUB = struct.pack('<III', 0x240a00a0, 0x01400008, 0x24090043)
MAX_LOADER = 0x32000             # bytes of a boot program that may be only a loader
ALIGN = 4096
TYPES = {'MODE1/2048': (1, 2048), 'MODE1/2352': (1, 2352), 'MODE2/2352': (2, 2352), 'AUDIO': (0, 2352)}
IGNORED = ('REM', 'CATALOG', 'TITLE', 'PERFORMER', 'SONGWRITER', 'ISRC', 'CDTEXTFILE')
FLAG_BITS = {'PRE': 1, 'DCP': 2, '4CH': 8}


class DiscError(Exception):
    pass


def crc32(b):
    return zlib.crc32(b) & 0xffffffff


def msf(text):
    m = re.fullmatch(r'(\d+):(\d+):(\d+)', text)
    if not m or int(m[2]) > 59 or int(m[3]) > 74:
        raise DiscError('bad MSF %r' % text)
    return (int(m[1]) * 60 + int(m[2])) * 75 + int(m[3])


def cue_string(data):
    """The text of a CUE sheet: UTF-8 (chdman, new editors, with or without a mark at its start) or what Windows had before."""
    for encoding in 'utf-8-sig', 'cp1252':
        try:
            return data.decode(encoding)
        except UnicodeDecodeError:
            pass
    return data.decode('latin-1')


def parse_cue(text):
    """Files [(name, [tracks])], track = dict(number, type, size, control, index0, index1, pregap)."""
    files, track = [], None
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        word, _, rest = line.partition(' ')
        word = word.upper()
        if word in IGNORED:
            continue
        if word == 'FILE':
            m = re.fullmatch(r'"([^"]+)"\s+BINARY|(\S+)\s+BINARY', rest.strip(), re.I)
            if not m:
                raise DiscError('unsupported FILE line: %s' % line)
            name = (m[1] or m[2]).replace('\\', '/')
            if name.startswith('/') or '..' in name.split('/'):
                raise DiscError('FILE outside the CUE directory: %s' % name)
            files.append((name, []))
            track = None
        elif word == 'TRACK':
            parts = rest.split()
            if not files or len(parts) != 2 or not parts[0].isdigit():
                raise DiscError('bad TRACK line: %s' % line)
            number, kind = int(parts[0]), parts[1].upper()
            count = sum(len(t) for _, t in files)
            if number != count + 1 or number > MAX_TRACKS:
                raise DiscError('tracks out of order: %s' % line)
            if kind not in TYPES:
                raise DiscError('unsupported track mode %s' % kind)
            typ, size = TYPES[kind]
            if any(t['size'] != size for t in files[-1][1]):
                raise DiscError('mixed sector sizes in one file')
            track = dict(number=number, type=typ, size=size, control=4 if typ else 0,
                         index0=None, index1=None, pregap=0)
            files[-1][1].append(track)
        elif word == 'INDEX':
            parts = rest.split()
            if track is None or len(parts) != 2 or not parts[0].isdigit():
                raise DiscError('bad INDEX line: %s' % line)
            if int(parts[0]) == 0:
                track['index0'] = msf(parts[1])
            elif int(parts[0]) == 1:
                track['index1'] = msf(parts[1])
        elif word == 'PREGAP':
            if track is None or track['index1'] is not None:
                raise DiscError('PREGAP after INDEX 01')
            track['pregap'] = msf(rest.strip())
        elif word == 'FLAGS':
            if track is not None:
                c = 4 if track['type'] else 0
                for f in rest.upper().split():
                    c |= FLAG_BITS.get(f, 0)
                track['control'] = c
        else:
            raise DiscError('unsupported directive %s' % word)
    if not files or not any(t for _, t in files):
        raise DiscError('no tracks')
    return files


def layout(files, sizes):
    """Disc layout from the parsed CUE and the file byte sizes (device rules).

    Returns (tracks, runs, leadout): runs = [(lba, file index or None, first file
    sector, count)] covering LBA 0..leadout-1 in order (None: PREGAP zeros)."""
    running, tracks, runs = 0, [], []
    for f, ((name, ftracks), size) in enumerate(zip(files, sizes)):
        if not ftracks:
            raise DiscError('FILE without tracks: %s' % name)
        ssize = ftracks[0]['size']
        if not size or size % ssize:
            raise DiscError('%s: size %d is not a multiple of %d' % (name, size, ssize))
        sectors = size // ssize
        synthetic, at = 0, 0
        for t in ftracks:
            i1, i0 = t['index1'], t['index0']
            if i1 is None or i1 >= sectors or (i0 is not None and i0 > i1):
                raise DiscError('track %d: bad INDEX positions' % t['number'])
            if i1 > at:
                runs.append((running + synthetic + at, f, at, i1 - at))
                at = i1
            if t['pregap']:
                runs.append((running + synthetic + at, None, 0, t['pregap']))
            synthetic += t['pregap']
            idx1 = running + synthetic + i1
            first = idx1 - (i1 - i0 if i0 is not None else 0) - t['pregap']
            if tracks and first < tracks[-1]['lba1']:
                raise DiscError('track %d overlaps the previous one' % t['number'])
            tracks.append(dict(t, lba0=first, lba1=idx1))   # lba0: first LBA of the track (pregap included)
        runs.append((running + synthetic + at, f, at, sectors - at))
        running += sectors + synthetic
    return tracks, runs, running


def read_subq(cue_path):
    """Device rules: <stem>.lsd, else <stem>.sbi; type-1 SBI entries only."""
    for ext, lsd in (('.lsd', True), ('.sbi', False)):
        p = cue_path.with_suffix(ext)
        if not p.exists():
            continue
        b = p.read_bytes()
        pos, out = (0 if lsd else 4), []
        if not lsd and b[:4] != b'SBI\0':
            raise DiscError('%s: no SBI header' % p.name)
        while pos < len(b):
            e = b[pos:pos + 3]
            bcd = [(v >> 4) * 10 + (v & 15) for v in e]
            frames = (bcd[0] * 60 + bcd[1]) * 75 + bcd[2] if len(e) == 3 else 0
            if len(e) != 3 or frames < 150 or len(out) == MAX_SUBQ:
                raise DiscError('%s: malformed entry at %d' % (p.name, pos))
            pos += 3
            if not lsd:
                if b[pos:pos + 1] != b'\x01':
                    raise DiscError('%s: unsupported entry type at %d' % (p.name, pos))
                pos += 1
            q = b[pos:pos + 10]
            pos += 10 + (2 if lsd else 0)
            if len(q) != 10 or pos > len(b):
                raise DiscError('%s: truncated' % p.name)
            out.append((frames - 150, q, 1 if lsd else 0))
        out.sort(key=lambda x: x[0])
        if any(a[0] == b[0] for a, b in zip(out, out[1:])):
            raise DiscError('%s: two entries for one sector' % p.name)   # GET_SUBQ_AT searches by LBA
        return out, p
    return [], None


def user_data(sector, size, typ):
    if size == 2048:
        return sector
    return sector[24:2072] if typ == 2 else sector[16:2064]


def game_id(read_sector, typ, size):
    """BOOT file name from SYSTEM.CNF (ISO 9660 root directory), or None."""
    try:
        pvd = user_data(read_sector(16), size, typ)
        if pvd[1:6] != b'CD001':
            return None
        root = pvd[156:190]
        lba, length = struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0]
        for s in range((length + 2047) // 2048):
            d = user_data(read_sector(lba + s), size, typ)
            pos = 0
            while pos < 2048 and d[pos]:
                n = d[pos]
                name = d[pos + 33:pos + 33 + d[pos + 32]].split(b';')[0].upper()
                if name == b'SYSTEM.CNF':
                    flba, flen = struct.unpack_from('<I', d, pos + 2)[0], struct.unpack_from('<I', d, pos + 10)[0]
                    text = user_data(read_sector(flba), size, typ)[:min(flen, 2048)].decode('latin-1')
                    m = re.search(r'BOOT\s*=\s*cdrom:\\?([^;\s]+)', text, re.I)
                    return m[1].split('\\')[-1].upper() if m else None
                pos += n
    except (struct.error, IndexError):
        return None
    return None


def find_programs(f, h):
    """[(LBA, bytes)] of every PS-X EXE that starts at a sector of a data track, header included, whether a
    directory names it or not: some discs have programs inside an archive file. bytes is 0 if the header
    states addresses no program can have."""
    found, ssize = [], h['sector_size']
    ends = [t['lba0'] for t in h['tracks'][1:]] + [h['sector_count']]
    for t, end in zip(h['tracks'], ends):
        if not t['type']:
            continue
        user = 0 if ssize == 2048 else 24 if t['type'] == 2 else 16
        for lba in range(t['lba0'], end, 1024):
            f.seek(h['data_offset'] + lba * ssize)
            chunk = f.read(min(1024, end - lba) * ssize)
            at = chunk.find(b'PS-X EXE')
            while at >= 0:
                if at % ssize == user:
                    pc, _, to, size = struct.unpack_from('<IIII', chunk, at + 0x10)
                    to, pc, first = to & 0x1fffffff, pc & 0x1fffffff, lba + at // ssize
                    good = 0xe800 <= to <= pc < to + size <= 0x200000 and not pc & 3 and \
                        first + 1 + (size + 2047) // 2048 <= end
                    found.append((first, 2048 + size if good else 0))
                at = chunk.find(b'PS-X EXE', at + 1)
    return found[:MAX_PROGRAMS]


def find_register_tables(f, h):
    """[(LBA, offset in its user data)] of every table with the addresses of the CD controller's registers in the first track."""
    found, ssize = [], h['sector_size']
    end = h['tracks'][1]['lba0'] if len(h['tracks']) > 1 else h['sector_count']
    if not h['tracks'][0]['type']:
        return []
    user = 0 if ssize == 2048 else 24 if h['tracks'][0]['type'] == 2 else 16
    for lba in range(0, end, 1024):
        f.seek(h['data_offset'] + lba * ssize)
        chunk = f.read(min(1024, end - lba) * ssize)
        for table in psx_raw.REGISTERS:
            at = chunk.find(table)
            while at >= 0:
                offset = at % ssize - user
                if 0 <= offset <= 2032 and not offset & 3:
                    found.append((lba + at // ssize, offset))
                at = chunk.find(table, at + 4)
    return sorted(found)


def read_program(f, h, lba, size):
    """`size` bytes of the program at sector `lba`, user data only."""
    ssize = h['sector_size']
    typ = next(t['type'] for t in reversed(h['tracks']) if t['lba0'] <= lba)
    f.seek(h['data_offset'] + lba * ssize)
    raw = f.read((size + 2047) // 2048 * ssize)
    return b''.join(user_data(raw[k:k + ssize], ssize, typ) for k in range(0, len(raw), ssize))[:size]


def unpacked_programs(f, h, found, started):
    """The blob UEXE: what is inside those programs that unpack themselves. started: {LBA of a loader: its program}."""
    inside = []
    for lba, size in found:
        exe = started.get(lba) or (psx_unpack.unpack(read_program(f, h, lba, size)) if size else None)
        if exe:
            inside.append((lba, exe))
    at = -(-(4 + 16 * len(inside)) // 2048) * 2048
    table, data = [struct.pack('<I', len(inside))], []
    for lba, exe in inside:
        exe = exe.ljust(-(-len(exe) // 2048) * 2048, b'\0')
        table.append(struct.pack('<IIII', lba, at, len(exe), crc32(exe)))
        data.append(exe)
        at += len(exe)
    head = b''.join(table)
    return head.ljust(-(-len(head) // 2048) * 2048, b'\0') + b''.join(data)


def packed_programs(f, h, found):
    """{key: PS-X EXE} of the programs in the first track that lie there packed in the way that is known (psx_unpack.packed_program),
    if one of the `found` ones may start them: it calls Exec."""
    if not any(size and EXEC_STUB in read_program(f, h, lba, size) for lba, size in found):
        return {}
    end = h['tracks'][1]['lba0'] if len(h['tracks']) > 1 else h['sector_count']
    packed, before = {}, b''
    for lba in range(0, end if h['tracks'][0]['type'] else 0, 1024):
        b = before + read_program(f, h, lba, min(1024, end - lba) * 2048)
        base = lba * 2048 - len(before)
        at = b.find(psx_unpack.PACKED)
        while at >= 0:
            start = max(base + at - 8, 0)
            exe = psx_unpack.packed_program(read_program(f, h, start // 2048, min(MAX_PACKED, (end - start // 2048) * 2048))[start % 2048:])
            if exe and psx_unpack.cd_words(exe):
                packed[psx_boot.image_sum(exe[0x10:0x20] + exe[0x800:])] = exe
            at = b.find(psx_unpack.PACKED, at + 1)
        before = b[-len(psx_unpack.PACKED) + 1:]
    return packed


def exec_programs(f, h, handed):
    """The blob EEXE: those programs that a loader unpacks for Exec, {key: PS-X EXE}, as an overlay of the disc."""
    end = h['tracks'][1]['lba0'] if len(h['tracks']) > 1 else h['sector_count']
    table, data, lba = [], [], SHOWN_AT
    for key, exe in handed.items():
        n = -(-len(exe) // 2048)
        if lba + n > min(end, 0xffff) or len(table) > MAX_ARCHIVED:
            break
        table.append(struct.pack('<4I', 0, lba, 2048 * n, key))
        data.append(exe.ljust(2048 * n, b'\0'))
        lba += n
    if not data:
        return bytes(2048)
    head = lambda crc: struct.pack('<4sIIIIHH', b'OVL1', 1, 2048, crc, SHOWN_AT, lba - SHOWN_AT, 0)
    return (head(crc32(head(0))).ljust(1024, b'\0') + b''.join(table)).ljust(2048, b'\0') + b''.join(data)


def list_files(f, h):
    """{path: (LBA, bytes)} of the files in the ISO 9660 directories of the first track, as in A\\B.C, no version."""
    files, seen = {}, set()
    end = h['tracks'][1]['lba0'] if len(h['tracks']) > 1 else h['sector_count']
    if not h['tracks'][0]['type'] or end < 17:
        return {}
    root = read_program(f, h, 16, 2048)
    if root[1:6] != b'CD001':
        return {}
    left = [(*struct.unpack_from('<I4xI', root, 158), '')]
    while left:
        lba, size, path = left.pop()
        if lba in seen or not 16 < lba < end or size > 1 << 20 or lba + (size + 2047) // 2048 > end:
            continue
        seen.add(lba)
        d = read_program(f, h, lba, (size + 2047) // 2048 * 2048)
        for pos in range(0, len(d), 2048):
            stop = pos + 2048
            while pos < stop - 33 and d[pos] > 33:
                at, n = struct.unpack_from('<I4xI', d, pos + 2)
                name = path + d[pos + 33:pos + 33 + d[pos + 32]].decode('latin-1').split(';')[0].upper()
                if d[pos + 25] & 2:
                    if d[pos + 32] > 1 or d[pos + 33] > 1:
                        left.append((at, n, name + '\\'))
                elif at + (n + 2047) // 2048 <= end:
                    files.setdefault(name, (at, n))
                pos += d[pos]
    return files


def boot_path(f, files):
    """The path of the program that SYSTEM.CNF names."""
    h = read_header(f)
    text = read_program(f, h, *files['SYSTEM.CNF'])[:2048].decode('latin-1') if 'SYSTEM.CNF' in files else ''
    m = re.search(r'BOOT\s*=\s*cdrom:\\*([^;\s]+)', text, re.I)
    return m[1].upper() if m else 'PSX.EXE'


def restarted_program(f, h, found, files):
    """[(LBA, bytes)] of the boot program if it starts itself again with the BIOS's LoadExec, by its name, else []: it is
    twice in the list then."""
    path = boot_path(f, files)
    lba, size = files.get(path, (0, 0))
    if not any(p == lba and n for p, n in found) or len(found) >= MAX_PROGRAMS:
        return []
    exe = read_program(f, h, lba, size)
    name = re.search(rb'cdrom0?:\\*' + re.escape(path.encode('latin-1')).replace(rb'\\', rb'\\+'), exe, re.I)
    return [p for p in found if p[0] == lba][:1] if name and struct.pack('<III', 0x240a00a0, 0x01400008, 0x24090051) in exe else []


def model(f, h, files, exe, instead=None):
    """The console with this disc in the drive and `exe` in memory; None: it is no program. instead: (A, B): the directory has file B
    under the name A."""
    ssize, end = h['sector_size'], h['tracks'][1]['lba0'] if len(h['tracks']) > 1 else h['sector_count']

    was, now = (b''.join(struct.pack('<I', v) + struct.pack('>I', v) for v in files[name]) for name in instead or (min(files),) * 2)
    if instead:
        files = {**files, instead[0]: files[instead[1]]}

    def sector(lba):
        if not 0 <= lba < end:
            return None
        f.seek(h['data_offset'] + lba * ssize)
        raw = f.read(ssize)
        if instead:
            raw = raw.replace(was, now)
        return raw if ssize == 2352 else bytes(15) + b'\1' + raw + bytes(288)
    try:
        return psx_boot.Console(exe, sector, [t['lba1'] for t in h['tracks']], h['sector_count'], files=files)
    except ValueError:
        return None


def started_programs(f, h, found, files):
    """What the boot program starts if it is only a loader (psx_boot.py): [(LBA, bytes, address, entry)] of programs that
    are on the disc as they are in memory, and the last one, unpacked, or None."""
    boot = files.get(boot_path(f, files))
    if not boot or not any(p[0] == boot[0] and 0 < p[1] <= MAX_LOADER for p in found):
        return [], None
    exe = read_program(f, h, *boot)
    if any(size and read_program(f, h, lba, min(size, 4096)) != exe[:4096] for lba, size in found):
        return [], None                     # other programs on the disc: it starts those
    exe = psx_unpack.unpack(exe) or exe
    # A sector's interrupt between two instructions of CD_cw can stop a loader for good (NCAA March Madness 2000), on the
    # console too: again with a drive that is a little faster, then as it was, however long an interrupt lasts.
    for pace, inside in (psx_boot.SECTOR, 0), (psx_boot.SECTOR * 7 // 8, 0), (psx_boot.SECTOR, None):
        console = model(f, h, files, exe)
        if not console:
            return [], None
        console.pace, console.inside = pace, inside
        console.run()
        if console.found or not console.stuck:
            break
    main = console.main()
    if not main:
        return [], None
    if main[0]:                             # a file: its own size, the last sector often goes through a buffer
        sizes = dict(files.values())
        return [(lba, sizes[lba] if size - 2048 < sizes.get(lba, 0) < size + 2048 else size, to, entry)
                for lba, size, to, entry in (raw for raw, _ in console.found if raw)], None
    return [], main[1]


def handed_programs(f, h, found, files):
    """{key: PS-X EXE} of the programs that the boot program unpacks and starts with Exec (psx_boot.py), if no other program on
    the disc has a CD library as it lies there (UEFA Challenge: they look like some, and are packed): it starts those."""
    boot = files.get(boot_path(f, files))
    if not boot or not any(p[0] == boot[0] and p[1] for p in found):
        return {}
    exe = read_program(f, h, *boot)
    main = psx_unpack.unpack(exe) or exe
    if EXEC_STUB not in main:
        return {}
    if any(size and read_program(f, h, lba, min(size, 4096)) != exe[:4096] and psx_unpack.cd_words(read_program(f, h, lba, size)) for lba, size in found):
        return {}
    exe = main
    console = model(f, h, files, exe)
    if not console:
        return {}
    handed = {**model(f, h, files, exe).played(), **console.programs()}
    if console.cut_off:                     # the menu may choose the next one only after a while (Spider), and one that gets too long
        handed.update(model(f, h, files, exe).programs(psx_boot.RUNS[1]))      # may not come back at all (SmackDown! 2)
    # What it starts only later in the game: it finds another file of this kind that it names, where it looks for the first one.
    def file_at(lba):
        return next((name for name, (at, size) in files.items() if at <= lba < at + (size + 2047) // 2048), None)
    read = [(file_at(lba or 0), steps, key) for _, lba, steps, key in console.execs]
    number, (first, steps, _) = next(((i, r) for i, r in enumerate(read, 1) if r[0]), (0, (None, 0, 0)))
    text = exe.upper()
    archive = len({key for name, _, key in read if name == first}) > 1           # all of them are in that file
    for name in sorted(files) if first and handed and not archive else []:
        base = name.split('\\')[-1]
        if files[name] != boot and name not in [r[0] for r in read] and base.split('.')[-1] == first.split('.')[-1] and base.encode('latin-1') in text:
            handed.update(model(f, h, files, exe, (first, name)).programs(stop=number, limit=2 * steps + psx_boot.FIRST // 10))
    if archive:
        handed.update(archived_programs(f, h, files, exe, console, first, handed))
    return handed


def archived_programs(f, h, files, exe, console, name, handed):
    """The other programs in the file `name`, out of which the loader has taken two at least (Spider: one for each level). Whatever
    begins like those is put into its table in memory in place of the first of them, for the loader to unpack it. If the table is not
    found, the drive reads the other sectors, if that is proven to work for a longer program than the first one too (SmackDown! 2)."""
    base, size = files[name]
    end = base + size // 2048
    known = {first: (key, last) for first, last, _, key in console.execs if key in handed and base <= (first or 0) < end}
    if len(known) < 2:
        return {}
    head = {lba: read_program(f, h, lba, 36) for lba in range(base, end)}
    one = head[min(known)]
    same = [i for i in range(0, 36, 4) if len({head[lba][i:i + 4] for lba in known}) == 1]
    if len([i for i in same if any(one[i:i + 4])]) < 2:
        return {}
    others = [lba for lba in head if all(head[lba][i:i + 4] == one[i:i + 4] for i in same)]
    number, (first, last, steps, _) = next((i, x) for i, x in enumerate(console.execs, 1) if x[0] in known)
    if len(others) > MAX_ARCHIVED:
        return {}
    ways = [*itertools.islice(table_rows(console.mem, others, base), 3)]
    if any(known[lba][1] - lba > last - first for lba in known):
        ways.append(None)
    for way in ways:
        more = {}
        for lba in sorted(others, key=lambda lba: lba not in known):
            if lba == first:
                continue
            other = model(f, h, files, exe)
            if way:
                row, new = (way[0] + others.index(x) * way[1] for x in (first, lba))
                other.swap = row, *(bytes(console.mem[at:at + abs(way[1])]) for at in (row, new))
            else:
                other.exchange(first, last, lba, min([x for x in others if x > lba], default=end))
            found = other.programs(stop=number, limit=2 * steps + psx_boot.FIRST // 10)
            if lba in known and known[lba][0] not in found:
                break                       # that does not work here
            more.update(found)
        else:
            return more
    return {}


def table_rows(mem, places, base):
    """[(address, bytes from one row to the next)] of tables that have these places on the disc one after the other, or the other way
    round: as the time, or as sectors or bytes from the start of the disc, of the file (sector `base`) or of the first place."""
    if len(places) < 3:
        return
    times = [bytes(psx_boot.bcd(n) for n in ((p + 150) // 4500, (p + 150) // 75 % 60, (p + 150) % 75)) for p in places]
    at = mem.find(times[0])
    while at >= 0:
        for step in range(-32, 36, 4):
            if at + step * len(times) >= 0 and all(mem.startswith(t, at + i * step) for i, t in enumerate(times)):
                yield at, step
        at = mem.find(times[0], at + 1)
    words = array.array('I', bytes(mem[:psx_unpack.RAM]))
    for step in range(1, 9):
        apart = array.array('q', map(int.__sub__, words[step:], words))
        for way, unit in (1, 1), (1, 2048), (-1, 1), (-1, 2048):
            steps, at = [(b - a) * unit * way for a, b in list(zip(places, places[1:]))[::way]], -1
            for _ in range(apart.count(steps[0])):
                at = apart.index(steps[0], at + 1)
                zero = at if way == 1 else at + step * len(steps)
                if list(apart[at:at + step * len(steps):step]) == steps and words[zero] in (places[0] * unit, (places[0] - base) * unit, 0):
                    yield 4 * zero, 4 * step * way


def raw_programs(f, h, found, files, started):
    """The blob REXE: programs without a PS-X EXE header, `started` and those files that are some (psx_raw.py)."""
    # Not again what is found already, an archive with programs with a header in it included.
    known, raw = [(lba, size) for lba, size in found] + [p[:2] for p in started], list(started)
    bases = {to for _, _, to, entry in started if entry == to}      # its loader enters every program at the start
    boot = files.get(boot_path(f, files))
    exe = read_program(f, h, *boot) if boot and any(p[0] == boot[0] for p in found) else b''
    for lba, size in sorted(set(files.values())):
        if psx_raw.LEAST <= size <= psx_raw.MOST and not any(at < lba + (size + 2047) // 2048 and
                                                             lba < at + (n + 2047) // 2048 for at, n in known):
            data = read_program(f, h, lba, size)
            p = psx_raw.program(data)
            if p:
                known.append((lba, size))
                to, entry = p
                if entry and exe:
                    entry = psx_raw.called(exe, data, to, entry) or entry
                raw.append((lba, size, to, entry or (to if to in bases else 0)))
    # Parts of larger files: an archive with pieces of the game that come over one another, some with a CD library (Madden NFL 97).
    for lba, offset in find_register_tables(f, h):
        if any(at <= lba < at + (max(n, 1) + 2047) // 2048 for at, n in known):
            continue
        disc = h['tracks'][1]['lba0'] if len(h['tracks']) > 1 else h['sector_count']
        at, n = next(((at, n) for at, n in files.values() if at <= lba < at + (n + 2047) // 2048), (0, disc * 2048))
        first, end = max(at, lba - PART_SECTORS), min(at + (n + 2047) // 2048, lba + PART_SECTORS)
        p = psx_raw.part(read_program(f, h, first, (end - first) * 2048), (lba - first) * 2048 + offset)
        if p:
            at, end, to = first * 2048 + p[0], first * 2048 + p[1], p[2]
            # The library's last table may lie just behind what the calls lead to: one program, not two (Jedi Power Battles).
            for q in [q for q in raw if q[2] - q[0] * 2048 == to - at and q[0] * 2048 <= end and at <= q[0] * 2048 + q[1]]:
                raw.remove(q)
                at, end, to = min(at, q[0] * 2048), max(end, q[0] * 2048 + q[1]), min(to, q[2])
            known.append((at // 2048, end - at))
            raw.append((at // 2048, end - at, to, 0))
    raw = sorted(raw)[:MAX_RAW]
    return (struct.pack('<I', len(raw)) + b''.join(struct.pack('<IIII', *p) for p in raw)).ljust(2048, b'\0')


def put_programs(f):
    """Find the programs, and what is inside the packed ones; [(LBA, bytes, bytes unpacked or 0)]. Those without
    a header are not in this list."""
    h = read_header(f)
    found = find_programs(f, h)
    files = list_files(f, h)
    # A BPE loader embeds its short EXE header at the next sector. That
    # sector is compressed data, not a second file of the advertised size.
    # Only drop it once the entire inner program has been validated.
    nested = {}
    locations = {at for at, _ in found}
    for at, size in found:
        if size and at + 1 in locations:
            inner = psx_unpack.bpe_program(read_program(f, h, at, size))
            if inner:
                nested[at] = inner
    found = [(at, size) for at, size in found if at - 1 not in nested]
    listed = found + restarted_program(f, h, found, files)
    data = struct.pack('<I', len(listed)) + b''.join(struct.pack('<II', *p) for p in listed)
    started, program = started_programs(f, h, found, files)
    handed = packed_programs(f, h, found) or handed_programs(f, h, found, files)
    if len(handed) > 1:
        started, program = [], None         # the loader has more than one, and gets them all
    elif started or program:
        handed = {}
    if program:
        nested[files[boot_path(f, files)][0]] = program
    unpacked = unpacked_programs(f, h, found, nested)
    shown = exec_programs(f, h, handed)
    inside = {lba: size for lba, _, size, _ in
              struct.iter_unpack('<IIII', unpacked[4:4 + 16 * struct.unpack_from('<I', unpacked)[0]])}
    raw = raw_programs(f, h, found, files, started)
    for tag, b, some in ('PEXE', data, True), ('UEXE', unpacked, inside), ('EEXE', shown, any(shown)), ('REXE', raw, any(raw[:4])):
        old = get_blob(f, tag)
        if old != b and (some or old is not None):    # most images have the first one only
            put_blob(f, tag, b)
    return [(lba, size, inside.get(lba, 0)) for lba, size in found]


def directory_bytes(gen, blobs):
    body = b''.join(struct.pack('<4sIII', tag, off, size, crc) for tag, off, size, crc in blobs)
    head = struct.pack('<IIII', gen, len(blobs), 0, 0)
    c = crc32(head + body)
    return struct.pack('<IIII', gen, len(blobs), c, 0) + body


def read_directory(f):
    best = None
    for at in (DIR_A, DIR_B):
        f.seek(at)
        b = f.read(0x1000)
        gen, count, c, _ = struct.unpack_from('<IIII', b)
        if count > MAX_BLOBS:
            continue
        body = b[16:16 + 16 * count]
        if crc32(struct.pack('<IIII', gen, count, 0, 0) + body) != c:
            continue
        blobs = [struct.unpack_from('<4sIII', body, 16 * k) for k in range(count)]
        if best is None or gen > best[0]:
            best = (gen, at, blobs)
    if best is None:
        raise DiscError('no valid blob directory')
    return best


def write_header(f, sector_size, sector_count, tracks, subq, sha1):
    head = bytearray(0x2000)
    struct.pack_into('<8sHHIIIBBHI', head, 0, MAGIC, VERSION, 0, DATA_OFFSET, sector_size, sector_count,
                     tracks[0]['number'], tracks[-1]['number'], len(subq), 0)
    head[32:52] = sha1
    for t in tracks:
        struct.pack_into('<BBBBIII', head, TRACKS_AT + 16 * (t['number'] - 1), t['number'], t['type'],
                         t['control'], 0, t['lba0'], t['lba1'], 0)
    for k, (lba, q, flags) in enumerate(subq):
        struct.pack_into('<I10sBB', head, SUBQ_AT + 16 * k, lba, q, flags, 0)
    struct.pack_into('<I', head, 508, crc32(head))
    f.seek(0)
    f.write(head)


def read_header(f):
    f.seek(0)
    head = f.read(0x2000)
    if len(head) < 0x2000 or head[:8] != MAGIC:
        raise DiscError('not an .mmcd image')
    magic, version, required, data_offset, sector_size, sector_count, first, last, nsubq, optional = \
        struct.unpack_from('<8sHHIIIBBHI', head)
    stored = struct.unpack_from('<I', head, 508)[0]
    if crc32(head[:508] + b'\0' * 4 + head[512:]) != stored:
        raise DiscError('header CRC mismatch')
    if version != VERSION or required:
        raise DiscError('unsupported version %d / required flags %#x' % (version, required))
    if sector_size not in (2048, 2352) or data_offset % ALIGN or not 1 <= first <= last <= MAX_TRACKS \
            or nsubq > MAX_SUBQ:
        raise DiscError('bad header fields')
    tracks = []
    for n in range(first, last + 1):
        num, typ, control, _, lba0, lba1, _ = struct.unpack_from('<BBBBIII', head, TRACKS_AT + 16 * (n - 1))
        if num != n or typ > 2 or lba0 > lba1 or lba1 >= sector_count:
            raise DiscError('bad track %d' % n)
        tracks.append(dict(number=n, type=typ, control=control, lba0=lba0, lba1=lba1))
    subq = [struct.unpack_from('<I10sB', head, SUBQ_AT + 16 * k) for k in range(nsubq)]
    if any(a[0] >= b[0] for a, b in zip(subq, subq[1:])):
        raise DiscError('Q table not strictly ascending by LBA')
    return dict(data_offset=data_offset, sector_size=sector_size, sector_count=sector_count,
                tracks=tracks, subq=subq, sha1=head[32:52])


def put_blob(f, tag, data):
    tag = tag.encode('ascii').ljust(4)[:4]
    gen, at, blobs = read_directory(f)
    f.seek(0, 2)
    end = f.tell()
    off = (end + ALIGN - 1) // ALIGN * ALIGN
    f.write(b'\0' * (off - end))
    f.write(data)
    blobs = [b for b in blobs if b[0] != tag] + [(tag, off, len(data), crc32(data))]
    if len(blobs) > MAX_BLOBS:
        raise DiscError('blob directory full')
    f.flush()
    os.fsync(f.fileno())
    f.seek(DIR_B if at == DIR_A else DIR_A)
    f.write(directory_bytes(gen + 1, blobs).ljust(0x1000, b'\0'))
    f.flush()
    os.fsync(f.fileno())


def get_blob(f, tag):
    tag = tag.encode('ascii').ljust(4)[:4] if isinstance(tag, str) else tag
    for t, off, size, c in read_directory(f)[2]:
        if t == tag:
            f.seek(off)
            data = f.read(size)
            if len(data) != size or crc32(data) != c:
                raise DiscError('blob %r damaged' % tag)
            return data
    return None


PROTECTED = re.compile(rb'\0[\x18\x28\x38\x48\x58][\x80-\x9f]\x40')     # mtc0 to a debug register of the CPU


def checks_subchannel(code):
    """Is Sony's protection of European discs (LibCrypt) in it? That keeps its key in the CPU's debug registers, which games
    do not use otherwise."""
    found = [(m.start(), m[0][1]) for m in PROTECTED.finditer(code) if not m.start() & 3]
    return any(len({register for at, register in found[k:] if at < first + 2048}) >= 3 for k, (first, _) in enumerate(found))


def pack(cue, out, text=None, progress=None, warn=None):
    """text: the CUE sheet (bytes) of an image that has none; cue then only names the folder and the title.
    progress(done, total) is called with the bytes written so far; an exception from it ends the work.
    warn(text) is called if the image is made, but the game may not run from it."""
    cue = pathlib.Path(cue)
    cue_text = cue.read_bytes() if text is None else text
    files = parse_cue(cue_string(cue_text))
    paths = [cue.parent / name for name, _ in files]
    for p in paths:
        if not p.exists():
            raise DiscError('missing %s' % p)
    sizes = [p.stat().st_size for p in paths]
    tracks, runs, leadout = layout(files, sizes)
    ssizes = {t['size'] for _, ft in files for t in ft}
    if len(ssizes) != 1:
        raise DiscError('mixed 2048/2352-byte files are not supported in version 1')
    ssize = ssizes.pop()
    if ssize == 2048 and len(tracks) != 1:
        raise DiscError('2048-byte images must have a single MODE1 track')
    subq, subq_path = read_subq(cue)
    out = pathlib.Path(out)
    total = hashlib.sha1()
    srcf = []
    protected = False
    done, whole = 0, sum(count for _, _, _, count in runs) * ssize
    with open(out, 'w+b') as f:
        f.write(b'\0' * DATA_OFFSET)
        handles = [open(p, 'rb') for p in paths]
        try:
            hashes = [hashlib.sha1() for _ in paths]
            for lba, fi, first, count in runs:
                f.seek(DATA_OFFSET + lba * ssize)
                if fi is None:
                    f.write(b'\0' * (count * ssize))
                    done += count * ssize
                    continue
                h = handles[fi]
                h.seek(first * ssize)
                left = count * ssize
                while left:
                    chunk = h.read(min(left, 1 << 20))
                    if not chunk:
                        raise DiscError('%s shrank while reading' % paths[fi])
                    hashes[fi].update(chunk)
                    f.write(chunk)
                    protected = protected or not subq and checks_subchannel(chunk)
                    left -= len(chunk)
                    done += len(chunk)
                    if progress:
                        progress(done, whole)
            for p, size, h in zip(paths, sizes, hashes):
                srcf.append((p.name, size, h.digest()))
            for _, _, d in srcf:
                total.update(d)
        finally:
            for h in handles:
                h.close()
        data_end = DATA_OFFSET + leadout * ssize
        f.truncate(data_end)
        write_header(f, ssize, leadout, tracks, subq, total.digest())
        f.seek(DIR_A)
        f.write(directory_bytes(1, []).ljust(0x1000, b'\0'))
        f.seek(DIR_B)
        f.write(b'\0' * 0x1000)

        def sector(lba):
            f.seek(DATA_OFFSET + lba * ssize)
            return f.read(ssize)
        data_track = next((t for t in tracks if t['type']), None)
        gid = game_id(sector, data_track['type'], ssize) if data_track else None
        put_blob(f, 'CUE ', cue_text)
        put_blob(f, 'SRCF', b''.join(struct.pack('<H', len(n.encode())) + n.encode() + struct.pack('<Q', s) + d
                                     for n, s, d in srcf))
        put_blob(f, 'NAME', cue.stem.encode('utf-8'))
        if gid:
            put_blob(f, 'GMID', gid.encode('ascii'))
        if subq_path:
            put_blob(f, 'LSD ' if subq_path.suffix.lower() == '.lsd' else 'SBI ', subq_path.read_bytes())
        put_programs(f)
    if protected and warn and (gid or '')[:4] in ('SCES', 'SLES', 'SCED', 'SLED'):
        warn('This game checks the copy protection of European discs (LibCrypt). There is no %s beside its image: '
             'without that file it may stop or fail later on.' % cue.with_suffix('.sbi').name)
    return out


def parse_srcf(b):
    out, pos = [], 0
    while pos < len(b):
        n = struct.unpack_from('<H', b, pos)[0]
        name = b[pos + 2:pos + 2 + n].decode()
        size = struct.unpack_from('<Q', b, pos + 2 + n)[0]
        out.append((name, size, b[pos + 10 + n:pos + 30 + n]))
        pos += 30 + n
    return out


def unpack(image, outdir):
    outdir = pathlib.Path(outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    with open(image, 'rb') as f:
        h = read_header(f)
        cue_text, srcf = get_blob(f, 'CUE '), get_blob(f, 'SRCF')
        if cue_text is None or srcf is None:
            raise DiscError('image has no CUE/SRCF blob: cannot rebuild the source files')
        src = parse_srcf(srcf)
        files = parse_cue(cue_string(cue_text))
        if [pathlib.PurePath(n).name for n, _ in files] != [s[0] for s in src]:
            raise DiscError('SRCF does not match the CUE')
        _, runs, leadout = layout(files, [s[1] for s in src])
        ssize = h['sector_size']
        if leadout != h['sector_count']:
            raise DiscError('layout does not match the header')
        outs = [open(outdir / name, 'wb') for name, _ in files]
        try:
            for lba, fi, first, count in runs:
                if fi is None:
                    continue
                f.seek(h['data_offset'] + lba * ssize)
                outs[fi].seek(first * ssize)
                left = count * ssize
                while left:
                    chunk = f.read(min(left, 1 << 20))
                    outs[fi].write(chunk)
                    left -= len(chunk)
        finally:
            for o in outs:
                o.close()
        for (name, _), (_, size, digest) in zip(files, src):
            p = outdir / name
            if p.stat().st_size != size or hashlib.sha1(p.read_bytes()).digest() != digest:
                raise DiscError('%s does not match its recorded SHA-1' % name)
        stem = pathlib.Path(image).stem
        (outdir / (stem + '.cue')).write_bytes(cue_text)
        for tag, ext in ((b'SBI ', '.sbi'), (b'LSD ', '.lsd')):
            b = get_blob(f, tag)
            if b is not None:
                (outdir / (stem + ext)).write_bytes(b)


def verify(image):
    with open(image, 'rb') as f:
        h = read_header(f)
        size = os.fstat(f.fileno()).st_size
        if size < h['data_offset'] + h['sector_count'] * h['sector_size']:
            raise DiscError('image shorter than its sector data')
        gen, _, blobs = read_directory(f)
        data_end = h['data_offset'] + h['sector_count'] * h['sector_size']
        for tag, off, n, c in blobs:
            if off < data_end or off % ALIGN or off + n > size:
                raise DiscError('blob %r outside the blob area' % tag)
            get_blob(f, tag)
        src = get_blob(f, 'SRCF')
        cue_text = get_blob(f, 'CUE ')
        if src is not None and cue_text is not None:
            files = parse_cue(cue_string(cue_text))
            entries = parse_srcf(src)
            _, runs, leadout = layout(files, [s[1] for s in entries])
            if leadout != h['sector_count']:
                raise DiscError('layout does not match the header')
            hashes = [hashlib.sha1() for _ in entries]
            pieces = sorted((fi, first, lba, count) for lba, fi, first, count in runs if fi is not None)
            for fi, first, lba, count in pieces:
                f.seek(h['data_offset'] + lba * h['sector_size'])
                left = count * h['sector_size']
                while left:
                    chunk = f.read(min(left, 1 << 20))
                    hashes[fi].update(chunk)
                    left -= len(chunk)
            for (name, _, digest), hh in zip(entries, hashes):
                if hh.digest() != digest:
                    raise DiscError('%s: data does not match its recorded SHA-1' % name)
            total = hashlib.sha1()
            for _, _, d in entries:
                total.update(d)
            if total.digest() != h['sha1']:
                raise DiscError('header SHA-1 does not match SRCF')
        return h, gen, blobs


def compact(image, out=None):
    """Rewrite IMAGE (or write OUT) with only the live blobs, packed after the
    sector data. Replacing a blob appends the new copy and leaves the old one
    in place (section 2.5), so an image that a client rewrites keeps growing;
    this reclaims that space. The whole image is verified first and the result
    is verified before it replaces anything (it is written to a temporary file
    beside the target, so that needs room for one more copy). Returns the
    number of bytes reclaimed."""
    image = pathlib.Path(image)
    target = pathlib.Path(out) if out else image
    h, gen, blobs = verify(image)
    data_end = h['data_offset'] + h['sector_count'] * h['sector_size']
    entries, off = [], (data_end + ALIGN - 1) // ALIGN * ALIGN
    placed = {}
    for tag, old, n, c in sorted(blobs, key=lambda b: b[1]):
        placed[tag] = off
        off = (off + n + ALIGN - 1) // ALIGN * ALIGN
    entries = [(tag, placed[tag], n, c) for tag, _, n, c in blobs]
    new_size = max([o + n for _, o, n, _ in entries], default=data_end)
    old_size = image.stat().st_size
    if out is None and new_size >= old_size:
        return 0
    tmp = target.with_name(target.name + '.compact-tmp')
    try:
        with open(image, 'rb') as src, open(tmp, 'wb') as dst:
            dst.write(src.read(DIR_A))                       # header and tables, unchanged
            dst.write(directory_bytes(gen + 1, entries).ljust(0x1000, b'\0'))
            dst.write(b'\0' * 0x1000)                         # copy B: invalid until the next write
            src.seek(DIR_B + 0x1000)
            left = data_end - (DIR_B + 0x1000)
            while left:
                chunk = src.read(min(left, 1 << 20))
                if not chunk:
                    raise DiscError('image shorter than its sector data')
                dst.write(chunk)
                left -= len(chunk)
            for tag, o, n, _ in sorted(entries, key=lambda e: e[1]):
                dst.write(b'\0' * (o - dst.tell()))
                dst.write(get_blob(src, tag))
            dst.flush()
            os.fsync(dst.fileno())
        _, _, check = verify(tmp)
        with open(image, 'rb') as a, open(tmp, 'rb') as b:
            if sorted(t for t, *_ in check) != sorted(t for t, *_ in blobs) or \
                    any(get_blob(a, t) != get_blob(b, t) for t, *_ in blobs):
                raise DiscError('compacted blobs differ from the original')
        os.replace(tmp, target)
    finally:
        if tmp.exists():
            tmp.unlink()
    return old_size - new_size


def info(image):
    h, gen, blobs = verify(image)
    print('sectors %d x %d, lead-out LBA %d, %d subchannel Q entries' % (
        h['sector_count'], h['sector_size'], h['sector_count'], len(h['subq'])))
    for t in h['tracks']:
        print('  track %02d %-5s INDEX 00 %7d  INDEX 01 %7d' % (t['number'], ('AUDIO', 'MODE1', 'MODE2')[t['type']],
                                                              t['lba0'], t['lba1']))
    print('directory generation %d' % gen)
    with open(image, 'rb') as f:
        for tag, off, n, c in blobs:
            extra = ''
            if tag in (b'GMID', b'NAME'):
                extra = ' ' + get_blob(f, tag).decode('utf-8', 'replace')
            elif tag in (b'PEXE', b'UEXE'):
                extra = ' %d programs' % struct.unpack_from('<I', get_blob(f, tag))
            print('  blob %r at %#x, %d bytes%s' % (tag.decode('ascii'), off, n, extra))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('pack'); p.add_argument('cue'); p.add_argument('-o', '--out')
    p = sub.add_parser('unpack'); p.add_argument('image'); p.add_argument('-o', '--out', required=True)
    p = sub.add_parser('verify'); p.add_argument('image')
    p = sub.add_parser('info'); p.add_argument('image')
    p = sub.add_parser('put'); p.add_argument('image'); p.add_argument('tag'); p.add_argument('file')
    p = sub.add_parser('get'); p.add_argument('image'); p.add_argument('tag'); p.add_argument('file')
    p = sub.add_parser('compact'); p.add_argument('image'); p.add_argument('-o', '--out')
    p = sub.add_parser('programs'); p.add_argument('image')
    a = ap.parse_args(argv)
    try:
        if a.cmd == 'pack':
            print(pack(a.cue, a.out or pathlib.Path(a.cue).with_suffix('.mmcd'), warn=lambda text: print('Warning: ' + text, file=sys.stderr)))
        elif a.cmd == 'unpack':
            unpack(a.image, a.out)
        elif a.cmd == 'verify':
            verify(a.image)
            print('ok')
        elif a.cmd == 'info':
            info(a.image)
        elif a.cmd == 'put':
            if len(a.tag) > 4:
                raise DiscError('tags have at most 4 characters')
            with open(a.image, 'r+b') as f:
                read_header(f)
                put_blob(f, a.tag, pathlib.Path(a.file).read_bytes())
        elif a.cmd == 'programs':
            with open(a.image, 'r+b') as f:
                for lba, size, inside in put_programs(f):
                    print('LBA %6d  %7d bytes%s' % (lba, size, ', unpacked %d' % inside if inside else ''))
        elif a.cmd == 'compact':
            print('reclaimed %d bytes' % compact(a.image, a.out))
        elif a.cmd == 'get':
            with open(a.image, 'rb') as f:
                b = get_blob(f, a.tag)
            if b is None:
                raise DiscError('no blob %r' % a.tag)
            pathlib.Path(a.file).write_bytes(b)
    except DiscError as e:
        print('mmce_disc: %s' % e, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
