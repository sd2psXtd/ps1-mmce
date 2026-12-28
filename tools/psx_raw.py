#!/usr/bin/env python3
"""Programs without a PS-X EXE header: files of a disc that another program loads and jumps to.

  psx_raw.py FILE...     load address and entry of each, if it is one

Some games start a short PS-X EXE that reads the real program from a plain file
(NCAA March Madness, Diablo), or load a part of the game with a film player of its own
(International Cricket Captain 2000). Nothing in the file says where it goes, but
its own code does: the targets of its calls are the starts of its functions, and only one load
address makes them so. Only programs that drive the CD controller themselves
count: they hold the addresses of its registers.
"""
import argparse
import collections
import pathlib
import struct
import sys

LEAST, MOST = 4096, 0x1f0000                        # bytes of such a file
REGISTERS = tuple(struct.pack('<4I', *r) for r in (
    (0x1f801800, 0x1f801801, 0x1f801802, 0x1f801803), (0x1f801800, 0x1f801803, 0x1f801020, 0x1f801801)))
CLEAR_BSS = struct.pack('<2I', 0xac400000, 0x24420004)   # sw zero,(v0); addiu v0,v0,4
GAP = 0x4000                                        # bytes between two functions of a part that its own calls lead to
CALLS = 1500                                        # targets looked at


def functions(data):
    """(call targets, offsets where a function may start)"""
    words = struct.unpack('<%dI' % (len(data) // 4), data[:len(data) & ~3])
    return sorted({(w & 0x3ffffff) << 2 | 0x80000000 for w in words if w >> 26 == 3}), \
        [4 * i for i, w in enumerate(words)
         if w >> 15 == 0x27bd << 1 | 1 and i >= 2 and (words[i - 2] == 0x03e00008 or not words[i - 1])]


def tables(data):
    """Offsets of the tables of the CD controller's registers."""
    found = []
    for r in REGISTERS:
        at = data.find(r)
        while at >= 0:
            if not at & 3:
                found.append(at)
            at = data.find(r, at + 4)
    return found


def refers(data, address):
    """Does an instruction pair in here make this address, or load what is there?"""
    high, low = address + 0x8000 >> 16 & 0xffff, address & 0xffff
    words = struct.unpack('<%dI' % (len(data) // 4), data[:len(data) & ~3])
    for i, w in enumerate(words):
        if w & 0xffff == low and w >> 26 in (9, 0x23, 0x24, 0x28):      # addiu, lw, lbu, sb
            base = w >> 21 & 31
            if any(x >> 16 == 0x3c00 | base and x & 0xffff == high for x in words[max(0, i - 8):i]):
                return True
    return False


def load_address(data):
    """Where these bytes go, or None. A vote: every call target minus every place where a function may start."""
    targets, starts = functions(data)
    votes = collections.Counter()
    for t in targets[::len(targets) // CALLS + 1]:
        votes.update(t - s for s in starts)
    best = votes.most_common(2)
    if not best:
        return None
    to, most = best[0]
    other = best[1][1] if len(best) > 1 else 0
    # With few calls the code has to use the table of registers there too.
    if most < 3 * other or most < 12 and (most < 6 or not any(refers(data, to + at) for at in tables(data)[:16])):
        return None
    return to if not to & 3 and 0x80010000 <= to and to + len(data) <= 0x80200000 else None


def part(data, table):
    """(first byte, end, load address of the first byte) of the program that the register table at `table` belongs to, in a
    file with much else, or None: as much of it as its own calls lead to."""
    near = [at for at in tables(data) if 0 <= at - table < GAP]     # a CD library has more than one, often side by side
    targets, starts = functions(data)
    votes = collections.Counter()
    for t in targets[::len(targets) // CALLS + 1]:
        votes.update(t - s for s in starts)
    known = set(targets)
    for to, n in votes.most_common(16):
        if n >= 8 and not to & 3 and any(refers(data, to + at) for at in near):
            called = [s for s in starts if to + s in known]
            # what lies far from the rest is there by chance
            first = last = min(called, key=lambda s: abs(s - table))
            for s in sorted((s for s in called if s < first), reverse=True):
                if first - s > GAP:
                    break
                first = s
            for s in sorted(s for s in called if s > last):
                if s - last > GAP:
                    break
                last = s
            end = data.find(struct.pack('<I', 0x03e00008), last)
            first, end = min(first, table) & ~2047, max(end + 8, table + 128) + 2047 & ~2047
            end = min(end, len(data))
            if 0x80010000 <= to + first and to + end <= 0x80200000:
                return first, end, to + first
    return None


def entry(data, to):
    """The start-up code: the loop that clears the variables, with its two addresses before it. 0: none."""
    at = data.find(CLEAR_BSS)
    while at >= 0:
        if at >= 16 and not at & 3:
            w = struct.unpack_from('<4I', data, at - 16)
            if [x >> 16 for x in w] == [0x3c02, 0x2442, 0x3c03, 0x2463]:
                start, end = (((w[i] << 16) + (w[i + 1] & 0xffff ^ 0x8000) - 0x8000) & 0xffffffff for i in (0, 2))
                if to < start <= end <= 0x80200000:
                    return to + at - 16
        at = data.find(CLEAR_BSS, at + 4)
    return 0


def called(exe, data, to, start):
    """Where the program `exe` (with its header) calls this one, if that is one function of it: not all of them have it run
    its start-up code (`start`) first. Else None."""
    at, size = struct.unpack_from('<2I', exe, 0x18)
    words = struct.unpack_from('<%dI' % (min(size, len(exe) - 2048) // 4), exe, 2048)

    def function(code, base, a):
        a -= base
        return 8 <= a < len(code) - 4 and struct.unpack_from('<I', code, a)[0] >> 15 == 0x27bd << 1 | 1 and \
            struct.unpack_from('<2I', code, a - 8)[0] in (0x03e00008, 0)
    found = set()
    for i, w in enumerate(words):
        if to <= at + 4 * i < to + len(data):
            continue                                    # this goes when the other one comes
        if w >> 26 == 3:
            target = (w & 0x3ffffff) << 2 | 0x80000000
        elif w & 0xfc1fffff == 0x0000f809 and i >= 2 and words[i - 2] >> 16 == 0x3c00 | w >> 21 & 31 and \
                words[i - 1] >> 16 in (0x3400 | (w >> 21 & 31) * 33, 0x2400 | (w >> 21 & 31) * 33):
            low = words[i - 1] & 0xffff
            target = (words[i - 2] << 16) + (low if words[i - 1] >> 28 == 3 else (low ^ 0x8000) - 0x8000) & 0xffffffff
        else:
            continue
        if target == start:
            return None
        if to <= target < to + len(data) and function(data, to, target) and not function(exe[2048:], at, target):
            found.add(target)
    return found.pop() if len(found) == 1 else None


def program(data):
    """(load address, entry or 0), or None."""
    if not LEAST <= len(data) <= MOST or data[:8] == b'PS-X EXE' or not any(r in data for r in REGISTERS):
        return None
    to = load_address(data)
    return (to, entry(data, to)) if to else None


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('files', nargs='+', type=pathlib.Path)
    for path in p.parse_args().files:
        found = program(path.read_bytes())
        print(path, 'loads at %08x, entry %08x' % found if found else 'no program')


if __name__ == '__main__':
    sys.exit(main())
