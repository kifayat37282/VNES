"""
Independent reference models of NES cartridge mappers, used by mapper_test.py.

Each model is fed the same CPU writes as the emulator ($4020-$FFFF) and reports the resulting layout:
  prg : bank number (8 KiB units) mapped into $8000/$A000/$C000/$E000
  chr : bank number (1 KiB units) for the eight pattern table slots, or None for CHR RAM boards
        (an int, or the string 'ram<k>' for a RAM bank on boards that mix ROM and RAM)
  nt  : nametable page for $2000/$2400/$2800/$2C00 (0/1 = the two CIRAM pages, 2/3 = extra four-screen pages)
"""

A, B, V, H, F4 = (0, 0, 0, 0), (1, 1, 1, 1), (0, 1, 0, 1), (0, 0, 1, 1), (0, 1, 2, 3)
MIR = {"A": A, "B": B, "V": V, "H": H, "4": F4}
VHAB = [V, H, A, B]                      # the 2-bit mirroring code used by VRC / Sunsoft / FME-7


class Model:
    def __init__(self, n8, n1, vertical, four=False, chr_ram=False, has_chr=True):
        self.n8, self.n1, self.vertical, self.four, self.chr_ram = n8, n1, vertical, four, chr_ram
        self.hdr_nt = F4 if four else (V if vertical else H)
        self.nt = self.hdr_nt

    # --- bank helpers (all modulo the ROM size, like the hardware's missing address lines)
    def p8(self, b): return b % self.n8
    def p16(self, b): return [(b * 2) % self.n8, (b * 2 + 1) % self.n8]
    def p32(self, b): return [(b * 4 + i) % self.n8 for i in range(4)]
    def c1(self, b): return b % self.n1
    def c2(self, b): return [(b * 2) % self.n1, (b * 2 + 1) % self.n1]
    def c4(self, b): return [(b * 4 + i) % self.n1 for i in range(4)]
    def c8(self, b): return [(b * 8 + i) % self.n1 for i in range(8)]
    @property
    def last(self): return self.n8 - 1

    def write(self, a, v): pass
    def prg(self): return self.p32(0)
    def chr(self): return None if self.chr_ram else self.c8(0)

    def state(self):
        return self.prg(), self.chr(), self.nt


# ---------------------------------------------------------------- existing boards
class M0(Model):
    pass

class M1(Model):
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.ctrl, self.r = 0x0C, [0, 0, 0]          # r: CHR0, CHR1, PRG
        self.sh, self.n = 0, 0
        self._nt()
    def _nt(self): self.nt = [A, B, V, H][self.ctrl & 3]
    def write(self, a, v):
        if v & 0x80:
            self.sh = self.n = 0
            self.ctrl |= 0x0C
        else:
            self.sh |= (v & 1) << self.n
            self.n += 1
            if self.n == 5:
                reg = (a >> 13) & 3
                if reg == 0: self.ctrl = self.sh
                else: self.r[reg - 1] = self.sh
                self.sh = self.n = 0
        self._nt()
    def prg(self):
        mode, b = (self.ctrl >> 2) & 3, self.r[2] & 0xF
        if mode < 2: return self.p32(b >> 1)
        if mode == 2: return self.p16(0) + self.p16(b)
        return self.p16(b) + self.p16((self.n8 // 2) - 1)
    def chr(self):
        if self.chr_ram: return None
        if self.ctrl & 0x10: return self.c4(self.r[0]) + self.c4(self.r[1])
        return self.c8((self.r[0] & 0x1E) >> 1)

class M2(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.b = 0
    def write(self, a, v):
        if a >= 0x8000: self.b = v & 0xF
    def prg(self): return self.p16(self.b) + self.p16(self.n8 // 2 - 1)

class M3(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.b = 0
    def write(self, a, v):
        if a >= 0x8000: self.b = v & 3
    def chr(self): return self.c8(self.b)

class M7(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.b = 0; self.nt = A
    def write(self, a, v):
        if a >= 0x8000: self.b = v & 7; self.nt = B if (v >> 4) & 1 else A
    def prg(self): return self.p32(self.b)


# ---------------------------------------------------------------- discrete boards
class Disc(Model):
    """boards with one register: subclass sets rng (address test) and apply(v)"""
    lo = False                                 # register lives in $4020-$7FFF instead of $8000+
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.pb, self.cb = 0, 0
    def hit(self, a): return a >= 0x8000
    def write(self, a, v):
        if self.hit(a): self.apply(a, v)
    def apply(self, a, v): pass
    def prg(self): return self.p32(self.pb)
    def chr(self): return None if self.chr_ram else self.c8(self.cb)

class M11(Disc):
    def apply(self, a, v): self.pb, self.cb = v & 3, v >> 4          # 32 KiB PRG: two address lines
class M66(Disc):
    def apply(self, a, v): self.pb, self.cb = (v >> 4) & 3, v & 3
class M38(Disc):
    def hit(self, a): return 0x7000 <= a < 0x8000
    def apply(self, a, v): self.pb, self.cb = v & 3, (v >> 2) & 3
class M79(Disc):
    def hit(self, a): return 0x4020 <= a < 0x6000 and (a & 0xE100) == 0x4100
    def apply(self, a, v): self.pb, self.cb = (v >> 3) & 1, v & 7
class M87(Disc):
    def hit(self, a): return 0x6000 <= a < 0x8000
    def apply(self, a, v): self.cb = ((v & 1) << 1) | ((v >> 1) & 1)
class M140(Disc):
    def hit(self, a): return 0x6000 <= a < 0x8000
    def apply(self, a, v): self.pb, self.cb = (v >> 4) & 3, v & 0xF

class Disc16(Disc):
    """16 KiB switchable at $8000, last 16 KiB fixed"""
    def prg(self): return self.p16(self.pb) + self.p16(self.n8 // 2 - 1)
class M70(Disc16):
    def apply(self, a, v): self.pb, self.cb = v >> 4, v & 0xF
class M152(Disc16):
    def apply(self, a, v): self.pb, self.cb = (v >> 4) & 7, v & 0xF; self.nt = B if v >> 7 else A
class M93(Disc16):
    def apply(self, a, v): self.pb = (v >> 4) & 7
class M94(Disc16):
    def apply(self, a, v): self.pb = (v >> 2) & 7
class M71(Disc16):
    def write(self, a, v):
        if a >= 0xC000: self.pb = v & 0xF
        elif 0x9000 <= a < 0xA000: self.nt = B if (v >> 4) & 1 else A
class M180(Disc):
    def apply(self, a, v): self.pb = v & 7
    def prg(self): return self.p16(0) + self.p16(self.pb)

class M184(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.lo_b, self.hi_b = 0, 1
    def write(self, a, v):
        if 0x6000 <= a < 0x8000: self.lo_b, self.hi_b = v & 7, 4 | ((v >> 4) & 3)
    def chr(self): return self.c4(self.lo_b) + self.c4(self.hi_b)

class M34(Model):
    """BNROM (CHR RAM) or NINA-001 (CHR ROM)"""
    def __init__(self, *a, **k): super().__init__(*a, **k); self.pb, self.c0, self.c1_ = 0, 0, 1
    def write(self, a, v):
        if self.chr_ram:
            if a >= 0x8000: self.pb = v
        else:
            if a == 0x7FFD: self.pb = v & 1
            elif a == 0x7FFE: self.c0 = v & 0xF
            elif a == 0x7FFF: self.c1_ = v & 0xF
    def prg(self): return self.p32(self.pb)
    def chr(self): return None if self.chr_ram else self.c4(self.c0) + self.c4(self.c1_)


# ---------------------------------------------------------------- MMC3 family and Namco 108 relatives
class M4(Model):
    kind = 4
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.sel, self.R = 0, [0, 2, 4, 5, 6, 7, 0, 1]
        if self.kind == 154: self.nt = A
        if self.kind == 95: self._nt95()
    def full(self): return self.kind in (4, 118, 119)
    def write(self, a, v):
        if a < 0x8000: return
        if self.full():
            reg = a & 0xE001
            if reg == 0x8000: self.sel = v
            elif reg == 0x8001: self.R[self.sel & 7] = v
            elif reg == 0xA000 and self.kind != 118 and not self.four: self.nt = H if v & 1 else V
        else:
            if a < 0xA000:
                if (a & 1) == 0: self.sel = v
                else: self.R[self.sel & 7] = v
            if self.kind == 154: self.nt = B if (v >> 6) & 1 else A
        if self.kind == 95: self._nt95()
    def _nt95(self):
        x, y = (self.R[0] >> 5) & 1, (self.R[1] >> 5) & 1
        self.nt = (x, x, y, y)
    def table(self):
        R = self.R
        if self.kind == 76: return [R[2] * 2, R[2] * 2 + 1, R[3] * 2, R[3] * 2 + 1, R[4] * 2, R[4] * 2 + 1, R[5] * 2, R[5] * 2 + 1]
        r0, r1 = R[0] & ~1, R[1] & ~1
        t = [r0, r0 | 1, r1, r1 | 1, R[2], R[3], R[4], R[5]]
        if self.kind == 88:
            t = [x & 0x3F for x in t[:4]] + [(x & 0x3F) | 0x40 for x in t[4:]]
        if self.full() and self.sel & 0x80: t = t[4:] + t[:4]
        return t
    def chr(self):
        if self.chr_ram: return None
        t = self.table()
        if self.kind == 118:
            self.nt = tuple((x >> 7) & 1 for x in t[:4])
        if self.kind == 119:
            return [("ram%d" % (x & 7)) if x & 0x40 else (x & 0x3F) % self.n1 for x in t]
        return [x % self.n1 for x in t]
    def prg(self):
        R, n = self.R, self.n8
        if self.full() and self.sel & 0x40: return [(n - 2) % n, R[7] % n, R[6] % n, n - 1]
        return [R[6] % n, R[7] % n, (n - 2) % n, n - 1]
    def state(self):
        c = self.chr()                                  # (118 computes its nametables here)
        return self.prg(), c, self.nt

def mmc3_variant(kind):
    class K(M4): pass
    K.kind = kind
    return K


# ---------------------------------------------------------------- MMC2 / MMC4
class M9(Model):
    kind = 9
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.pb, self.reg = 0, [0, 0, 0, 0]          # B000 C000 D000 E000
        self.latch = [1, 1]                          # 1 = $FE
    def write(self, a, v):
        if a < 0xA000: return
        hi = a & 0xF000
        if hi == 0xA000: self.pb = v & 0xF
        elif hi == 0xF000: self.nt = H if v & 1 else V
        else: self.reg[(hi >> 12) - 0xB] = v
    def fetch(self, addr):
        b = addr & 0x1FF8
        if b == 0x0FD8: self.latch[0] = 0
        elif b == 0x0FE8: self.latch[0] = 1
        elif b == 0x1FD8: self.latch[1] = 0
        elif b == 0x1FE8: self.latch[1] = 1
    def prg(self):
        if self.kind == 9: return [self.p8(self.pb), self.n8 - 3, self.n8 - 2, self.n8 - 1]
        return self.p16(self.pb) + self.p16(self.n8 // 2 - 1)
    def chr(self):
        lo = self.reg[1 if self.latch[0] else 0] & 0x1F
        hi = self.reg[3 if self.latch[1] else 2] & 0x1F
        return self.c4(lo) + self.c4(hi)
class M10(M9):
    kind = 10


# ---------------------------------------------------------------- Konami VRC family
WIRING = {21: [(1, 2), (6, 7)], 22: [(1, 0)], 23: [(0, 1), (2, 3)], 25: [(1, 0), (3, 2)]}   # (address line -> reg bit 0, -> bit 1)

def vrc_reg(mapper, a):
    r = 0
    for lo, hi in WIRING[mapper]:
        r |= ((a >> lo) & 1) | (((a >> hi) & 1) << 1)
    return r

def vrc_addr(mapper, base, r):
    """an address in `base` whose register select decodes to r"""
    lo, hi = WIRING[mapper][0]
    return base | ((r & 1) << lo) | ((r >> 1) << hi)

class VRC24(Model):
    mapper = 23
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.p, self.lo, self.hi, self.swap = [0, 0], [0] * 8, [0] * 8, 0
    def write(self, a, v):
        if a < 0x8000: return
        r, base = vrc_reg(self.mapper, a), a & 0xF000
        if base == 0x8000: self.p[0] = v & 0x1F
        elif base == 0xA000: self.p[1] = v & 0x1F
        elif base == 0x9000:
            if r < 2:
                if not self.four: self.nt = VHAB[v & 3]
            else: self.swap = (v >> 1) & 1
        elif 0xB000 <= base <= 0xE000:
            idx = ((base >> 12) - 0xB) * 2 + (r >> 1)
            if r & 1: self.hi[idx] = v & 0x1F
            else: self.lo[idx] = v & 0xF
    def prg(self):
        n = self.n8
        if self.swap: return [n - 2, self.p[1] % n, self.p[0] % n, n - 1]
        return [self.p[0] % n, self.p[1] % n, n - 2, n - 1]
    def chr(self):
        out = []
        for i in range(8):
            b = self.lo[i] | (self.hi[i] << 4)
            if self.mapper == 22: b >>= 1
            out.append(b % self.n1)
        return out

def vrc24_variant(mapper):
    class K(VRC24): pass
    K.mapper = mapper
    return K

class VRC6(Model):
    mapper = 24
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self.p16b, self.p8c, self.c = 0, 0, list(range(8))
    def write(self, a, v):
        if a < 0x8000: return
        r = (a & 3) if self.mapper == 24 else (((a & 1) << 1) | ((a >> 1) & 1))
        base = a & 0xF000
        if base == 0x8000: self.p16b = v & 0xF
        elif base == 0xC000: self.p8c = v & 0x1F
        elif base == 0xB000 and r == 3: self.nt = VHAB[(v >> 2) & 3]
        elif base in (0xD000, 0xE000): self.c[((base >> 12) - 0xD) * 4 + r] = v
    def prg(self): return self.p16(self.p16b) + [self.p8c % self.n8, self.n8 - 1]
    def chr(self): return [x % self.n1 for x in self.c]

def vrc6_variant(mapper):
    class K(VRC6): pass
    K.mapper = mapper
    return K

class M75(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.p, self.lo, self.hi = [0, 0, 0], [0, 1], [0, 0]
    def write(self, a, v):
        if a < 0x8000: return
        base = a & 0xF000
        if base == 0x8000: self.p[0] = v & 0xF
        elif base == 0xA000: self.p[1] = v & 0xF
        elif base == 0xC000: self.p[2] = v & 0xF
        elif base == 0x9000:
            if not self.four: self.nt = H if v & 1 else V
            self.hi = [(v >> 1) & 1, (v >> 2) & 1]
        elif base == 0xE000: self.lo[0] = v & 0xF
        elif base == 0xF000: self.lo[1] = v & 0xF
    def prg(self): return [self.p[0] % self.n8, self.p[1] % self.n8, self.p[2] % self.n8, self.n8 - 1]
    def chr(self): return self.c4(self.lo[0] | self.hi[0] << 4) + self.c4(self.lo[1] | self.hi[1] << 4)

class M73(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.b = 0
    def write(self, a, v):
        if a >= 0x8000 and (a & 0xF000) == 0xF000: self.b = v & 7
    def prg(self): return self.p16(self.b) + self.p16(self.n8 // 2 - 1)


# ---------------------------------------------------------------- Irem / Taito / Sunsoft
class M32(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.r, self.mode, self.c = [0, 0], 0, list(range(8))
    def write(self, a, v):
        if a < 0x8000: return
        base = a & 0xF000
        if base == 0x8000: self.r[0] = v & 0x1F
        elif base == 0x9000: self.mode = (v >> 1) & 1; self.nt = H if v & 1 else V
        elif base == 0xA000: self.r[1] = v & 0x1F
        elif base == 0xB000: self.c[a & 7] = v
    def prg(self):
        n = self.n8
        if self.mode: return [n - 2, self.r[1] % n, self.r[0] % n, n - 1]
        return [self.r[0] % n, self.r[1] % n, n - 2, n - 1]
    def chr(self): return [x % self.n1 for x in self.c]

class M33(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.p, self.c = [0, 1], [0, 1, 2, 3, 4, 5, 6, 7]
    def write(self, a, v):
        if a < 0x8000: return
        k = a & 0xA003
        if k == 0x8000: self.p[0] = v & 0x3F; self.nt = H if v & 0x40 else V
        elif k == 0x8001: self.p[1] = v & 0x3F
        elif k == 0x8002: self.c[0:2] = [v * 2, v * 2 + 1]
        elif k == 0x8003: self.c[2:4] = [v * 2, v * 2 + 1]
        elif 0xA000 <= k <= 0xA003: self.c[4 + (a & 3)] = v
    def prg(self): return [self.p[0] % self.n8, self.p[1] % self.n8, self.n8 - 2, self.n8 - 1]
    def chr(self): return [x % self.n1 for x in self.c]

class M67(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.c, self.b = [0, 1, 2, 3, 4, 5, 6, 7], 0
    def write(self, a, v):
        if a < 0x8000: return
        k = a & 0xF800
        if k in (0x8800, 0x9800, 0xA800, 0xB800):
            i = (k - 0x8800) // 0x1000 * 2
            self.c[i:i + 2] = [v * 2, v * 2 + 1]
        elif k == 0xE800: self.nt = VHAB[v & 3]
        elif k == 0xF800: self.b = v & 0xF
    def prg(self): return self.p16(self.b) + self.p16(self.n8 // 2 - 1)
    def chr(self): return [x % self.n1 for x in self.c]

class M69(Model):
    def __init__(self, *a, **k): super().__init__(*a, **k); self.cmd, self.c, self.p = 0, list(range(8)), [0, 1, 2]
    def write(self, a, v):
        if a < 0x8000: return
        if a < 0xA000: self.cmd = v & 0xF
        elif a < 0xC000:
            c = self.cmd
            if c < 8: self.c[c] = v
            elif 9 <= c <= 11: self.p[c - 9] = v & 0x3F
            elif c == 12: self.nt = VHAB[v & 3]
    def prg(self): return [x % self.n8 for x in self.p] + [self.n8 - 1]
    def chr(self): return [x % self.n1 for x in self.c]


# ---------------------------------------------------------------- registry
# mapper -> (model class, prg KiB, chr KiB (0 = CHR RAM))
REG = {
    0: (M0, 32, 8), 1: (M1, 256, 128), 2: (M2, 128, 0), 3: (M3, 32, 32), 4: (M4, 256, 256), 7: (M7, 128, 0),
    9: (M9, 128, 128), 10: (M10, 128, 128), 11: (M11, 128, 128), 21: (vrc24_variant(21), 256, 256),
    22: (vrc24_variant(22), 256, 256), 23: (vrc24_variant(23), 256, 256), 24: (vrc6_variant(24), 256, 256),
    25: (vrc24_variant(25), 256, 256), 26: (vrc6_variant(26), 256, 256), 32: (M32, 128, 128), 33: (M33, 128, 128), 34: (M34, 128, 0),
    38: (M38, 128, 32), 66: (M66, 128, 32), 67: (M67, 128, 128), 69: (M69, 256, 256), 70: (M70, 128, 128),
    71: (M71, 128, 0), 73: (M73, 128, 0), 75: (M75, 128, 128), 76: (mmc3_variant(76), 128, 128),
    79: (M79, 64, 64), 87: (M87, 32, 32), 88: (mmc3_variant(88), 128, 128), 93: (M93, 128, 0), 94: (M94, 128, 0),
    95: (mmc3_variant(95), 128, 128), 118: (mmc3_variant(118), 256, 256), 119: (mmc3_variant(119), 128, 64),
    140: (M140, 128, 128), 152: (M152, 128, 128), 154: (mmc3_variant(154), 128, 128), 180: (M180, 128, 0),
    184: (M184, 128, 128), 206: (mmc3_variant(206), 128, 128),
}
