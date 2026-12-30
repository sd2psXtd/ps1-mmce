#!/usr/bin/env python3
"""Programs that unpack themselves: the program inside, as a PS-X EXE.

  psx_unpack.py PROGRAM.EXE [-o OUT.EXE]     what is inside, if anything

Some games (Gran Turismo, Lunar, ...) come as a short program that unpacks the
real one into memory and jumps to it. Nothing that looks at the file sees the
real one. unpack() runs the short program on a model of the console's CPU until
the real one starts to work with the hardware, and returns the memory as it was
when the real one was entered.

"Entered" is a jump into code that was not there when the running stage was
entered itself; there may be several stages. The last one before the first
access to the hardware, or the first BIOS call that is not one of the harmless
ones (SAFE), is the program. If it was started with the BIOS call Exec, it may
return: a film player before the game (Striker Pro 2000). The outer program then
goes on as if it had, and what it unpacks next is the program. Nothing else is
modelled: no interrupts, no hardware, no coprocessors but the status register.

Every block of instructions is translated to a Python function once; a packed
program takes about a second. FlushCache drops the translations, as a program
must call it before it runs code it has written; writing over a block that ran
also does.
"""
import argparse
import pathlib
import struct
import sys

RAM = 0x200000
MAX_STEPS = 400_000_000
SAFE = {(0xa0, 0x39), (0xa0, 0x44), (0xa0, 0x3f)}   # InitHeap, FlushCache, printf
ROUTINES = {(0xa0, 0x2a): 'memcpy', (0xa0, 0x2b): 'memset', (0xa0, 0x28): 'bzero', (0xa0, 0x27): 'bcopy'}
M = 0xffffffff


class Stop(Exception):
    """The program did something that is not modelled: the end of the run."""


def s32(v):
    return v - 0x100000000 if v & 0x80000000 else v


def condition(w, s, t):
    """The branch w is taken if this is true; s, t: its registers."""
    return {4: '%s==%s' % (s, t), 5: '%s!=%s' % (s, t), 6: 's32(%s)<=0' % s, 7: 's32(%s)>0' % s,
            1: ('not %s&0x80000000' if w >> 16 & 1 else '%s&0x80000000') % s}[w >> 26]


class Machine:
    def __init__(self, exe):
        if exe[:8] != b'PS-X EXE' or len(exe) < 0x800:
            raise ValueError('not a PS-X EXE')
        pc, gp, to, size = struct.unpack_from('<4I', exe, 0x10)
        bss, bss_size, sp, sp_more = struct.unpack_from('<4I', exe, 0x28)
        to &= 0x1fffffff
        if to + size > RAM or to < 0x10000 or size > len(exe) - 0x800:
            raise ValueError('bad header')
        self.mem = bytearray(RAM + 4)
        self.mem[to:to + size] = exe[0x800:0x800 + size]
        self.pad = bytearray(0x404)
        self.r = [0] * 34           # 32: hi, 33: lo
        self.r[28], self.r[29] = gp, (sp + sp_more) & M or 0x801ffff0
        self.r[31] = 0x80000100     # returning ends the run
        self.pc = pc
        self.sr = 0x401
        self.blocks = {}
        self.pages = {}             # page: addresses of blocks in it
        self.steps = 0
        self.base = bytes(self.mem)  # memory when the running stage was entered
        self.stages = []            # (pc, registers, memory, memory of the stage before)
        self.callers = []           # registers at each Exec

    # ---- memory: anything but RAM and the scratchpad ends the run ----
    def outside(self, a, n, v=None):
        """A load of n bytes, or a store of v."""
        raise Stop('access to %08x' % a)

    def load(self, a, n):
        p = a & 0x1fffffff
        if p < 0x800000:
            p &= RAM - 1
            return int.from_bytes(self.mem[p:p + n], 'little')
        if 0x1f800000 <= p < 0x1f800400:
            p &= 0x3ff
            return int.from_bytes(self.pad[p:p + n], 'little')
        if a & 0xfffffff0 == 0xfffe0130:
            return 0
        return self.outside(a, n)

    def store(self, a, n, v):
        p = a & 0x1fffffff
        if self.sr & 0x10000:       # cache isolated: not to memory
            return
        if p < 0x800000:
            p &= RAM - 1
            self.mem[p:p + n] = (v & ((1 << 8 * n) - 1)).to_bytes(n, 'little')
            if p >> 10 in self.pages:
                for b in self.pages.pop(p >> 10):
                    self.blocks.pop(b, None)
        elif 0x1f800000 <= p < 0x1f800400:
            p &= 0x3ff
            self.pad[p:p + n] = (v & ((1 << 8 * n) - 1)).to_bytes(n, 'little')
        elif a & 0xfffffff0 != 0xfffe0130:
            self.outside(a, n, v)

    # ---- translation ----
    def operation(self, w, pc):
        """Python statements for an instruction that is no jump."""
        op, rs, rt, rd = w >> 26, w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
        sa, fn, imm = w >> 6 & 31, w & 63, w & 0xffff
        se = imm - 0x10000 if imm & 0x8000 else imm
        S, T = ('r[%d]' % rs if rs else '0'), ('r[%d]' % rt if rt else '0')

        def to(reg, text):
            return 'r[%d]=%s' % (reg, text) if reg else ''
        if op == 0:
            if fn == 0: return to(rd, '(%s<<%d)&M' % (T, sa)) if w else ''
            if fn == 2: return to(rd, '%s>>%d' % (T, sa))
            if fn == 3: return to(rd, '(s32(%s)>>%d)&M' % (T, sa))
            if fn == 4: return to(rd, '(%s<<(%s&31))&M' % (T, S))
            if fn == 6: return to(rd, '%s>>(%s&31)' % (T, S))
            if fn == 7: return to(rd, '(s32(%s)>>(%s&31))&M' % (T, S))
            if fn == 12: return 'm.syscall()'
            if fn == 16: return to(rd, 'r[32]')
            if fn == 17: return 'r[32]=' + S
            if fn == 18: return to(rd, 'r[33]')
            if fn == 19: return 'r[33]=' + S
            if fn in (24, 25):
                a = 's32(%s)*s32(%s)' % (S, T) if fn == 24 else '%s*%s' % (S, T)
                return 'v=%s;r[33]=v&M;r[32]=(v>>32)&M' % a
            if fn in (26, 27): return 'm.divide(%s,%s,%d)' % (S, T, fn == 26)
            if fn in (32, 33): return to(rd, '(%s+%s)&M' % (S, T) if rt and rs else S if rs else T)
            if fn in (34, 35): return to(rd, '(%s-%s)&M' % (S, T))
            if fn == 36: return to(rd, '%s&%s' % (S, T))
            if fn == 37: return to(rd, '%s|%s' % (S, T) if rt and rs else S if rs else T)
            if fn == 38: return to(rd, '%s^%s' % (S, T))
            if fn == 39: return to(rd, '(%s|%s)^M' % (S, T))
            if fn == 42: return to(rd, '1 if s32(%s)<s32(%s) else 0' % (S, T))
            if fn == 43: return to(rd, '1 if %s<%s else 0' % (S, T))
        elif op in (8, 9): return to(rt, '(%s+%d)&M' % (S, se) if rs else str(se & M))
        elif op == 10: return to(rt, '1 if s32(%s)<%d else 0' % (S, se))
        elif op == 11: return to(rt, '1 if %s<%d else 0' % (S, se & M))
        elif op == 12: return to(rt, '%s&%d' % (S, imm))
        elif op == 13: return to(rt, '%s|%d' % (S, imm) if rs else str(imm))
        elif op == 14: return to(rt, '%s^%d' % (S, imm))
        elif op == 15: return to(rt, str(imm << 16))
        elif op == 16:
            if rs == 0: return to(rt, 'm.sr' if rd == 12 else '0')
            if rs == 4: return 'm.sr=%s' % T if rd == 12 else ''
            if w == 0x42000010: return ''
        elif op in (32, 33, 35, 36, 37):
            # RAM in line, the rest (and RAM's mirrors) through load()
            n = {32: 1, 33: 2, 35: 4, 36: 1, 37: 2}[op]
            at = 'a=(%s+%d)&M;p=a&0x1fffffff\n' % (S, se)
            get = {1: 'mem[p]', 2: 'mem[p]|mem[p+1]<<8', 4: 'word(mem,p)[0]'}[n]
            text = at + 'v=%s if p<0x200000 else m.load(a,%d)' % (get, n)
            if op == 32: text += '\nif v&0x80:v|=0xffffff00'
            if op == 33: text += '\nif v&0x8000:v|=0xffff0000'
            return text + ('\nr[%d]=v' % rt if rt else '')
        elif op in (40, 41, 43):
            n = {40: 1, 41: 2, 43: 4}[op]
            put = {1: 'mem[p]=%s&255' % T, 2: 'mem[p]=%s&255;mem[p+1]=%s>>8&255' % (T, T), 4: 'pack(mem,p,%s)' % T}[n]
            return 'a=(%s+%d)&M;p=a&0x1fffffff\nif p<0x200000 and p>>10 not in pages and not m.sr&0x10000:%s\n' \
                   'else:m.store(a,%d,%s)' % (S, se, put, n, T)
        elif op == 34: return to(rt, 'm.lwl((%s+%d)&M,%s)' % (S, se, T))
        elif op == 38: return to(rt, 'm.lwr((%s+%d)&M,%s)' % (S, se, T))
        elif op == 42: return 'm.swl((%s+%d)&M,%s)' % (S, se, T)
        elif op == 46: return 'm.swr((%s+%d)&M,%s)' % (S, se, T)
        return 'raise Stop("instruction %08x at %08x")' % (w, pc)

    def translate(self, start):
        """The instructions from start to the next jump and its delay slot."""
        pc, text, count = start, [], 0
        word = lambda a: struct.unpack_from('<I', self.mem, a & (RAM - 1))[0]
        while True:
            w = word(pc)
            op, rs, rt, fn = w >> 26, w >> 21 & 31, w >> 16 & 31, w & 63
            jump = op in (1, 2, 3, 4, 5, 6, 7) or (op == 0 and fn in (8, 9))
            count += 1
            if not jump:
                text.append(self.operation(w, pc))
                pc += 4
                if op == 0 and fn == 12 or count >= 256:
                    text.append('return %d' % pc)
                    break
                continue
            S, T = ('r[%d]' % rs if rs else '0'), ('r[%d]' % rt if rt else '0')
            near = (pc + 4 + ((w & 0xffff) - (0x10000 if w & 0x8000 else 0)) * 4) & M
            after = pc + 8
            if op in (2, 3):
                text.append('t=%d' % ((pc + 4) & 0xf0000000 | (w & 0x3ffffff) << 2))
                if op == 3: text.append('r[31]=%d' % after)
            elif op == 0:
                text.append('t=' + S)
                if fn == 9 and w >> 11 & 31: text.append('r[%d]=%d' % (w >> 11 & 31, after))
            else:
                test = condition(w, S, T)
                text.append('t=%d if %s else %d' % (near, test, after))
                if op == 1 and rt & 0x10: text.append('r[31]=%d' % after)
                second = word(pc + 4)
                if second >> 26 in (1, 4, 5, 6, 7) and not (second >> 26 == 1 and second >> 16 & 0x10):
                    # A branch behind a branch (Time Commando). The first is taken: the second one's delay slot is what stands there.
                    text[-1] = 'if not (%s): return %d' % (test, pc + 4)
                    S, T = ('r[%d]' % (second >> n & 31) if second >> n & 31 else '0' for n in (21, 16))
                    text.append('if not (%s): return %d' % (condition(second, S, T), near))
                    text.append(self.operation(word(near), near))
                    text.append('return %d' % (pc + 8 + ((second & 0xffff) - (0x10000 if second & 0x8000 else 0)) * 4 & M))
                    count, pc = count + 2, pc + 8
                    break
            text.append(self.operation(word(pc + 4), pc + 4))
            count += 1
            pc += 8
            text.append('return t')
            break
        body = '\n'.join(' ' + line for t in text if t for line in t.split('\n'))
        space = {'M': M, 's32': s32, 'Stop': Stop, 'word': struct.Struct('<I').unpack_from, 'pack': struct.Struct('<I').pack_into}
        exec('def f(m,r,mem,pages):\n' + body, space)
        for page in range((start & (RAM - 1)) >> 10, ((pc - 1) & (RAM - 1)) + 1 >> 10):
            self.pages.setdefault(page, []).append(start)
        self.pages.setdefault(((pc - 1) & (RAM - 1)) >> 10, []).append(start)
        return space['f'], count, pc - start

    def divide(self, a, b, signed):
        if signed:
            x, y = s32(a), s32(b)
            if not y: self.r[33], self.r[32] = (1 if x < 0 else M), a
            else:
                q = abs(x) // abs(y) * (1 if (x < 0) == (y < 0) else -1)
                self.r[33], self.r[32] = q & M, (x - q * y) & M
        elif not b: self.r[33], self.r[32] = M, a
        else: self.r[33], self.r[32] = a // b, a % b

    def lwl(self, a, old):
        n = (a & 3) + 1
        return old & (M >> 8 * n) | self.load(a & ~3, n) << 8 * (4 - n) & M

    def lwr(self, a, old):
        n = 4 - (a & 3)
        return old & ~(M >> 8 * (4 - n)) & M | self.load(a, n)

    def swl(self, a, v):
        n = (a & 3) + 1
        for i in range(n): self.store((a & ~3) + i, 1, v >> 8 * (4 - n + i))

    def swr(self, a, v):
        for i in range(4 - (a & 3)): self.store(a + i, 1, v >> 8 * i)

    # ---- the BIOS ----
    def syscall(self):
        if self.r[4] not in (0, 1, 2): raise Stop('syscall %d' % self.r[4])
        if self.r[4] == 1: self.r[2] = 1

    def bios(self, table):
        call, a = (table, self.r[9] & 0xff), self.r[4:8]
        if call in ROUTINES:
            name = ROUTINES[call]
            if name == 'bcopy': a[0], a[1] = a[1], a[0]
            n = a[1] if name == 'bzero' else a[2]
            if n < RAM:
                for i in range(n):
                    self.store(a[0] + i, 1, self.load(a[1] + i, 1) if name in ('memcpy', 'bcopy') else a[1] if name == 'memset' else 0)
            self.r[2] = a[0]
        elif call == (0xa0, 0x43):      # Exec: a header without its first 16 bytes, argc, argv
            pc, gp, _, _, _, _, bss, size, sp, more = (self.load(a[0] + 4 * i, 4) for i in range(10))
            self.callers.append(list(self.r))
            if not size & 0xffe00000:
                for i in range(size): self.store(bss + i, 1, 0)
            if sp: self.r[29] = self.r[30] = (sp + more) & M
            self.r[4], self.r[5], self.r[28] = a[1], a[2], gp
            self.blocks.clear(); self.pages.clear()
            return pc
        elif call not in SAFE: raise Stop('BIOS call %02x:%02x' % call)
        if call == (0xa0, 0x44):
            self.blocks.clear(); self.pages.clear()
        return self.r[31]

    def stands(self, p):
        """Is there a jump to itself?"""
        return self.load(p, 4) in (0x1000ffff, 0x0401ffff, 0x08000000 | p >> 2 & 0x3ffffff) and not self.load(p + 4, 4)

    # ---- the run ----
    def enter(self, pc, size):
        """A block runs for the first time: is it a new stage?"""
        a = pc & (RAM - 1)
        if self.mem[a:a + size] == self.base[a:a + size]:
            return
        now = bytes(self.mem)
        self.stages.append((pc, list(self.r), now, self.base))
        self.base = now

    def run(self, limit=MAX_STEPS):
        r, mem, blocks, pages = self.r, self.mem, self.blocks, self.pages
        pc = self.pc
        try:
            while self.steps < limit:
                block = blocks.get(pc)
                if block is None:
                    p = pc & 0x1fffffff
                    if p in (0xa0, 0xb0, 0xc0):
                        pc = self.bios(p)
                        continue
                    if pc & 3 or not 0x10000 <= p < RAM: raise Stop('jump to %08x' % pc)
                    block = self.translate(pc)
                    self.enter(pc, block[2])
                    if self.stands(p): raise Stop('the program stands still')       # no interrupt comes here
                    blocks[pc] = block
                self.steps += block[1]
                pc = block[0](self, r, mem, pages)
            return 'more than %d instructions' % limit
        except Stop as e:
            return str(e)


def cd_words(exe):
    """Does the PS-X EXE have what every CD library has: the CD chip's addresses, as words or in instructions?"""
    text = exe[0x800:]
    w = struct.unpack('<%dI' % (len(text) // 4), text[:len(text) & ~3])
    if len({x & 0x1fffffff for x in w if x & 0x1ffffffc == 0x1f801800 and x >> 29 in (0, 4, 5)}) >= 3:
        return True
    for i, x in enumerate(w):
        if x >> 21 == 0x1e0 and x & 0xffff in (0x1f80, 0xbf80):          # lui
            if any(y >> 26 in (9, 13, 32, 36, 40) and y >> 21 & 31 == x >> 16 & 31 and y & 0xfffc == 0x1800 for y in w[i + 1:i + 9]):
                return True
    return False


def program(stage):
    """The stage as a PS-X EXE: what the stage before it wrote, around its entry."""
    pc, r, now, before = stage
    step, runs = 2048, []
    for at in range(0x10000, RAM, step):
        if now[at:at + step] != before[at:at + step]:
            if runs and at - runs[-1][1] <= 0x10000: runs[-1][1] = at + step
            else: runs.append([at, at + step])
    entry = pc & (RAM - 1)
    lo, hi = next(((a, b) for a, b in runs if a <= entry < b), (0, 0))
    if hi == lo:
        return None
    head = bytearray(2048)
    head[:8] = b'PS-X EXE'
    struct.pack_into('<4I', head, 0x10, pc, r[28], lo | 0x80000000, hi - lo)
    struct.pack_into('<2I', head, 0x30, r[29], 0)
    return bytes(head) + now[lo:hi]


def bpe_program(exe):
    """The Legend of Dragoon: a 512-byte EXE header followed by byte-pair encoded text.
    The outer program talks to the drive itself, so recognise it before the cd_words shortcut."""
    if exe[:8] != b'PS-X EXE' or exe[0x800:0x808] != b'PS-X EXE' or exe[0xa04:0xa08] != b'BPE\x1a':
        return None
    entry, _, base, length = struct.unpack_from('<4I', exe, 0x10)
    pc, _, to, size = struct.unpack_from('<4I', exe, 0x810)
    if not (base <= entry < base + length and length <= len(exe) - 0x800 and
            0x80010000 <= to <= pc < to + size <= base < 0x80200000 and
            not (pc | to | size) & 3 and size == struct.unpack_from('<I', exe, 0xa00)[0]):
        return None
    data = exe[0x800:0x800 + length]
    out, pos = bytearray(), 0x208
    try:
        while True:
            n, = struct.unpack_from('<I', data, pos)
            pos += 4
            if not n:
                break
            if n > min(2048, size - len(out)):
                return None
            # A high control byte skips literal symbols, then defines one pair
            # unless the skip finished the table. Otherwise it gives a run length minus one.
            left, right, i = list(range(256)), [0] * 256, 0
            while i < 256:
                count = data[pos] + 1
                pos += 1
                if count > 128:
                    i += count - 128
                    count = int(i < 256)
                if i + count > 256:
                    return None
                for _ in range(count):
                    left[i] = data[pos]
                    pos += 1
                    if left[i] != i:
                        right[i] = data[pos]
                        pos += 1
                    i += 1
            end, stack = len(out) + n, []
            while len(out) < end:
                if stack:
                    symbol = stack.pop()
                else:
                    symbol = data[pos]
                    pos += 1
                while left[symbol] != symbol:
                    if len(stack) >= 256:       # cyclic dictionary
                        return None
                    stack.append(right[symbol])
                    symbol = left[symbol]
                out.append(symbol)
            if stack:
                return None
            pos = (pos + 3) & ~3
    except (IndexError, struct.error):
        return None
    if len(out) != size:
        return None
    inner = data[:512] + bytes(1536) + out
    return inner if cd_words(inner) else None


def programs(exe, limit=MAX_STEPS):
    """The programs inside the PS-X EXE `exe`, in the order they run."""
    inner = bpe_program(exe)
    if inner:
        return [inner]
    if cd_words(exe):
        return []
    try:
        machine = Machine(exe)
    except ValueError:
        return []
    found = []
    while True:
        machine.run(limit)
        inside = next((p for p in map(program, reversed(machine.stages)) if p and cd_words(p)), None)
        if not inside or inside in found:
            return found
        found.append(inside)
        if not machine.callers:
            return found
        machine.r[:] = machine.callers.pop()        # Exec returns 1
        machine.r[2], machine.pc = 1, machine.r[31]
        machine.stages.clear()


def unpack(exe, limit=MAX_STEPS):
    """The last program inside the PS-X EXE `exe`, or None: it is none that unpacks itself."""
    return (programs(exe, limit) or [None])[-1]


def lzo1x(b, at, size):
    """LZO1X: the at most `size` bytes that are packed in b from `at` on, and where that ends; or None."""
    out, p = bytearray(), at

    def longer(n):
        nonlocal p
        while not b[p]:
            n, p = n + 255, p + 1
        p += 1
        return n + b[p - 1]
    try:
        state = 0                               # bytes copied as they are just before: 0 to 3, 4: more
        if b[p] > 17:
            n, p = b[p] - 17, p + 1
            out += b[p:p + n]
            p, state = p + n, min(n, 4)
        while True:
            t, p = b[p], p + 1
            if t < 16 and not state:
                n = t + 3 if t else longer(18)
                out += b[p:p + n]
                p, state = p + n, 4
                continue
            if t < 16:
                back, n, state = (t >> 2) + (b[p] << 2) + (1 if state < 4 else 2049), 2 if state < 4 else 3, t & 3
                p += 1
            elif t < 64:
                if t >= 32:
                    n, back = (t & 31) + 2 if t & 31 else longer(33), 1
                else:
                    n, back = (t & 7) + 2 if t & 7 else longer(9), 16384 + ((t & 8) << 11)
                w, p = b[p] | b[p + 1] << 8, p + 2
                back, state = back + (w >> 2), w & 3
                if t < 32 and back == 16384:
                    return (bytes(out), p) if len(out) <= size else None
            else:
                back, n, state = (b[p] << 3) + (t >> 2 & 7) + 1, (t >> 5) + 1, t & 3
                p += 1
            if back > len(out) or len(out) + n + state > size:
                return None
            for _ in range(n):
                out.append(out[-back])
            out += b[p:p + state]
            p += state
    except IndexError:
        return None


def pieces(b, at):
    """Data packed in pieces of 32 KiB, {bytes, bytes packed, LZO1X}, ended by 0 bytes: (the data, where that ends) or None."""
    out = b''
    while at + 4 <= len(b) and b[at:at + 4] != bytes(4):
        size, n = struct.unpack_from('<2I', b.ljust(at + 8, b'\0'), at)
        part = lzo1x(b, at + 8, size) if size <= 0x8000 else None
        if not part or len(part[0]) != size or part[1] != at + 8 + n:
            return None
        out, at = out + part[0], part[1]
    return (out, at + 4) if at + 4 <= len(b) else None


PACKED = b'\x1aPS-X EXE'                        # the header is the first thing in a piece: 9 bytes as they are


def packed_program(b):
    """The PS-X EXE that Ubi Soft's loader makes of b (Rayman 2, V.I.P., Donald Duck: Quack Attack), or None: its header in one
    list of pieces, its text in the next one."""
    head = pieces(b, 0)
    if not head or len(head[0]) != 2048 or head[0][:8] != b'PS-X EXE':
        return None
    pc, _, to, size = struct.unpack_from('<4I', head[0], 0x10)
    text = pieces(b, head[1])
    if not text or not 0 < size <= len(text[0]) or size & 3 or not to <= pc < to + size:
        return None
    return head[0] + text[0][:size]


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('exe', type=pathlib.Path)
    p.add_argument('-o', type=pathlib.Path)
    a = p.parse_args(argv)
    exe = a.exe.read_bytes()
    print('CD chip in the file: %s' % ('yes' if cd_words(exe) else 'no'))
    machine = Machine(exe)
    why = machine.run()
    print('%d instructions, end: %s' % (machine.steps, why))
    for stage in machine.stages:
        inside = program(stage)
        print('stage at %08x: %s' % (stage[0], 'nothing written there' if not inside else
              '%08x-%08x, CD chip: %s' % (struct.unpack_from('<I', inside, 0x18)[0], sum(struct.unpack_from('<2I', inside, 0x18)),
                                          'yes' if cd_words(inside) else 'no')))
    inside = unpack(exe)
    if inside and a.o:
        a.o.write_bytes(inside)
    return 0 if inside else 1


if __name__ == '__main__':
    sys.exit(main())
