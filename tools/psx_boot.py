#!/usr/bin/env python3
"""Discs whose boot program is only a loader: the program it starts.

Some games (Rollcage, NBA Live, ATV Quad Power Racing, ...) boot a short PS-X EXE that reads the real program
from an archive file, unpacks it perhaps, and jumps to it. Nothing on the disc says where that program is, where it goes and
where it begins. run() finds out by running the boot program on a model of the console, with the sectors of the image, until
a program with a CD library of its own has been entered.

The model has what such a loader needs: the CPU of psx_unpack.py with interrupts, the BIOS calls, the CD controller and DMA.
Drawing, sound and films are done at once and leave nothing behind; no controller and no memory card is plugged in. Time is
counted in instructions, and a sector takes much less of it than on a console.
"""
import functools
import struct

import psx_unpack
from psx_unpack import M, RAM, Stop, cd_words, s32

FRAME = 60_000                  # instructions between two VBlanks
ANSWER, SECOND, SECTOR = 1500, 6000, 6000   # until a CD command is answered, answered again, the next sector comes
AFTER = 40_000_000              # instructions a program found may run on to show that it is a loader too
START = 3_000_000               # and a big one, which is no loader, to come to InitHeap
LIMIT = 400_000_000
LEANS = 16                      # so many functions of the loader called: no accident
STUCK = 120                     # frames in one interrupt: it does not end any more
QUIET = 1500                    # frames without a word from the CD drive: the loader waits for a button, or for good
FIRST = 200_000_000             # instructions until the loader hands a program to Exec
RUNS = 200_000_000, 600_000_000 # and those that program gets to come to its end by itself
PLAYED = 400_000_000             # and with a controller, until something new is started
BUTTONS = 0x4000, 0x0008, 0x4000, 0x4000, 0x0040, 0x4000    # what is pressed there, one after the other: cross, start, ..., down
AGAIN = 3                       # so often a loader may start what is known: it does nothing else
BIG = 0x38000                   # a program of this size is the game, no loader and no film player (the smallest one seen has 242 KiB)
BACK, EXEC_BACK = 0x200, 0x204  # where a call from the model returns to
GPU_READY = 0x1c002000
DATA = 0x10000                  # this much above the stack is data


def image_sum(data):
    """pv2_image_sum (patcher_v2, payload/starter.h): by it the client knows the program when it is started."""
    s = 0
    for w, in struct.iter_unpack('<I', data): s = ((s << 5 | s >> 27) + w) & M
    return s


class Leave(Exception):
    """ReturnFromException."""


def bcd(n):
    return n // 10 << 4 | n % 10


class Console(psx_unpack.Machine):
    def __init__(self, exe, sector, tracks=(0,), leadout=330000, region=b'SCEA', files=None):
        """sector(lba): 2352 bytes, or None. files: {name: (LBA, bytes)}."""
        super().__init__(exe)
        self.sector, self.tracks, self.leadout, self.region, self.files = sector, tracks, leadout, region, files or {}
        self.io = {}
        self.istat = self.imask = self.dicr = self.frame = 0
        self.zero = 0               # the line at which counter 1 was 0
        self.due = self.vblank = FRAME
        self.until = self.limit = 0
        self.cop2 = [0] * 64
        # the CD drive
        self.index = self.flag = self.mode = self.at = 0
        self.enable = 31            # as the BIOS leaves it: the oldest libraries do not set it
        self.params, self.answer, self.queue, self.fifo, self.filter = [], b'', [], b'', (0, 0)
        self.target = None          # sector that Setloc named
        self.reading = None         # when the next sector comes
        self.buffer = self.fifo_from = None
        self.stat = 2
        self.reads = {}             # RAM address of a block of sector data: (LBA, its first byte in the sector, bytes)
        # a controller in port 1, if it is plugged in: all that a transfer has got so far, the byte that came last, when the next interrupt comes
        self.plugged, self.sent, self.received, self.acknowledge = False, None, None, None
        self.pad_buffer = None      # (address, bytes) for the BIOS to put it, or (address, 0) for the oldest library
        # the BIOS
        self.hook = 0
        self.chains = [[], [], [], []]
        self.events, self.threads, self.now = [], [None] * 8, 0
        self.ack = [1, 1, 1, 1]     # timers 0-2, VBlank
        self.pads, self.pad_ack = 0, 1
        self.heap, self.seed = [], 0        # [address, bytes, free] of each block, one behind the other
        self.handles, self.depth, self.chain, self.saved = {}, 0, False, []
        self.pace = SECTOR
        self.inside = None          # frames in the interrupt that is being handled, if someone wants to know when one does not end
        self.stuck = False          # that was the case
        self.heard = 0              # the last frame with a word from the CD drive
        self.own, self.size = struct.unpack_from('<2I', exe, 0x18)       # where the loader itself is
        self.own &= RAM - 1
        self.handed = None          # programs given to the BIOS's Exec, if someone wants to know: {key: PS-X EXE}
        self.first, self.last = None, None          # the sectors read one after the other until now
        self.execs = []             # what these were, the instructions so far and the key, at each Exec
        self.taken = None           # the last sector that a program has read out of the drive's buffer
        self.swap = None            # (address, bytes, others): these are put there as soon as there are the first ones
        self.rest = None            # (sector, bytes): these are put behind it in memory, as if the program had read on
        self.found, self.entered = [], None         # (where it is on the disc, program) of each with a CD library; registers of the last
        for table, at, count in ((0xa0, 0x200 + 0x600, 0xc0), (0xb0, 0xb00, 0x60), (0xc0, 0xe00, 0x20)):
            for i in range(count):
                stub = 0x1000 + (table - 0xa0) * 0x100 + 16 * i
                struct.pack_into('<4I', self.mem, stub, 0x240a0000 | table, 0x01400008, 0x24090000 | i, 0)
                struct.pack_into('<I', self.mem, at + 4 * i, stub)
        # C(06h), the exception handler: Sony's libraries take an address out of two of its instructions, and put code of their own there
        struct.pack_into('<I', self.mem, 0xe00 + 4 * 6, 0x4000)
        struct.pack_into('<2I', self.mem, 0x4070, 0x3c1a0000, 0x275a4800)      # lui k0,0; addiu k0,k0,0x4800

    # ---- instructions the unpackers do not have ----
    def operation(self, w, pc):
        op, rs, rt = w >> 26, w >> 21 & 31, w >> 16 & 31
        se = (w & 0xffff) - (0x10000 if w & 0x8000 else 0)
        S, T = ('r[%d]' % rs if rs else '0'), ('r[%d]' % rt if rt else '0')
        if op == 16 and rs == 4 and w >> 11 & 31 == 12:
            return 'm.sr=%s;m.until=0' % T
        if op == 18:                # no geometry: the registers only keep what is written
            at = (w >> 11 & 31) + (32 if rs & 2 else 0)
            if rs in (0, 2): return 'r[%d]=m.cop2[%d]' % (rt, at) if rt else ''
            if rs in (4, 6): return 'm.cop2[%d]=%s' % (at, T)
            return ''
        if op == 50: return 'm.cop2[%d]=m.load((%s+%d)&M,4)' % (rt, S, se)
        if op == 58: return 'm.store((%s+%d)&M,4,m.cop2[%d])' % (S, se, rt)
        text = super().operation(w, pc)
        if rs == 29 and op in (32, 33, 35, 36, 37, 40, 41, 43):   # the stack often is in a mirror of the RAM
            text = text.replace('p=a&0x1fffffff\n', 'p=a&0x1fffffff\nif p<0x800000:p&=0x1fffff\n', 1)
        return text

    def enter(self, pc, size):
        """Is a program with a CD library of its own started? Then see for a while whether it is a loader too."""
        if self.depth or self.handed is not None: return
        before = len(self.stages)
        super().enter(pc, size)
        if len(self.stages) > before:
            stage = self.stages.pop()
            inside = self.image(stage)
            if inside and not self.leans(inside, stage[3]) and cd_words(self.new(inside, stage[3])):
                found = self.read_from(pc), inside
                if any(found[0] == old[0] and (found[0] or inside[2048:len(old[1])] == old[1][2048:]) for old in self.found): raise Stop('again')
                self.found.append(found)
                self.entered = list(self.r)
                self.limit = min(self.limit, self.steps + (AFTER if len(inside) <= BIG else START))

    def image(self, stage):
        """The program as a PS-X EXE. The stack is not part of it; its arguments are set by a few instructions before it."""
        pc, r, now, before = stage
        stack = end = r[29] & RAM - 1 & ~2047
        if stack > pc & RAM - 1:
            # Data the loader put right above the stack belongs to the program (V.I.P. has its models there).
            while end < (self.own if self.own > stack else RAM) and now[end:end + 2048] != before[end:end + 2048]: end += 2048
            data = now[:end]
            now = now[:stack] + before[stack:]
        inside = psx_unpack.program((pc, r, now, before))
        if inside and end - stack >= DATA:
            lo, = struct.unpack_from('<I', inside, 0x18)
            inside = inside[:0x1c] + struct.pack('<I', end - (lo & RAM - 1)) + inside[0x20:2048] + data[lo & RAM - 1:]
        if not inside or not any(r[4:6]): return inside
        lo, size = struct.unpack_from('<2I', inside, 0x18)
        if lo & RAM - 1 < 0x10800: return inside
        start = [y for i in (4, 5) for y in (0x3c000000 | i << 16 | r[i] >> 16, 0x34000000 | i << 21 | i << 16 | r[i] & 0xffff)]
        start += [0x08000000 | pc >> 2 & 0x3ffffff, 0]
        head = bytearray(inside[:2048])
        struct.pack_into('<I', head, 0x10, lo - 2048)
        struct.pack_into('<2I', head, 0x18, lo - 2048, size + 2048)
        return bytes(head) + struct.pack('<6I', *start).ljust(2048, b'\0') + inside[2048:]

    def new(self, inside, before):
        """The program without what is still the loader's. A part that lies right behind the loader takes the pages with the
        loader's variables along, and with them the tables of a CD library that is the loader's (Dexter's Laboratory)."""
        lo = struct.unpack_from('<I', inside, 0x18)[0] & RAM - 1
        new = bytearray(inside)
        for p in range(max(lo, self.own), min(lo + len(inside) - 2048, self.own + self.size), 4):
            at = 2048 + p - lo
            if new[at:at + 4] == before[p:p + 4]: new[at:at + 4] = bytes(4)
        return bytes(new)

    def leans(self, inside, before):
        """Does the program call functions of the loader? Then the loader is the boot program for good, with the CD library, and this
        is a part of the game that it has decoded (Silent Hill): no program that could run without it."""
        lo = struct.unpack_from('<I', inside, 0x18)[0] & RAM - 1
        code = struct.unpack('<%dI' % (len(inside) // 4 - 512), inside[2048:len(inside) & ~3])
        called = {(w & 0x3ffffff) << 2 for w in set(code) if w >> 26 == 3}
        def begins(at):             # after the end of another one: data may look like calls too (Sydney 2000)
            at -= 8
            for k in range(4):
                if self.mem[at:at + 4] == b'\x08\0\xe0\x03': return True
                if any(self.mem[at + 4:at + 8]): return False
                at -= 4
            return False
        return sum(self.own + 16 < at < min(lo, self.own + self.size) and self.mem[at:at + 8] == before[at:at + 8] and
                   begins(at) for at in called) >= LEANS

    def trim(self, heap, size):
        """The program just entered has cleared its variables and gives this memory to its heap: whatever its loader left there
        is not part of it, nor what is above, in its stack."""
        raw, inside = self.found[-1]
        lo, n = struct.unpack_from('<2I', inside, 0x18)
        end = heap - lo & RAM - 1
        keep = end + 2047 & ~2047
        if keep < n:
            if n > keep + size and not heap + size & RAM - 1 <= self.r[29] & RAM - 1 >= lo + n & RAM - 1: return
            n = keep
        lo &= RAM - 1
        for at in range(n - 2048, 0, -2048):
            was = inside[2048 + at:4096 + at]
            if any(x and x == y for x, y in zip(self.mem[lo + at:lo + min(at + 2048, end - 8)], was)): break      # something it was loaded with
            if any(was): n = at
        inside = bytearray(inside[:2048 + n])
        struct.pack_into('<I', inside, 0x1c, n)
        self.found[-1] = raw, bytes(inside)

    def read_from(self, pc):
        """(LBA, bytes, address, entry) of the sectors around pc that are in memory as they are on the disc, or None."""
        entry, runs = pc & RAM - 1, []
        for to, (lba, first, size) in sorted(self.reads.items()):
            raw = self.sector(lba)
            if raw is None or self.mem[to:to + size] != raw[first:first + size]: continue
            at = lba * 2048 + first - (24 if raw[15] == 2 else 16)
            if runs and runs[-1][1] - runs[-1][0] == at - to and to <= runs[-1][2]: runs[-1][2] = max(runs[-1][2], to + size)
            else: runs.append([to, at, to + size])
        for to, at, end in runs:
            if to <= entry < end and not at % 2048: return at // 2048, end - to, to | pc & 0xe0000000, pc

    # ---- registers of the hardware ----
    def outside(self, a, n, v=None):
        p = a & 0x1fffffff
        if v is None:
            if p >> 2 == 0x1f801800 >> 2:
                v = 0
                for i in range(n): v |= self.cd_load(p + i if n == 1 else p) << 8 * i
                return v
            if 0x1f801000 <= p < 0x1f803000:
                return self.register(p & ~3) >> 8 * (p & 3) & (1 << 8 * n) - 1
            if 0x1f000000 <= p < 0x1f800000: return (1 << 8 * n) - 1    # nothing in the port
            if 0x1fc00000 <= p < 0x1fc80000: return 0
            raise Stop('access to %08x' % a)
        if p >> 2 == 0x1f801800 >> 2:
            for i in range(n): self.cd_store(p + i, v >> 8 * i & 0xff)
        elif 0x1f801000 <= p < 0x1f803000:
            shift, mask = 8 * (p & 3), (1 << 8 * n) - 1
            self.set_register(p & ~3, (v & mask) << shift, mask << shift)
        elif not 0x1f000000 <= p < 0x1f800000:
            raise Stop('access to %08x' % a)

    def register(self, p):
        if p == 0x1f801070: return self.istat
        if p == 0x1f801074: return self.imask
        if p == 0x1f8010f4: return self.dicr | (0x80000000 if self.dicr & 0x8000 or self.dicr & 0x800000 and self.dicr >> 24 & 0x7f else 0)
        if p == 0x1f801814: return GPU_READY | (self.frame & 1) << 31
        if p in (0x1f801810, 0x1f801820, 0x1f801824): return 0
        if p in (0x1f801100, 0x1f801110, 0x1f801120):
            if p != 0x1f801110: return self.steps * 2 & 0xffff
            if self.io.get(0x1f801114, 0) & 7 in (3, 5): return self.line() % 263       # begins again at each VBlank
            return self.line() - self.zero & 0xffff
        if p == 0x1f801040 and self.plugged:
            v, self.received = self.received, None
            return 0xffffff00 | (0xff if v is None else v)
        if p == 0x1f801044 and self.plugged: return 5 | (self.received is not None) << 1
        if p == 0x1f801040: return 0xffffffff
        if p == 0x1f801044: return 7
        if p == 0x1f801dac: return self.io.get(p, 0) & 0xffff | (self.io.get(0x1f801da8, 0) >> 16 & 0x3f) << 16
        return self.io.get(p, 0)

    def line(self):
        """Lines since the start. Counter 1 counts them over many pictures (Porsche Challenge waits for 450 with VSync(1))."""
        return self.frame * 263 + (FRAME - max(self.vblank - self.steps, 0)) * 263 // FRAME

    def set_register(self, p, v, mask):
        if p == 0x1f801070: self.istat &= v | ~mask
        elif p == 0x1f801074:
            self.imask = self.imask & ~mask | v
            self.until = 0
        elif p == 0x1f8010f4:
            self.dicr = (self.dicr & ~mask | v) & 0xffffff | self.dicr & 0x7f000000 & ~v
        elif p == 0x1f801040 and self.plugged: self.serial(v & 0xff)
        else:
            if p == 0x1f801110: self.zero = self.line() - (v & 0xffff)
            if p == 0x1f801114: self.zero = self.line()
            self.io[p] = self.io.get(p, 0) & ~mask | v
            if p == 0x1f801048 and not self.io[p] & 0x20000: self.sent = None      # not selected
            if 0x1f801080 <= p < 0x1f8010f0 and p & 15 == 8 and v & 0x01000000:
                self.dma(p >> 4 & 7, v)
                self.io[p] &= ~0x11000000

    def dma(self, channel, control):
        p = 0x1f801080 + 16 * channel
        to, size = self.io.get(p, 0) & 0x1ffffc, self.io.get(p + 4, 0)
        words = (size & 0xffff or 0x10000) * (1 if channel in (3, 6) and not size >> 16 or channel == 6 else size >> 16 or 1)
        if channel == 3 and not control & 1:
            data = self.fifo[:4 * words]
            self.fifo = self.fifo[4 * words:]
            if self.fifo_from and data:
                self.reads[to] = self.fifo_from[0], self.fifo_from[1], len(data)
                self.taken, at = self.fifo_from = self.fifo_from[0], self.fifo_from[1] + len(data)
                if self.rest and self.taken == self.rest[0] and at >= 2072: data += self.rest[1]
            self.put(to, data)
        elif channel == 1 or channel == 2 and not control & 1:      # films and what is on the screen are black
            self.put(to, bytes(min(4 * words, RAM - to)))
        elif channel == 6:
            for i in range(min(words, to // 4 + 1)):
                self.put(to - 4 * i, struct.pack('<I', 0xffffff if i == words - 1 else (to - 4 * i - 4) & 0xffffff))
        if self.dicr >> 16 + channel & 1:
            self.dicr |= 1 << 24 + channel
            if self.dicr & 0x800000: self.interrupts(8)

    def put(self, to, data):
        data = data[:RAM - to]
        self.mem[to:to + len(data)] = data
        for page in range(to >> 10, (to + len(data) - 1 >> 10) + 1 if data else 0):
            for b in self.pages.pop(page, ()):
                self.blocks.pop(b, None)

    def interrupts(self, bits):
        self.istat |= bits
        self.until = 0

    # ---- the CD drive ----
    def buttons(self):
        """Of the controller now, 0: pressed. For 20 frames of 90."""
        return 0xffff ^ (BUTTONS[self.frame // 90 % len(BUTTONS)] if self.frame % 90 < 20 else 0)

    def serial(self, v):
        """A byte to the port that is selected: a digital controller in the first one answers."""
        self.received = 0xff
        control = self.io.get(0x1f801048, 0) >> 16
        if control & 0x2002 != 2: return
        n = 0 if self.sent is None else self.sent
        self.sent = 99                                  # nobody answers any more
        if v != (1, 0x42)[n] if n < 2 else n > 4: return
        self.received = (0xff, 0x41, 0x5a, self.buttons() & 0xff, self.buttons() >> 8)[n]
        if n < 4: self.sent, self.acknowledge = n + 1, self.steps + 300
        self.plan()

    def cd_load(self, p):
        p &= 3
        if p == 0:
            return self.index | 0x18 | (0x20 if self.answer else 0) | (0x40 if self.fifo else 0)
        if p == 1:
            v, self.answer = (self.answer[0], self.answer[1:]) if self.answer else (0, b'')
            return v
        if p == 2:
            v, self.fifo = (self.fifo[0], self.fifo[1:]) if self.fifo else (0, b'')
            return v
        return 0xe0 | (self.flag if self.index & 1 else self.enable)

    def cd_store(self, p, v):
        p &= 3
        if p == 0: self.index = v & 3
        elif p == 1 and self.index == 0: self.command(v)
        elif p == 2 and self.index == 0: self.params.append(v)
        elif p == 2 and self.index == 1: self.enable = v & 31
        elif p == 3 and self.index == 0:
            if v & 0x80:
                if not self.fifo and self.buffer:
                    lba, raw = self.buffer
                    first, size = (12, 2340) if self.mode & 0x20 else (24 if raw[15] == 2 else 16, 2048)
                    self.fifo, self.fifo_from = raw[first:first + size], (lba, first)
            else: self.fifo = b''
        elif p == 3 and self.index == 1:
            self.flag &= ~v & 7
            if v & 0x40: self.params = []
            # A sector that is late does not take the place of the last one before the program has fetched that (The Mission).
            if self.reading is not None: self.reading = max(self.reading, self.steps + self.pace // 2)
            self.plan()

    def reply(self, after, kind, data):
        self.queue.append((self.steps + after, kind, bytes(data)))
        self.plan()

    def command(self, c):
        p, self.params = self.params, []
        def lba(): return ((p[0] >> 4) * 10 + (p[0] & 15)) * 4500 + ((p[1] >> 4) * 10 + (p[1] & 15)) * 75 + (p[2] >> 4) * 10 + (p[2] & 15) - 150
        def place(n): return bytes((bcd(n // 4500), bcd(n // 75 % 60), bcd(n % 75)))
        two, one = None, None
        if c == 1: pass
        elif c == 2 and len(p) >= 3: self.target = lba()
        elif c in (3, 6, 0x1b):
            if self.target is not None: self.at, self.target = self.target, None
            self.stat = 0x82 if c == 3 else 0x22
            self.reading = None if c == 3 else self.steps + ANSWER + self.pace
        elif c in (8, 9, 10, 0x1c):
            one = [self.stat]
            self.reading, self.stat, two = None, 0 if c == 8 else 2, True
            if c in (10, 0x1c): self.mode = 0x20
        elif c == 0xd: self.filter = tuple(p[:2])
        elif c == 0xe and p: self.mode = p[0]
        elif c == 0xf: one = [self.stat, self.mode, 0, *self.filter]
        elif c == 0x10: one = self.buffer[1][12:20] if self.buffer else None
        elif c == 0x11:
            t = max(i for i, x in enumerate(self.tracks) if x <= max(self.at, 0))
            one = bytes((bcd(t + 1), 1)) + place(max(self.at - self.tracks[t], 0)) + place(self.at + 150)
        elif c == 0x13: one = [self.stat, 1, bcd(len(self.tracks))]
        elif c == 0x14:
            t = (p[0] >> 4) * 10 + (p[0] & 15) if p else 0
            one = bytes((self.stat,)) + place((self.leadout if not t else self.tracks[min(t, len(self.tracks)) - 1]) + 150)[:2]
        elif c in (0x15, 0x16):
            if self.target is not None: self.at, self.target = self.target, None
            self.reading, self.stat, two = None, 2, True
        elif c == 0x19: one = b'\x94\x09\x19\xc0'
        elif c == 0x1a: two = b'\x02\x00\x20\x00' + self.region
        elif c in (7, 0x12, 0x1e): two = True
        self.queue = [q for q in self.queue if q[1] != 1]
        self.reply(ANSWER, 3, one or [self.stat])
        if two: self.reply(SECOND, 2, [self.stat] if two is True else two)

    def plan(self):
        """When the drive has something to say next: never before the last word was heard."""
        self.due = self.vblank
        if not self.flag:
            if self.queue: self.due = min(self.due, max(self.queue[0][0], self.steps + 200))
            elif self.reading is not None: self.due = min(self.due, max(self.reading, self.steps + 200))
        if self.acknowledge: self.due = min(self.due, self.acknowledge)
        self.until = 0

    def say(self, kind, data):
        self.heard = self.frame
        self.flag, self.answer = kind, bytes(data)
        if self.enable & kind: self.interrupts(4)

    def came(self, lba):
        if self.first is None or not self.first <= lba <= self.last + 1: self.first = lba
        self.last = lba

    def put_swap(self):
        if self.swap and self.mem.startswith(self.swap[1], self.swap[0]):
            self.mem[self.swap[0]:self.swap[0] + len(self.swap[2])] = self.swap[2]
            self.swap = None

    def exchange(self, first, last, other, end):
        """The drive reads the sectors from `other` on in place of these. What is more of them, up to `end`, comes with the last one."""
        sector, there = self.sector, other + last + 1 - first
        def exchanged(lba):
            raw = sector(lba)
            return raw[:16] + sector(lba - first + other)[16:] if first <= lba <= last else raw
        self.sector = exchanged
        self.rest = last, b''.join(sector(lba)[24:2072] for lba in range(there, end))

    def tick(self):
        if self.acknowledge and self.steps >= self.acknowledge:
            self.acknowledge = None
            self.interrupts(0x80)
        if self.steps >= self.vblank:
            self.vblank = self.steps + FRAME
            self.frame += 1
            if self.frame - self.heard > QUIET: raise Stop('waits')
            if self.inside is not None:
                self.inside = self.inside + 1 if self.depth else 0
                if self.inside > STUCK:
                    self.stuck = True
                    raise Stop('an interrupt that does not end')
            self.put_swap()
            if self.plugged and self.pads and self.pad_buffer:
                at, size = self.pad_buffer
                b = self.buttons()
                if not size: self.store(at, 4, 0xffff0000 | b >> 8 | (b & 0xff) << 8)
                else:
                    for i, v in enumerate((0, 0x41, b & 0xff, b >> 8)[:size]): self.store(at + i, 1, v)
            self.interrupts(1)
        if not self.flag:
            if self.queue:
                if self.steps >= self.queue[0][0]: self.say(*self.queue.pop(0)[1:])
            elif self.reading is not None and self.steps >= self.reading:
                raw = self.sector(self.at) if self.at < self.leadout else None
                self.reading = self.steps + self.pace
                if raw is None:
                    self.reading, self.stat = None, 2
                    self.say(5, [3, 4])
                else:
                    self.at += 1
                    sound = raw[15] == 2 and raw[18] & 0x44 == 0x44
                    if not (sound and self.mode & 0x40) and not (self.mode & 8 and sound and tuple(raw[16:18]) != self.filter):
                        self.buffer = self.at - 1, raw
                        self.came(self.at - 1)
                        self.say(1, [self.stat])
        self.plan()

    # ---- interrupts and threads ----
    def interrupt(self, pc):
        r = self.r
        self.threads[self.now] = [list(r), pc, self.sr]
        self.sr = self.sr & ~0x3f | self.sr << 2 & 0x3c
        self.depth, self.chain = 1, True
        try:
            r[29] = 0x8000eff0
            for chain in self.chains:
                for item in list(chain):
                    second, first = self.load(item + 4, 4), self.load(item + 8, 4)
                    v = self.call(first) if first else 0
                    if v and second: self.call(second, v)
            active = self.istat & self.imask
            for bit, i in (1, 3), (0x10, 0), (0x20, 1), (0x40, 2):
                if active & bit:
                    self.deliver(0xf2000000 + i, 2)
                    if self.ack[i]: self.istat &= ~bit
            if active & 1 and self.pads and self.pad_ack: self.istat &= ~1
            for bit, i in (1, 1), (2, 2), (4, 3), (8, 4), (0x10, 5), (0x20, 6), (0x40, 6), (0x80, 8), (0x200, 9):
                if active & bit: self.deliver(0xf0000000 + i, 0x1000)
            if not self.hook:
                self.istat &= ~active
                return self.leave()
            return self.jump(self.hook, 1)
        except Leave:
            return self.leave()
        finally:
            self.chain = False

    def leave(self):
        saved = self.threads[self.now]
        if saved is None: raise Stop('return from no exception')
        self.r[:], pc, self.sr = saved[0], saved[1], saved[2]
        self.depth = 0
        self.until = 0
        return pc

    def jump(self, buffer, value):
        """longjmp"""
        w = [self.load(buffer + 4 * i, 4) for i in range(12)]
        self.r[29], self.r[30], self.r[16:24], self.r[28], self.r[2] = w[1], w[2], w[3:11], w[11], value
        return w[0]

    def call(self, function, *args):
        """Runs a function of the program."""
        r = self.r
        r[4:4 + len(args)] = args
        r[31] = 0x80000000 | BACK
        self.loop(function)
        return r[2]

    def deliver(self, kind, spec):
        for e in self.events:
            if e and e[0] == kind and e[1] == spec and e[4]:
                if e[2] == 0x1000:
                    if e[3]:
                        keep = list(self.r)
                        self.call(e[3])
                        self.r[:] = keep
                else: e[5] = 1

    # ---- the BIOS ----
    def syscall(self):
        f = self.r[4]
        if f == 1:
            self.r[2] = 1 if self.sr & 0x404 == 0x404 or self.sr & 0x401 == 0x401 else 0
            self.sr &= ~0x401
        elif f == 2: self.sr |= 0x401
        elif f == 3: raise Stop('ChangeThreadSubFunction')
        self.until = 0

    def text(self, a):
        out = bytearray()
        while len(out) < 256:
            c = self.load(a + len(out), 1)
            if not c: break
            out.append(c)
        return bytes(out)

    def bios(self, table):
        r, f = self.r, self.r[9] & 0xff
        a = r[4:8]
        r[2], back = self.function(table, f, a), r[31]
        if self.go is not None: back, self.go = self.go, None
        return back
    go = None

    def function(self, table, f, a):
        r, load, store = self.r, self.load, self.store
        if table == 0xa0 and f < 0x0a or table == 0xb0 and 0x32 <= f < 0x3c: return self.file((f - 0x32) if table == 0xb0 else f, a)
        name = NAMES.get((table, f))
        if name == 'memcpy' or name == 'memmove' or name == 'bcopy':
            to, at, n = (a[1], a[0], a[2]) if name == 'bcopy' else a[:3]
            if n < RAM:
                data = bytes(load(at + i, 1) for i in range(n))
                for i in range(n): store(to + i, 1, data[i])
            return a[0]
        if name == 'memset' or name == 'bzero':
            v, n = (a[1], a[2]) if name == 'memset' else (0, a[1])
            for i in range(n if n < RAM else 0): store(a[0] + i, 1, v)
            return a[0]
        if name in ('strcmp', 'strncmp', 'memcmp', 'bcmp'):
            if name[0] == 's': x, y = self.text(a[0]), self.text(a[1])
            else: x, y = (bytes(load(q + i, 1) for i in range(a[2])) for q in a[:2])
            if name == 'strncmp': x, y = x[:a[2]], y[:a[2]]
            return (x > y) - (x < y) & M
        if name in ('strcpy', 'strcat', 'strncpy', 'strncat'):
            x, to = self.text(a[1]) + b'\0', a[0] + (len(self.text(a[0])) if 'cat' in name else 0)
            if name[3] == 'n': x = x[:a[2]] + (b'\0' if 'cat' in name else b'')
            for i, c in enumerate(x): store(to + i, 1, c)
            return a[0]
        if name == 'strlen': return len(self.text(a[0]))
        if name in ('strchr', 'strrchr'):
            x = self.text(a[0]) + b'\0'
            at = x.find(a[1] & 255) if name == 'strchr' else x.rfind(a[1] & 255)
            return a[0] + at if at >= 0 else 0
        if name == 'strstr':
            part = self.text(a[1])
            at = self.text(a[0]).find(part)
            return a[0] + at if at >= 0 and part else 0
        if name in ('toupper', 'tolower'):
            c = chr(a[0] & 255)
            return ord(c.upper() if name == 'toupper' else c.lower()) if c.isascii() else a[0]
        if name == 'atoi':
            x, n = self.text(a[0]).decode('latin-1').strip(), 0
            while n < len(x) and (x[n].isdigit() or not n and x[n] in '+-'): n += 1
            return int(x[:n]) & M if x[:n].strip('+-') else 0
        if name == 'abs': return abs(s32(a[0]))
        if name == 'rand':
            self.seed = self.seed * 0x41c64e6d + 0x3039 & M
            return self.seed >> 16 & 0x7fff
        if name == 'srand': self.seed = a[0]; return 0
        if name == 'setjmp':
            for i, v in enumerate([r[31], r[29], r[30], *r[16:24], r[28]]): store(a[0] + 4 * i, 4, v)
            return 0
        if name == 'longjmp':
            self.go = self.jump(a[0], a[1])
            return a[1]
        if name == 'qsort':
            n, size, function, keep = a[1], a[2], a[3], list(r)
            if n * size >= RAM: raise Stop('qsort')
            item = [bytes(load(a[0] + size * i + k, 1) for k in range(size)) for i in range(n)]
            def compare(x, y):
                for q, b in (0xc000, x), (0xd000, y):
                    for k, c in enumerate(b): self.mem[q + k] = c
                return s32(self.call(function, 0x8000c000, 0x8000d000))
            for k, c in enumerate(b''.join(sorted(item, key=functools.cmp_to_key(compare)))): store(a[0] + k, 1, c)
            r[:] = keep
            return 0
        if name == 'InitHeap':
            self.heap = [[a[0] + 3 & ~3, a[1] & ~3, True]]
            if self.entered:
                self.trim(a[0], a[1])
                if len(self.found[-1][1]) > BIG: raise Stop('program found')
            return 0
        if name in ('malloc', 'calloc'):
            n = a[0] * a[1] if name == 'calloc' else a[0]
            need = (n + 3 & ~3) + 4
            i = next((i for i, (_, size, free) in enumerate(self.heap) if free and size >= need), None)
            if i is None: return 0
            at, size, _ = self.heap[i]
            self.heap[i:i + 1] = [[at, need, False]] + ([[at + need, size - need, True]] if size > need else [])
            store(at, 4, need - 4)                  # its size stands in front of it (The Mission looks there)
            if name == 'calloc':
                for i in range(n): store(at + 4 + i, 1, 0)
            return at + 4
        if name == 'free':                          # used again: a program may count on where the next one comes (Asterix & Obelix)
            for i, block in enumerate(self.heap):
                if block[0] + 4 == a[0]:
                    block[2] = True
                    for k in (i, i - 1):            # one with its free neighbours
                        if 0 <= k < len(self.heap) - 1 and self.heap[k][2] and self.heap[k + 1][2]:
                            self.heap[k][1] += self.heap.pop(k + 1)[1]
                    break
            return 0
        if name == 'GetConf':
            for q, v in zip(a, (16, 4, 0x801fff00)): store(q, 4, v)
            return 0
        if name == 'GetGPUStatus': return self.register(0x1f801814)
        if name == 'Exec':
            pc, gp, _, _, _, _, bss, size, sp, more = (load(a[0] + 4 * i, 4) for i in range(10))
            if self.handed is not None:
                known = self.hand(a[0])
                if len(self.execs) == self.stop: raise Stop('as far as that')
                if known: return 0
            self.saved.append(list(r))
            for i in range(size if size < RAM else 0): store(bss + i, 1, 0)
            if sp: r[29] = r[30] = sp + more & M
            r[4], r[5], r[28], r[31] = a[1], a[2], gp, 0x80000000 | EXEC_BACK
            self.go = pc
            return 1
        if name == 'LoadExec': raise Stop('LoadExec of %s' % self.text(a[0]).decode('latin-1'))
        if name in ('Load', 'LoadTest'):
            f = self.files.get(self.path(a[0]))
            if not f: return 0
            data = self.data(*f)
            if data[:8] != b'PS-X EXE': return 0
            for i in range(0x10, 0x4c): store(a[1] + i - 0x10, 1, data[i])
            if name == 'Load':
                to, n = struct.unpack_from('<2I', data, 0x18)
                self.put(to & RAM - 1, data[2048:2048 + n])
            return 1
        if name == 'OpenEvent':
            self.events.append([a[0], a[1], a[2], a[3], 0, 0])
            return 0xf1000000 | len(self.events) - 1
        if name in ('CloseEvent', 'EnableEvent', 'DisableEvent', 'TestEvent', 'WaitEvent'):
            i = a[0] & 0xffff
            e = self.events[i] if a[0] >> 16 == 0xf100 and i < len(self.events) else None
            if not e: return 0
            if name == 'CloseEvent': self.events[i] = None
            elif name == 'EnableEvent': e[4], e[5] = 1, 0
            elif name == 'DisableEvent': e[4] = 0
            elif e[5]: e[5] = 0
            elif name == 'WaitEvent' and e[4]:
                self.wait()
                self.go = 0x800000b0
                r[9] = 0x0a
            else: return 0
            return 1
        if name == 'DeliverEvent': self.deliver(a[0], a[1]); return 0
        if name == 'UnDeliverEvent':
            for e in self.events:
                if e and e[:2] == a[:2]: e[5] = 0
            return 0
        if name == 'OpenTh':
            free = next((i for i in range(1, 8) if self.threads[i] is None), 0)
            if not free: return M
            regs = [0] * 34
            regs[28], regs[29], regs[30] = a[2], a[1], a[1]
            self.threads[free] = [regs, a[0], 0x40000404 | 1]
            return 0xff000000 | free
        if name == 'CloseTh': self.threads[a[0] & 7] = None; return 1
        if name == 'ChangeTh':
            i = a[0] & 7
            if self.depth:
                self.now = i
                return 1
            regs = list(r)
            regs[2] = 1
            self.threads[self.now] = [regs, r[31], self.sr]
            if self.threads[i] is None: raise Stop('no such thread')
            self.now = i
            self.go = self.leave()
            return r[2]
        if name == 'ReturnFromException': raise Leave
        if name == 'ResetEntryInt': self.hook = 0; return 0
        if name == 'HookEntryInt': self.hook = a[0]; return 0
        if name in ('SysEnqIntRP', 'SysDeqIntRP'):
            chain = self.chains[a[0] & 3]
            if a[1] in chain: chain.remove(a[1])
            if name == 'SysEnqIntRP': chain.insert(0, a[1])
            return 0
        if name == 'ChangeClearRCnt':
            old, self.ack[a[0] & 3] = self.ack[a[0] & 3], a[1]
            return old
        if name == 'ChangeClearPad': self.pad_ack = a[0]; return 0
        if name == 'InitPad':
            for at, n in (a[0], a[1]), (a[2], a[3]):
                for i in range(min(n, 34)): store(at + i, 1, 0xff)
            self.pad_buffer = a[0], a[1]
            return 1
        if name == 'StartPad':
            self.pads, self.imask = 1, self.imask | 1
            return 1
        if name == 'OutdatedPadInitAndStart': store(a[1], 4, M); self.pad_buffer = a[1], 0; self.pads, self.imask = 1, self.imask | 1; return 2
        if name == 'GetB0Table': return 0x80000b00
        if name == 'GetC0Table': return 0x80000e00
        if name == 'card':              # no card: the answer is an event
            self.deliver(0xf4000001, 0x100)
            self.deliver(0xf0000011, 0x100)
            return 1
        if name == 'stop': raise Stop('BIOS call %02x:%02x' % (table, f))
        return 1 if name == 'one' else 0

    def wait(self):
        """The program waits for an interrupt."""
        self.steps = max(self.steps, self.due)

    def stand(self, *_, at):
        """A jump to itself: on to the next interrupt, or the end if none can come."""
        if not self.imask or self.sr & 0x401 != 0x401: raise Stop('the program stands still')
        self.wait()
        return at

    def path(self, a):
        name = self.text(a).decode('latin-1').upper()
        return name.split(':', 1)[-1].replace('/', '\\').lstrip('\\').split(';')[0] if name.startswith('CDROM') else None

    def data(self, lba, size):
        out = bytearray()
        while len(out) < size:
            raw = self.sector(lba)
            if raw is None: break
            out += raw[24:2072] if raw[15] == 2 else raw[16:2064]
            lba += 1
        return bytes(out[:size])

    def file(self, f, a):
        """open, lseek, read, write, close, ... of the BIOS"""
        if f == 0:
            found = self.files.get(self.path(a[0]))
            if not found: return M
            self.handles[len(self.handles) + 2] = [*found, 0]
            return len(self.handles) + 1
        h = self.handles.get(a[0])
        if not h: return M if f in (1, 2, 4) else a[2] if f == 3 else 0
        if f == 1: h[2] = a[1] + (h[2] if a[2] == 1 else 0); return h[2]
        if f == 2:
            at, n = h[2], min(a[2], max(h[1] - h[2], 0))
            data = self.data(h[0] + at // 2048, at % 2048 + n)[at % 2048:]
            self.came(h[0] + at // 2048)
            self.last = self.taken = h[0] + max(at + n - 1, at) // 2048
            to = a[1] & RAM - 1
            if not at % 2048:
                for i in range(0, n, 2048): self.reads[to + i] = h[0] + (at + i) // 2048, 24, min(2048, n - i)
            self.put(to, data)
            h[2] += n
            return n
        return 0

    # ---- the run ----
    def loop(self, pc):
        r, mem, blocks, pages = self.r, self.mem, self.blocks, self.pages
        while True:
            if self.steps >= self.due: self.tick()
            if self.steps >= self.limit: raise Stop('more than %d instructions' % self.limit)
            if self.istat & self.imask and self.sr & 0x401 == 0x401: pc = self.interrupt(pc)
            self.until, self.pc = min(self.due, self.limit), pc
            while self.steps < self.until:
                block = blocks.get(pc)
                if block is None:
                    p = pc & 0x1fffffff
                    if p in (0xa0, 0xb0, 0xc0):
                        self.steps += 20
                        try: pc = self.bios(p)
                        except Leave:
                            if self.chain: raise
                            pc = self.leave()
                        continue
                    if p == BACK: return
                    if p == EXEC_BACK and self.saved:
                        self.back()
                        pc = self.pc
                        continue
                    if pc & 3 or not 0x1000 <= p < 0x800000: raise Stop('jump to %08x' % pc)
                    block = self.translate(pc)
                    self.enter(pc, block[2])
                    if self.stands(p):
                        block = functools.partial(Console.stand, at=pc), 0, block[2]
                    blocks[pc] = block
                self.steps += block[1]
                pc = block[0](self, r, mem, pages)

    def run(self, limit=LIMIT):
        """Until a program with a CD library was entered and has shown that it does not start another. Then as if it had
        returned: a loader may go on with the next one, the race after the menu. Why it ended."""
        self.limit = limit
        while True:
            try:
                self.loop(self.pc)
                why = 'returned'
            except Leave: why = 'return from no exception'
            except Stop as e: why = str(e)
            back, self.entered = self.entered, None
            if not back or why == 'again' or self.steps >= limit: return why
            to = back[31] & RAM - 1
            if back[31] & 0x1fffffff != EXEC_BACK and (
                    to < 0x10008 or not 0x0c000000 <= self.load(to - 8, 4) < 0x10000000 and self.load(to - 8, 4) & 0xfc00003f != 9):
                return why                          # it was not called
            self.returned(back)
            self.limit, self.heard = min(limit, self.steps + AFTER), self.frame - QUIET // 2

    def returned(self, regs):
        """As if the program that is running had come back to its caller, whose registers these are."""
        self.r[:] = regs
        self.r[2], self.pc = 0, regs[31]
        self.hook, self.depth, self.chain, self.reading, self.imask, self.sr = 0, 0, False, None, 0, 0x40000401
        self.chains = [[], [], [], []]

    def hand(self, header):
        """Exec of a program that is in memory now, with this header. Kept if it has a CD library. True: it has run already,
        and comes back at once for the loader to go on."""
        self.execs.append((self.first, self.taken, self.steps, 0))
        first, self.first = self.first, None            # another read begins
        head = struct.pack('<10I', *(self.load(header + 4 * i, 4) for i in range(10)))
        pc, _, to, size = struct.unpack_from('<4I', head)
        at = to & RAM - 1
        if size & 2047 or to & 3 or not 0x10000 <= at < at + size <= RAM or not at <= pc & RAM - 1 < at + size: return False
        text = bytes(self.mem[at:at + size])
        key = image_sum(head[:16] + text)
        self.execs[-1] = first, self.taken, self.steps, key
        if key in self.handed:
            self.again += 1
            if self.again > (2 * AGAIN if self.plugged else AGAIN): raise Stop('again')
            return not self.plugged
        exe = (b'PS-X EXE' + bytes(8) + head).ljust(2048, b'\0') + text
        if cd_words(exe):
            self.handed[key] = exe
            self.limit, self.again = self.steps + self.length, 0
        return False

    def programs(self, length=RUNS[0], stop=0, limit=FIRST):
        """A loader that stays in memory and unpacks one program after the other, each over the last one, for the BIOS's Exec to
        start (Jonah Lomu Rugby: menu and match): {key: PS-X EXE} of those that it starts without a button pressed. A program
        that waits for one, or that the model cannot run any further, has come back as far as the loader can tell.
        length: the instructions each of them gets; cut_off tells whether one wanted more.
        stop: only up to the Exec of this number, which must come within `limit` instructions."""
        self.handed, self.again, self.stop, self.length, self.cut_off, known = {}, 0, stop, length, False, -1
        self.put_swap()
        why = self.run(limit)
        if stop: return self.handed
        while why != 'again' and self.saved and len(self.handed) > known:
            known = len(self.handed)
            self.cut_off |= why.startswith('more than')
            self.returned(self.saved.pop())
            self.heard = self.frame
            why = self.run(self.steps + FIRST)
        return self.handed

    def played(self):
        """The same with a controller, as if someone pressed its buttons: the level that the menu starts (Donald Duck)."""
        self.handed, self.again, self.stop, self.length, self.plugged = {}, 0, 0, PLAYED, True
        self.run(PLAYED)
        return self.handed

    def main(self):
        """Which of the programs found is the game: the first big one. None: there is none, or it is followed by another one that is
        not on the disc as it is in memory, so that nobody can change it."""
        big = [f for f in self.found if len(f[1]) > BIG]
        return big[0] if big and all(raw for raw, _ in big[1:]) else None

    def back(self):
        """The return from Exec."""
        self.r[:] = self.saved.pop()
        self.r[2], self.pc = 1, self.r[31]


NAMES = {(0xa0, k): v for k, v in {
    0x0e: 'abs', 0x0f: 'abs', 0x10: 'atoi', 0x11: 'atoi', 0x13: 'setjmp', 0x14: 'longjmp', 0x15: 'strcat', 0x16: 'strncat',
    0x17: 'strcmp', 0x18: 'strncmp', 0x19: 'strcpy', 0x1a: 'strncpy', 0x1b: 'strlen', 0x1c: 'strchr', 0x1d: 'strrchr',
    0x1e: 'strchr', 0x1f: 'strrchr', 0x24: 'strstr', 0x25: 'toupper', 0x26: 'tolower', 0x27: 'bcopy', 0x28: 'bzero',
    0x29: 'bcmp', 0x2a: 'memcpy', 0x2b: 'memset', 0x2c: 'memmove', 0x2d: 'memcmp', 0x2f: 'rand', 0x30: 'srand', 0x31: 'qsort',
    0x33: 'malloc', 0x34: 'free', 0x37: 'calloc', 0x39: 'InitHeap', 0x41: 'LoadTest', 0x42: 'Load', 0x43: 'Exec', 0x4d: 'GetGPUStatus',
    0x51: 'LoadExec', 0x54: 'one', 0x71: 'one', 0x9d: 'GetConf', 0x3a: 'stop', 0x40: 'stop', 0xa0: 'stop', 0xa1: 'stop',
    0xab: 'card', 0xac: 'card'}.items()}
NAMES.update({(0xb0, k): v for k, v in {
    0x07: 'DeliverEvent', 0x08: 'OpenEvent', 0x09: 'CloseEvent', 0x0a: 'WaitEvent', 0x0b: 'TestEvent', 0x0c: 'EnableEvent',
    0x0d: 'DisableEvent', 0x0e: 'OpenTh', 0x0f: 'CloseTh', 0x10: 'ChangeTh', 0x12: 'InitPad', 0x13: 'StartPad',
    0x15: 'OutdatedPadInitAndStart', 0x17: 'ReturnFromException', 0x18: 'ResetEntryInt', 0x19: 'HookEntryInt',
    0x20: 'UnDeliverEvent', 0x4a: 'one', 0x4b: 'one', 0x4c: 'one', 0x4e: 'card', 0x4f: 'card', 0x56: 'GetC0Table',
    0x57: 'GetB0Table', 0x5b: 'ChangeClearPad'}.items()})
NAMES.update({(0xc0, 2): 'SysEnqIntRP', (0xc0, 3): 'SysDeqIntRP', (0xc0, 0x0a): 'ChangeClearRCnt'})
