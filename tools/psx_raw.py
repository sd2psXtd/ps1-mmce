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
CALLS = 1500                                        # targets looked at


def load_address(data):
    """Where these bytes go, or None. A vote: every call target minus every place where a function may start."""
    words = struct.unpack('<%dI' % (len(data) // 4), data[:len(data) & ~3])
    targets = sorted({(w & 0x3ffffff) << 2 | 0x80000000 for w in words if w >> 26 == 3})
    starts = [4 * i for i, w in enumerate(words)
              if w >> 15 == 0x27bd << 1 | 1 and i >= 2 and (words[i - 2] == 0x03e00008 or not words[i - 1])]
    votes = collections.Counter()
    for t in targets[::len(targets) // CALLS + 1]:
        votes.update(t - s for s in starts)
    best = votes.most_common(2)
    if not best or best[0][1] < 12 or len(best) > 1 and best[0][1] < 3 * best[1][1]:
        return None
    to = best[0][0]
    return to if not to & 3 and 0x80010000 <= to and to + len(data) <= 0x80200000 else None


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
