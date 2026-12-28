#!/usr/bin/env python3
"""
End-to-end tests for the Game Boy Advance (-machine gba) CPU core (ARM7TDMI: ARM + Thumb).

The tests build their own cartridges, run them in the emulator and compare every result register, the CPSR flags
and 64 bytes of memory with an independent Python model of the instruction set.  A tiny stub BIOS (generated
here, only the exception vectors) lets the test cartridge catch undefined-instruction and SWI exceptions.
The real BIOS (if given) is used for a boot smoke test.

usage: python3 tests/gba_test.py [gba_bios.bin] [path/to/vnes] [seed]
"""
import os, random, re, socket, struct, subprocess, sys, tempfile, time

REAL_BIOS = sys.argv[1] if len(sys.argv) > 1 else None
BIN = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "vnes")
SEED = int(sys.argv[3]) if len(sys.argv) > 3 else 12345
random.seed(SEED)
TMP = tempfile.mkdtemp(prefix="vnes-gba-")
PORT = [5300]
M = 0xFFFFFFFF

results = []
def check(name, ok, detail=""):
    ok = bool(ok)
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"   [{detail}]" if detail else ""), flush=True)

DATA, PATIW, OUT, CNT, MAGIC = 0x03000200, 0x03000400, 0x02000000, 0x03007F00, 0x03007FF0
CODE = 0x08000100
RECW = 28                                   # r0-r8, r13, cpsr, r14, 16 memory words

# --------------------------------------------------------------------------------------------- Python ARM model
def ror(v, n):
    n &= 31
    return ((v >> n) | (v << (32 - n))) & M if n else v & M

def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v

def shift_imm(t, v, amt, c):
    if t == 0:
        return (v, c) if amt == 0 else ((v << amt) & M, (v >> (32 - amt)) & 1)
    if t == 1:
        return (0, v >> 31) if amt == 0 else (v >> amt, (v >> (amt - 1)) & 1)
    if t == 2:
        if amt == 0: amt = 32
        if amt >= 32: s = v >> 31; return (M if s else 0, s)
        return ((sext(v, 32) >> amt) & M, (v >> (amt - 1)) & 1)
    if amt == 0: return (((c << 31) | (v >> 1)) & M, v & 1)
    return (ror(v, amt), (v >> (amt - 1)) & 1)

def shift_reg(t, v, amt, c):
    amt &= 0xFF
    if amt == 0: return v, c
    if t == 0:
        if amt < 32: return (v << amt) & M, (v >> (32 - amt)) & 1
        return (0, v & 1) if amt == 32 else (0, 0)
    if t == 1:
        if amt < 32: return v >> amt, (v >> (amt - 1)) & 1
        return (0, v >> 31) if amt == 32 else (0, 0)
    if t == 2:
        if amt >= 32: s = v >> 31; return (M if s else 0), s
        return (sext(v, 32) >> amt) & M, (v >> (amt - 1)) & 1
    amt &= 31
    if amt == 0: return v, v >> 31
    return ror(v, amt), (v >> (amt - 1)) & 1

def cond_true(c, f):
    n, z, cc, v = f
    return [z, not z, cc, not cc, n, not n, v, not v, cc and not z, (not cc) or z, n == v, n != v,
            (not z) and n == v, z or n != v, True][c]

def alu(opc, a, b, c, shc):
    """returns (result, (n,z,c,v) with None = unchanged, write_back)"""
    def logic(r): r &= M; return r, (r >> 31, int(r == 0), shc, None)
    def add(x, y, cin):
        t = x + y + cin; r = t & M
        return r, (r >> 31, int(r == 0), t >> 32, ((~(x ^ y)) & (x ^ r)) >> 31 & 1)
    def sub(x, y, carry):                                   # x + ~y + carry
        t = x + ((~y) & M) + carry; r = t & M
        return r, (r >> 31, int(r == 0), t >> 32, ((x ^ y) & (x ^ r)) >> 31 & 1)
    if opc == 0: r, f = logic(a & b); return r, f, True
    if opc == 1: r, f = logic(a ^ b); return r, f, True
    if opc == 2: r, f = sub(a, b, 1); return r, f, True
    if opc == 3: r, f = sub(b, a, 1); return r, f, True
    if opc == 4: r, f = add(a, b, 0); return r, f, True
    if opc == 5: r, f = add(a, b, c); return r, f, True
    if opc == 6: r, f = sub(a, b, c); return r, f, True
    if opc == 7: r, f = sub(b, a, c); return r, f, True
    if opc == 8: r, f = logic(a & b); return r, f, False
    if opc == 9: r, f = logic(a ^ b); return r, f, False
    if opc == 10: r, f = sub(a, b, 1); return r, f, False
    if opc == 11: r, f = add(a, b, 0); return r, f, False
    if opc == 12: r, f = logic(a | b); return r, f, True
    if opc == 13: r, f = logic(b); return r, f, True
    if opc == 14: r, f = logic(a & ~b); return r, f, True
    r, f = logic(~b); return r, f, True

EDGE = [0, 1, 2, 3, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000, 0x80000001,
        0xFFFFFFFE, 0xFFFFFFFF, 0x55555555, 0xAAAAAAAA, 0x12345678]
SHAMT = [0, 1, 2, 5, 15, 16, 31, 32, 33, 63, 64, 100, 255, 256, 257, 0x1FF, 0xFF01]
def rv(): return random.choice(EDGE) if random.random() < 0.4 else random.getrandbits(32)

PAT = bytes(random.getrandbits(8) for _ in range(64))

class St:
    def __init__(self):
        self.r = [rv() for _ in range(9)] + [0] * 6        # r0..r14 (r9-r12 unused)
        self.r[13] = rv(); self.r[14] = 0
        self.f = [random.randrange(2) for _ in range(4)]    # n z c v
        self.mem = bytearray(PAT)
    def setf(self, f):
        for i in range(4):
            if f[i] is not None: self.f[i] = f[i]
    def rd8(self, a): assert DATA <= a < DATA + 64, hex(a); return self.mem[a - DATA]
    def rd16(self, a): a &= ~1; return self.rd8(a) | self.rd8(a + 1) << 8
    def rd32(self, a): a &= ~3; return self.rd16(a) | self.rd16(a + 2) << 16
    def wr8(self, a, v): assert DATA <= a < DATA + 64, hex(a); self.mem[a - DATA] = v & 0xFF
    def wr16(self, a, v): a &= ~1; self.wr8(a, v); self.wr8(a + 1, v >> 8)
    def wr32(self, a, v): a &= ~3; self.wr16(a, v); self.wr16(a + 2, v >> 16)
    def ldr(self, a): return ror(self.rd32(a), 8 * (a & 3))
    def ldrh(self, a): return ror(self.rd16(a), 8 * (a & 1))
    def ldrsh(self, a): return sext(self.rd8(a), 8) & M if a & 1 else sext(self.rd16(a), 16) & M
    def ldrsb(self, a): return sext(self.rd8(a), 8) & M
    def flags_word(self): return (self.f[0] << 31) | (self.f[1] << 30) | (self.f[2] << 29) | (self.f[3] << 28)

def reg_value(st, i, pc_read):                      # i == 15 -> pc_read
    return pc_read if i == 15 else st.r[i]

# --------------------------------------------------------------------------------------------- code generator
def arm_dp(cond, opc, s, rn, rd, op2, imm): return cond << 28 | imm << 25 | opc << 21 | s << 20 | rn << 16 | rd << 12 | op2

def mov_imm32(rd, v):                                # mov + orr pieces, flags untouched
    out, first = [], True
    for sh in (24, 16, 8, 0):
        part = v & (0xFF << sh)
        if part:
            rot = ((32 - sh) // 2) & 15
            out.append(arm_dp(14, 13 if first else 12, 0, 0 if first else rd, rd, rot << 8 | (part >> sh), 1)); first = False
    if first: out.append(arm_dp(14, 13, 0, 0, rd, 0, 1))
    return out

PRELUDE = (mov_imm32(10, PATIW) + mov_imm32(9, DATA) + [0xE89A00FF, 0xE8A900FF, 0xE28AA020, 0xE89A00FF, 0xE8A900FF]
           + [0xE8BC01FF, 0xE8BC2200, 0xE128F009, 0xE3A0E000])
POSTLUDE = ([0xE10F9000, 0xE8AB01FF, 0xE48BD004, 0xE48B9004, 0xE48BE004] + mov_imm32(10, DATA)
            + [0xE89A00FF, 0xE8AB00FF, 0xE28AA020, 0xE89A00FF, 0xE8AB00FF])
ZERO_CNT = mov_imm32(9, CNT) + [0xE3A0A000, 0xE589A000, 0xE589A010]
READ_CNT = [0xE5990000, 0xE5991010]
PROLOGUE_LEN = 6 + len(mov_imm32(11, OUT)) + len(mov_imm32(9, PATIW)) + 4
CASES = CODE + 4 * PROLOGUE_LEN                      # address of the first test case

class Gen:
    def __init__(self):
        self.code, self.table, self.exp, self.mask, self.names = [], [], [], [], []
    def addr(self): return CASES + 4 * len(self.code)
    def body_addr(self, kind, pre=0):
        a = self.addr() + 4 * (len(PRELUDE) + pre)
        return a if kind == "arm" else a + 12        # Thumb snippet starts after add/add/bx
    def emit(self, name, st, kind, body, apply, pre=(), post=(), mask=None):
        exp = St.__new__(St); exp.r = list(st.r); exp.f = list(st.f); exp.mem = bytearray(st.mem)
        apply(exp)
        self.table += [st.r[i] for i in range(9)] + [st.flags_word(), st.r[13]]
        self.code += PRELUDE + list(pre)
        if kind == "thumb":
            h = list(body)
            if 0x4740 not in h: h.append(0x4740)           # bx r8: back to the ARM test program
            if len(h) % 2: h.append(0x46C0)
            self.code += [0xE28F8000 | (len(h) * 2 + 4), 0xE28FA001, 0xE12FFF1A]
            for i in range(0, len(h), 2): self.code.append(h[i] | h[i + 1] << 16)
        else:
            self.code += list(body)
        self.code += list(post) + POSTLUDE
        words = [exp.r[i] for i in range(9)] + [exp.r[13], 0x1F | exp.flags_word(), exp.r[14]]
        words += list(struct.unpack("<16I", bytes(exp.mem)))
        m = [M] * RECW
        m[10] = 0xF00000FF
        if kind == "thumb": m[8] = 0                 # r8 carries the Thumb stub's return address
        if mask:
            for k, v in mask.items(): m[k] = v
        self.exp.append(words); self.mask.append(m); self.names.append(name)
    def build(self):
        table_addr = CASES + 4 * (len(self.code) + 8)
        patrom = table_addr + 4 * len(self.table)
        pro = [0xE321F01F, 0xE59FC004, 0xE59FA004, 0xEA000001, table_addr, patrom] + mov_imm32(11, OUT)
        pro += mov_imm32(9, PATIW) + [0xE8BA00FF, 0xE8A900FF, 0xE8BA00FF, 0xE8A900FF]
        assert len(pro) == PROLOGUE_LEN
        epi = mov_imm32(0, MAGIC) + [0xE3A010AB, 0xE5801000, 0xEAFFFFFE]
        words = pro + self.code + epi
        words += [0] * ((table_addr - CODE) // 4 - len(words))
        words += self.table + list(struct.unpack("<16I", PAT))
        return words

def rest(): return random.choice([0, 1, 2, 3, 4, 5, 6, 7, 8])

# ---------------------------------------------------------------- ARM data processing
def gen_dp(g):
    cond = 14 if random.random() < 0.7 else random.randrange(14)
    opc = random.randrange(16)
    s = 1 if 8 <= opc <= 11 else random.randrange(2)
    form = random.choice(["imm", "rsi", "rsr"])
    rd = random.randrange(9) if not 8 <= opc <= 11 else 0
    rn = 15 if random.random() < 0.05 else random.randrange(9)
    if opc in (13, 15): rn = 0
    st = St(); pc = g.body_addr("arm")
    if form == "imm":
        imm, rot = random.randrange(256), random.randrange(16)
        b = ror(imm, 2 * rot); shc_fn = lambda c: c if rot == 0 else b >> 31
        a = pc + 8 if rn == 15 else st.r[rn]; op2, I = rot << 8 | imm, 1
        bsh = lambda s_: (b, shc_fn(s_.f[2]))
    elif form == "rsi":
        rm = 15 if random.random() < 0.05 else random.randrange(9)
        t, amt = random.randrange(4), random.choice([0, 1, 2, 7, 15, 16, 30, 31, random.randrange(32)])
        v = pc + 8 if rm == 15 else st.r[rm]; a = pc + 8 if rn == 15 else st.r[rn]
        op2, I = amt << 7 | t << 5 | rm, 0
        bsh = lambda s_: shift_imm(t, v, amt, s_.f[2])
    else:
        rm, rs = random.randrange(9), random.randrange(9)
        t = random.randrange(4); st.r[rs] = random.choice(SHAMT) | (random.getrandbits(24) << 8 if random.random() < 0.2 else 0)
        v = st.r[rm]; a = pc + 12 if rn == 15 else st.r[rn]; amt = st.r[rs]
        op2, I = rs << 8 | t << 5 | 1 << 4 | rm, 0
        bsh = lambda s_: shift_reg(t, v, amt, s_.f[2])
    insn = arm_dp(cond, opc, s, rn, rd, op2, I)
    def ap(s_):
        if not cond_true(cond, s_.f): return
        b_, shc = bsh(s_)
        r, f, wb = alu(opc, a, b_, s_.f[2], shc)
        if s: s_.setf(f)
        if wb: s_.r[rd] = r
    g.emit(f"ARM DP opc={opc} S={s} cond={cond} {form}", st, "arm", [insn], ap)

# ---------------------------------------------------------------- ARM multiply
def gen_mul(g):
    st = St(); regs = random.sample(range(9), 4)
    kind = random.choice(["mul", "mla", "umull", "umlal", "smull", "smlal"]); s = random.randrange(2)
    if kind in ("mul", "mla"):
        rd, rm, rs, rn = regs
        insn = 0xE0000090 | (kind == "mla") << 21 | s << 20 | rd << 16 | rn << 12 | rs << 8 | rm
        def ap(s_):
            r = (s_.r[rm] * s_.r[rs] + (s_.r[rn] if kind == "mla" else 0)) & M
            s_.r[rd] = r
            if s: s_.f[0], s_.f[1] = r >> 31, int(r == 0)
        g.emit(f"ARM {kind.upper()} S={s}", st, "arm", [insn], ap, mask={10: 0xD00000FF} if s else None)
    else:
        rdh, rdl, rs, rm = regs
        sg = kind[0] == "s"; acc = kind.endswith("lal")
        insn = 0xE0800090 | sg << 22 | acc << 21 | s << 20 | rdh << 16 | rdl << 12 | rs << 8 | rm
        def ap(s_):
            x, y = s_.r[rm], s_.r[rs]
            if sg: x, y = sext(x, 32), sext(y, 32)
            r = x * y + ((s_.r[rdh] << 32 | s_.r[rdl]) if acc else 0)
            r &= (1 << 64) - 1
            s_.r[rdl], s_.r[rdh] = r & M, r >> 32
            if s: s_.f[0], s_.f[1] = r >> 63, int(r == 0)
        g.emit(f"ARM {kind.upper()} S={s}", st, "arm", [insn], ap, mask={10: 0xC00000FF} if s else None)

# ---------------------------------------------------------------- ARM single data transfer / halfword / block / swap
def gen_sdt(g):
    cond = 14 if random.random() < 0.8 else random.randrange(14)
    L, B, P, U = [random.randrange(2) for _ in range(4)]
    W = random.randrange(2) if P else 0
    regoff = random.randrange(2)
    rn, rd, rm = random.sample(range(9), 3)
    if not (W or not P) and random.random() < 0.3: rd = rn
    st = St(); base = DATA + 32 + random.randrange(4); st.r[rn] = base
    if regoff:
        t = random.randrange(3)
        if t == 0: amt = random.randrange(3); v = random.randrange(6)
        else: amt = random.randrange(1, 4); v = random.randrange(0, 21) << amt
        st.r[rm] = v; off = shift_imm(t, v, amt, st.f[2])[0]; off12 = amt << 7 | t << 5 | rm
    else:
        off = random.randrange(21); off12 = off
    insn = cond << 28 | 1 << 26 | regoff << 25 | P << 24 | U << 23 | B << 22 | W << 21 | L << 20 | rn << 16 | rd << 12 | off12
    def ap(s_):
        if not cond_true(cond, s_.f): return
        nb = (base + off if U else base - off) & M; addr = nb if P else base
        val = s_.r[rd]
        if L:
            if P and not W and False: pass
            v = s_.rd8(addr) if B else s_.ldr(addr)
            if P and W or not P: s_.r[rn] = nb
            s_.r[rd] = v
        else:
            if B: s_.wr8(addr, val)
            else: s_.wr32(addr, val)
            if P and W or not P: s_.r[rn] = nb
    g.emit(f"ARM {'LDR' if L else 'STR'}{'B' if B else ''} P={P} U={U} W={W} reg={regoff}", st, "arm", [insn], ap)

def gen_half(g):
    cond = 14 if random.random() < 0.8 else random.randrange(14)
    L = random.randrange(2); sh = random.choice([1, 2, 3]) if L else 1
    P, U = random.randrange(2), random.randrange(2); W = random.randrange(2) if P else 0
    regoff = random.randrange(2)
    rn, rd, rm = random.sample(range(9), 3)
    st = St(); base = DATA + 32 + random.randrange(4); st.r[rn] = base
    if regoff: off = random.randrange(21); st.r[rm] = off; hi, lo, I = 0, rm, 0
    else: off = random.randrange(21); hi, lo, I = off >> 4, off & 15, 1
    insn = (cond << 28 | P << 24 | U << 23 | I << 22 | W << 21 | L << 20 | rn << 16 | rd << 12 | hi << 8 | 0x90 | sh << 5 | lo)
    def ap(s_):
        if not cond_true(cond, s_.f): return
        nb = (base + off if U else base - off) & M; addr = nb if P else base
        if L:
            v = {1: s_.ldrh, 2: s_.ldrsb, 3: s_.ldrsh}[sh](addr)
            if P and W or not P: s_.r[rn] = nb
            s_.r[rd] = v
        else:
            s_.wr16(addr, s_.r[rd])
            if P and W or not P: s_.r[rn] = nb
    g.emit(f"ARM {'LDR' if L else 'STR'}{['', 'H', 'SB', 'SH'][sh]} P={P} U={U} W={W} reg={regoff}", st, "arm", [insn], ap)

def block_model(s_, rn, lst, P, U, W, L, base):
    n = len(lst); final = (base + 4 * n if U else base - 4 * n) & M
    start = (base + (4 if P else 0)) if U else (base - 4 * n + (0 if P else 4))
    a = start & ~3
    if L:
        if W and rn not in lst: s_.r[rn] = final
        for r in lst: s_.r[r] = s_.rd32(a); a += 4
    else:
        for r in lst:
            v = s_.r[r]
            if r == rn and W and r != lst[0]: v = final
            s_.wr32(a, v); a += 4
        if W: s_.r[rn] = final

def gen_block(g):
    cond = 14 if random.random() < 0.85 else random.randrange(14)
    P, U, W, L = [random.randrange(2) for _ in range(4)]
    n = random.randrange(1, 6); lst = sorted(random.sample(range(9), n)); rn = random.randrange(9)
    st = St(); base = DATA + 32 + random.randrange(4); st.r[rn] = base
    insn = cond << 28 | 0x8000000 | P << 24 | U << 23 | W << 21 | L << 20 | rn << 16 | sum(1 << r for r in lst)
    def ap(s_):
        if cond_true(cond, s_.f): block_model(s_, rn, lst, P, U, W, L, base)
    g.emit(f"ARM {'LDM' if L else 'STM'} P={P} U={U} W={W} list={lst} rn={rn}", st, "arm", [insn], ap)

def gen_swp(g):
    B = random.randrange(2); rn, rd, rm = random.sample(range(9), 3)
    st = St(); base = DATA + 32 + random.randrange(4); st.r[rn] = base
    insn = 0xE1000090 | B << 22 | rn << 16 | rd << 12 | rm
    def ap(s_):
        if B: t = s_.rd8(base); s_.wr8(base, s_.r[rm])
        else: t = s_.ldr(base); s_.wr32(base, s_.r[rm])
        s_.r[rd] = t
    g.emit(f"ARM SWP{'B' if B else ''}", st, "arm", [insn], ap)

def gen_arm_branch(g):
    cond = random.randrange(15); link = random.randrange(2)
    st = St(); pc = g.body_addr("arm")
    body = [cond << 28 | 0xA000000 | link << 24 | 0, 0xE1A0D000]            # b/bl +1 instruction (skips the mov r13,r0)
    def ap(s_):
        if cond_true(cond, s_.f):
            if link: s_.r[14] = pc + 4
        else:
            s_.r[13] = s_.r[0]
    g.emit(f"ARM B{'L' if link else ''} cond={cond}", st, "arm", body, ap)

def gen_arm_exc(g):
    st = St(); kind = random.choice(["cdp", "ldc", "mrc", "mcr", "udf", "undef_reg", "swi", "cond_skip"])
    insn = {"cdp": 0xEE000000, "ldc": 0xED900000, "mrc": 0xEE100010, "mcr": 0xEE000010, "udf": 0xE7F000F0,
            "undef_reg": 0xE6000010, "swi": 0xEF123456, "cond_skip": 0x0F000000 | 0x00000001}[kind]
    if kind == "cond_skip": st.f[1] = 0; insn = 0x0F000001                  # SWIEQ with Z clear: must not trap
    und, swi = (0, 1) if kind in ("swi",) else (0, 0) if kind == "cond_skip" else (1, 0)
    g.emit(f"ARM exception: {kind}", st, "arm", [insn], lambda s_: (s_.r.__setitem__(0, und), s_.r.__setitem__(1, swi)),
           pre=ZERO_CNT, post=READ_CNT)

# ---------------------------------------------------------------- Thumb
def th_pack(g, name, st, halves, ap, **kw): g.emit(name, st, "thumb", halves, ap, **kw)
def setnz(s_, r): s_.f[0], s_.f[1] = r >> 31, int(r == 0)

def gen_thumb(g):
    st = St(); f = random.randrange(15)
    pc_s = g.body_addr("thumb")
    if f == 0:
        t = random.randrange(3); imm = random.randrange(32); rd, rs = random.randrange(8), random.randrange(8)
        h = [t << 11 | imm << 6 | rs << 3 | rd]
        def ap(s_): r, c = shift_imm(t, s_.r[rs], imm, s_.f[2]); s_.r[rd] = r; setnz(s_, r); s_.f[2] = c
        th_pack(g, f"Thumb shift imm t={t} #{imm}", st, h, ap)
    elif f == 1:
        sub, I = random.randrange(2), random.randrange(2); rd, rs, x = random.randrange(8), random.randrange(8), random.randrange(8)
        h = [0x1800 | I << 10 | sub << 9 | x << 6 | rs << 3 | rd]
        def ap(s_):
            b = x if I else s_.r[x]
            r, fl, _ = alu(2 if sub else 4, s_.r[rs], b, 0, 0); s_.r[rd] = r; s_.setf(fl)
        th_pack(g, f"Thumb {'SUB' if sub else 'ADD'} {'imm3' if I else 'reg'}", st, h, ap)
    elif f == 2:
        op = random.randrange(4); rd = random.randrange(8); imm = random.randrange(256)
        h = [0x2000 | op << 11 | rd << 8 | imm]
        def ap(s_):
            opc = [13, 10, 4, 2][op]; r, fl, wb = alu(opc, s_.r[rd], imm, 0, s_.f[2])
            if op == 0: setnz(s_, r)
            else: s_.setf(fl)
            if wb: s_.r[rd] = r
        th_pack(g, f"Thumb imm8 op={op}", st, h, ap)
    elif f in (3, 4):
        opc = random.randrange(16); rd, rs = random.randrange(8), random.randrange(8)
        if f == 4 and opc in (2, 3, 4, 7): st.r[rs] = random.choice(SHAMT)
        h = [0x4000 | opc << 6 | rs << 3 | rd]
        def ap(s_):
            a, b, c = s_.r[rd], s_.r[rs], s_.f[2]
            if opc in (2, 3, 4, 7):
                r, c2 = shift_reg({2: 0, 3: 1, 4: 2, 7: 3}[opc], a, b, c); s_.r[rd] = r; setnz(s_, r); s_.f[2] = c2
            elif opc == 9: r, fl, _ = alu(2, 0, b, c, 0); s_.r[rd] = r; s_.setf(fl)
            elif opc == 13: r = (a * b) & M; s_.r[rd] = r; setnz(s_, r)
            else:
                o = {0: 0, 1: 1, 5: 5, 6: 6, 8: 8, 10: 10, 11: 11, 12: 12, 14: 14, 15: 15}[opc]
                r, fl, wb = alu(o, a, b, c, c); s_.setf(fl)
                if wb: s_.r[rd] = r
        th_pack(g, f"Thumb ALU opc={opc}", st, h, ap, mask={10: 0xD00000FF} if opc == 13 else None)
    elif f == 5:
        op = random.choice([0, 1, 2]); pool = [0, 1, 2, 3, 4, 5, 6, 7, 13, 14]
        rd = random.choice(pool); rs = random.choice(pool + [15])
        if rd < 8 and rs < 8: rs = 13
        h = [0x4400 | op << 8 | (rd >> 3) << 7 | (rs >> 3) << 6 | (rs & 7) << 3 | (rd & 7)]
        def ap(s_):
            b = pc_s + 4 if rs == 15 else s_.r[rs]
            if op == 0: s_.r[rd] = (s_.r[rd] + b) & M
            elif op == 1: _, fl, _ = alu(10, s_.r[rd], b, 0, 0); s_.setf(fl)
            else: s_.r[rd] = b
        th_pack(g, f"Thumb hi-reg op={op} rd={rd} rs={rs}", st, h, ap)
    elif f == 6:
        rd = random.randrange(8); lit = rv(); pad = random.randrange(2)
        if not pad: h = [0x4800 | rd << 8 | 0, 0x4740, lit & 0xFFFF, lit >> 16]
        else: h = [0x46C0, 0x4800 | rd << 8 | 1, 0x4740, 0x46C0, lit & 0xFFFF, lit >> 16]
        def ap(s_): s_.r[rd] = lit
        th_pack(g, "Thumb LDR pc-relative", st, h, ap, post=[])
    elif f == 7:
        sel = random.choice(["str", "strb", "ldr", "ldrb", "strh", "ldsb", "ldrh", "ldsh"])
        rd, rn, rm = random.sample(range(8), 3); st.r[rn] = DATA + 32 + random.randrange(4); off = random.randrange(13); st.r[rm] = off
        enc = {"str": 0x5000, "strb": 0x5400, "ldr": 0x5800, "ldrb": 0x5C00, "strh": 0x5200, "ldsb": 0x5600, "ldrh": 0x5A00, "ldsh": 0x5E00}[sel]
        h = [enc | rm << 6 | rn << 3 | rd]; base = st.r[rn]
        def ap(s_):
            a = base + off
            if sel == "str": s_.wr32(a, s_.r[rd])
            elif sel == "strb": s_.wr8(a, s_.r[rd])
            elif sel == "strh": s_.wr16(a, s_.r[rd])
            elif sel == "ldr": s_.r[rd] = s_.ldr(a)
            elif sel == "ldrb": s_.r[rd] = s_.rd8(a)
            elif sel == "ldsb": s_.r[rd] = s_.ldrsb(a)
            elif sel == "ldrh": s_.r[rd] = s_.ldrh(a)
            else: s_.r[rd] = s_.ldrsh(a)
        th_pack(g, f"Thumb {sel} reg", st, h, ap)
    elif f == 8:
        sel = random.choice(["str", "ldr", "strb", "ldrb", "strh", "ldrh"]); rd, rn = random.sample(range(8), 2)
        mult = {"str": 4, "ldr": 4, "strb": 1, "ldrb": 1, "strh": 2, "ldrh": 2}[sel]; imm = random.randrange(0, 13)
        st.r[rn] = DATA + random.randrange(12) + (0 if mult == 4 else 0); base = st.r[rn]
        enc = {"str": 0x6000, "ldr": 0x6800, "strb": 0x7000, "ldrb": 0x7800, "strh": 0x8000, "ldrh": 0x8800}[sel]
        h = [enc | imm << 6 | rn << 3 | rd]
        def ap(s_):
            a = base + imm * mult
            if sel == "str": s_.wr32(a, s_.r[rd])
            elif sel == "ldr": s_.r[rd] = s_.ldr(a)
            elif sel == "strb": s_.wr8(a, s_.r[rd])
            elif sel == "ldrb": s_.r[rd] = s_.rd8(a)
            elif sel == "strh": s_.wr16(a, s_.r[rd])
            else: s_.r[rd] = s_.ldrh(a)
        th_pack(g, f"Thumb {sel} imm", st, h, ap)
    elif f == 9:
        L = random.randrange(2); rd = random.randrange(8); imm = random.randrange(13); st.r[13] = DATA + random.randrange(12)
        sp = st.r[13]; h = [0x9000 | L << 11 | rd << 8 | imm]
        def ap(s_):
            if L: s_.r[rd] = s_.ldr(sp + imm * 4)
            else: s_.wr32(sp + imm * 4, s_.r[rd])
        th_pack(g, f"Thumb {'LDR' if L else 'STR'} sp-relative", st, h, ap)
    elif f == 10:
        sp_ = random.randrange(2); rd = random.randrange(8); imm = random.randrange(256)
        h = [0xA000 | sp_ << 11 | rd << 8 | imm]
        def ap(s_): s_.r[rd] = ((s_.r[13] if sp_ else ((pc_s + 4) & ~3)) + imm * 4) & M
        th_pack(g, f"Thumb ADD rd,{'SP' if sp_ else 'PC'},#imm", st, h, ap)
    elif f == 11:
        sub = random.randrange(2); imm = random.randrange(128); h = [0xB000 | sub << 7 | imm]
        def ap(s_): s_.r[13] = (s_.r[13] - imm * 4 if sub else s_.r[13] + imm * 4) & M
        th_pack(g, "Thumb ADD SP,#imm", st, h, ap)
    elif f == 12:
        L = random.randrange(2); n = random.randrange(1, 5); lst = sorted(random.sample(range(8), n))
        R = 0 if L else random.randrange(2); st.r[13] = DATA + 32; sp = st.r[13]
        h = [0xB400 | L << 11 | R << 8 | sum(1 << r for r in lst)]
        def ap(s_):
            cnt = len(lst) + R
            if L:
                a = sp
                for r in lst: s_.r[r] = s_.rd32(a); a += 4
                s_.r[13] = a
            else:
                a = sp - 4 * cnt; s_.r[13] = a
                for r in lst: s_.wr32(a, s_.r[r]); a += 4
                if R: s_.wr32(a, s_.r[14])
        th_pack(g, f"Thumb {'POP' if L else 'PUSH'} {lst}{' +LR' if R else ''}", st, h, ap)
    elif f == 13:
        L = random.randrange(2); n = random.randrange(1, 6); lst = sorted(random.sample(range(8), n)); rn = random.randrange(8)
        st.r[rn] = DATA + 32 + random.randrange(4); base = st.r[rn]
        h = [0xC000 | L << 11 | rn << 8 | sum(1 << r for r in lst)]
        def ap(s_): block_model(s_, rn, lst, 0, 1, 1, L, base)
        th_pack(g, f"Thumb {'LDMIA' if L else 'STMIA'} {lst} rn={rn}", st, h, ap)
    else:
        sel = random.choice(["bcond", "b", "bfwd_back", "bl", "bl_back"]); size = 5
        if sel == "bcond":
            c = random.randrange(14); h = [0xD000 | c << 8 | 1, 0x4685, 0x4740, 0x4686, 0x4740]
            def ap(s_):
                if cond_true(c, s_.f): s_.r[14] = s_.r[0]
                else: s_.r[13] = s_.r[0]
            th_pack(g, f"Thumb B cond={c}", st, h, ap)
        elif sel == "b":
            h = [0xE000 | 1, 0x4685, 0x4740, 0x4686, 0x4740]
            th_pack(g, "Thumb B", st, h, lambda s_: s_.r.__setitem__(14, s_.r[0]))
        elif sel == "bfwd_back":
            h = [0xE000 | 1, 0x4686, 0x4740, 0xE000 | ((-4) & 0x7FF)]
            th_pack(g, "Thumb B backwards", st, h, lambda s_: s_.r.__setitem__(14, s_.r[0]))
        elif sel == "bl":
            h = [0xF000, 0xF800 | 3, 0x4685, 0x4740, 0x46C0, 0x4740]
            th_pack(g, "Thumb BL forward", st, h, lambda s_: s_.r.__setitem__(14, (pc_s + 4) | 1))
        else:
            off = -10
            h = [0xE000 | 2, 0x4685, 0x4740, 0x46C0, 0xF000 | ((off >> 12) & 0x7FF), 0xF800 | ((off >> 1) & 0x7FF), 0x4740]
            th_pack(g, "Thumb BL backwards", st, h, lambda s_: (s_.r.__setitem__(13, s_.r[0]), s_.r.__setitem__(14, (pc_s + 8 + 4) | 1)))

def gen_thumb_exc(g):
    st = St(); kind = random.choice(["bkpt", "blx_suffix", "cond14", "swi", "cbz_space"])
    h, und, swi = {"bkpt": ([0xBE00], 1, 0), "blx_suffix": ([0xE800], 1, 0), "cond14": ([0xDE00], 1, 0),
                   "swi": ([0xDF12], 0, 1), "cbz_space": ([0xB100], 1, 0)}[kind]
    g.emit(f"Thumb exception: {kind}", st, "thumb", h + [0x4740], lambda s_: (s_.r.__setitem__(0, und), s_.r.__setitem__(1, swi)),
           pre=ZERO_CNT, post=READ_CNT)


def gen_special(g):
    """writes to PC (mov/ldr/ldm/bx/pop/bx-thumb) and MSR/MRS; jump targets are stored by the test program itself"""
    kind = random.choice(["movpc", "ldrpc", "ldmpc", "bxarm", "msr", "popspc", "bxthumb"])
    st = St(); skip = 0xE1A0D000                                              # mov r13,r0 : must be skipped
    if kind == "movpc":
        pc = g.body_addr("arm"); st.r[0] = pc + 8
        g.emit("ARM MOV pc,r0", st, "arm", [0xE1A0F000, skip], lambda s_: None)
    elif kind == "ldrpc":
        pc = g.body_addr("arm", 1); st.r[1] = DATA + 32; st.r[2] = pc + 8
        g.emit("ARM LDR pc,[r1]", st, "arm", [0xE591F000, skip], lambda s_: s_.wr32(DATA + 32, pc + 8), pre=[0xE5812000])
    elif kind == "ldmpc":
        pc = g.body_addr("arm", 1); st.r[1] = DATA + 32; st.r[2] = pc + 8; v3 = struct.unpack_from("<I", st.mem, 32)[0]
        g.emit("ARM LDM {r3,pc}", st, "arm", [0xE8918008, skip],
               lambda s_: (s_.wr32(DATA + 36, pc + 8), s_.r.__setitem__(3, v3)), pre=[0xE5812004])
    elif kind == "bxarm":
        pc = g.body_addr("arm"); st.r[2] = pc + 8
        g.emit("ARM BX (to ARM)", st, "arm", [0xE12FFF12, skip], lambda s_: None)
    elif kind == "msr":
        st.r[0] = rv()
        def ap(s_): s_.f = [(s_.r[0] >> 31) & 1, (s_.r[0] >> 30) & 1, (s_.r[0] >> 29) & 1, (s_.r[0] >> 28) & 1]; s_.r[1] = 0x1F | (s_.r[0] & 0xF0000000)
        g.emit("ARM MSR cpsr_f / MRS", st, "arm", [0xE128F000, 0xE10F1000], ap, mask={1: 0xF00000FF})  # CPSR bits 8-27 are reserved
    elif kind == "popspc":
        sn = g.body_addr("thumb", 1); st.r[13] = DATA + 32; st.r[2] = (sn + 6) | 1
        g.emit("Thumb POP {pc}", st, "thumb", [0xBD00, 0x4685, 0x4740, 0x4740],
               lambda s_: (s_.wr32(DATA + 32, (sn + 6) | 1), s_.r.__setitem__(13, DATA + 36)), pre=[0xE58D2000])
    else:
        sn = g.body_addr("thumb"); st.r[2] = (sn + 6) | 1
        g.emit("Thumb BX r2 (to Thumb)", st, "thumb", [0x4710, 0x4685, 0x4740, 0x4740], lambda s_: None)

# --------------------------------------------------------------------------------------------- ROM / BIOS builders
def arm_b(cond, frm, to): return cond << 28 | 0xA000000 | (((to - (frm + 8)) >> 2) & 0xFFFFFF)

def stub_bios():
    b = bytearray(0x4000)
    for a in (0, 4, 8): b[a:a + 4] = struct.pack("<I", 0xE59FF038)
    b[0x40:0x4C] = struct.pack("<III", 0x08000000, 0x080000C0, 0x080000E0)
    return bytes(b)

def handler(counter):
    return [0xE59DD000 & 0 | 0xE59FD014, 0xE50D0004, 0xE59D0000, 0xE2800001, 0xE58D0000, 0xE51D0004, 0xE1B0F00E, counter]

def make_rom(code_words, logo=None):
    rom = bytearray(0x1000)
    rom[0:4] = struct.pack("<I", arm_b(14, 0x08000000, 0x08000100))
    rom[4:16] = bytes([0x24, 0xFF, 0xAE, 0x51, 0x69, 0x9A, 0xA2, 0x21, 0x3D, 0x84, 0x82, 0x0A])
    if logo: rom[4:4 + 156] = logo
    rom[0xA0:0xAC] = b"VNESCPUTEST\0"; rom[0xAC:0xB0] = b"VNET"; rom[0xB0:0xB2] = b"01"; rom[0xB2] = 0x96
    chk = 0
    for i in range(0xA0, 0xBD): chk = (chk - rom[i]) & 0xFF
    rom[0xBD] = (chk - 0x19) & 0xFF
    h = handler(CNT); rom[0xC0:0xC0 + 32] = struct.pack("<8I", *h)
    h = handler(CNT + 16); rom[0xE0:0xE0 + 32] = struct.pack("<8I", *h)
    rom += b"\0" * 0
    body = struct.pack(f"<{len(code_words)}I", *[w & M for w in code_words])
    rom[0x100:0x100] = b""
    return bytes(rom[:0x100]) + body

class Mon:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port)); self.s.settimeout(120); self.read()
    def read(self):
        b = b""
        while not b.endswith(b"(vnes) "):
            d = self.s.recv(65536)
            if not d: break
            b += d
        return b.decode(errors="replace").replace("\r", "")[:-7].strip()
    def __call__(self, c): self.s.sendall((c + "\n").encode()); return self.read()

def start(rom, bios):
    PORT[0] += 1
    p = subprocess.Popen([BIN, "-rom", rom, "-bios", bios, "-display", "none", "-monitor", f"tcp:127.0.0.1:{PORT[0]},server,nowait", "-S", "-speed", "max"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    for _ in range(200):
        try: return p, Mon(PORT[0])
        except OSError: time.sleep(0.05)
    raise RuntimeError("monitor did not come up: " + p.stderr.read())

def run_cases(g, label):
    words = g.build()
    rom = os.path.join(TMP, re.sub(r"\W+", "_", label) + ".gba"); open(rom, "wb").write(make_rom(words, None))
    bios = os.path.join(TMP, "stub.bin"); open(bios, "wb").write(stub_bios())
    p, m = start(rom, bios)
    ok = False
    for _ in range(400):
        m("step 4")
        f = os.path.join(TMP, "magic.bin"); m(f"memsave {MAGIC:#x} 4 {f}")
        if open(f, "rb").read(4) == struct.pack("<I", 0xAB): ok = True; break
    check(f"{label}: test program ran to completion", ok)
    if ok:
        f = os.path.join(TMP, "out.bin"); n = len(g.exp) * RECW * 4
        m(f"memsave {OUT:#x} {n} {f}"); data = open(f, "rb").read()
        bad = 0
        for i, (name, exp, mask) in enumerate(zip(g.names, g.exp, g.mask)):
            got = struct.unpack_from(f"<{RECW}I", data, i * RECW * 4)
            diff = [k for k in range(RECW) if (got[k] ^ exp[k]) & mask[k]]
            if diff:
                bad += 1
                if bad <= 12:
                    lab = lambda k: (f"r{k}" if k < 9 else ["r13", "cpsr", "r14"][k - 9] if k < 12 else f"mem[{(k - 12) * 4:#x}]")
                    print(f"  MISMATCH #{i} {name}: " + ", ".join(f"{lab(k)} got {got[k]:08X} want {exp[k]:08X}" for k in diff[:4]))
        check(f"{label}: {len(g.exp)} cases match the reference model", bad == 0, f"{bad} mismatches" if bad else "")
    m("quit"); p.wait(timeout=10)

GENERATORS = [("ARM data processing", gen_dp, 700), ("ARM multiply", gen_mul, 250), ("ARM LDR/STR", gen_sdt, 400),
              ("ARM halfword/signed", gen_half, 300), ("ARM LDM/STM", gen_block, 300), ("ARM SWP", gen_swp, 60),
              ("ARM branches", gen_arm_branch, 80), ("ARM exceptions", gen_arm_exc, 24),
              ("PC writes / MSR / MRS", gen_special, 80), ("Thumb formats 1-19", gen_thumb, 1400), ("Thumb exceptions", gen_thumb_exc, 20)]

def main():
    if not os.path.exists(BIN): print("build the emulator first (make)"); sys.exit(2)
    for name, fn, n in GENERATORS:
        g = Gen()
        for _ in range(n): fn(g)
        run_cases(g, name)
    if REAL_BIOS:
        d = open(REAL_BIOS, "rb").read()
        i = d.find(bytes([0x24, 0xFF, 0xAE, 0x51, 0x69, 0x9A, 0xA2, 0x21]))
        logo = d[i:i + 156]
        rom = os.path.join(TMP, "boot.gba")
        code = [0xEAFFFFFE] * 8
        open(rom, "wb").write(make_rom(code, logo))
        p, m = start(rom, REAL_BIOS); pc = None
        for _ in range(60):
            m("step 10"); t = m("info registers"); mm = re.search(r"next=([0-9A-F]{8})", t)
            if mm and 0x08000000 <= int(mm.group(1), 16) < 0x08000200: pc = int(mm.group(1), 16); break
        check("real BIOS boots the cartridge and hands over to $08000000+", pc is not None, f"pc={pc and hex(pc)}")
        m("quit"); p.wait(timeout=10)
    print(f"\n{sum(results)}/{len(results)} Game Boy Advance checks passed (seed {SEED})")
    sys.exit(0 if all(results) else 1)

if __name__ == "__main__":
    main()
