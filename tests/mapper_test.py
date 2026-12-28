#!/usr/bin/env python3
"""
Tests for the NES cartridge mappers. No game ROMs needed: every test builds a synthetic iNES image whose PRG/CHR banks
carry unique markers, then drives the mapper registers through the monitor and compares the resulting bank layout and
nametable mirroring with the independent models in mapper_models.py after every write (random addresses and values).
IRQ counters, MMC2 latches and VRC6 sound are checked with small 6502 programs.

usage: python3 tests/mapper_test.py [path/to/vnes]
"""
import os, random, re, socket, struct, subprocess, sys, tempfile, time, wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mapper_models as mm

BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "vnes")
TMP = tempfile.mkdtemp(prefix="vnes-map-")
PORT = [5100]
import threading
PORT_LOCK = threading.Lock()
results = []


def check(name, ok, detail=""):
    ok = bool(ok)
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"   [{detail}]" if detail else ""), flush=True)


# ---------------------------------------------------------------- ROM builder
NMI_ADDR, RESET_ADDR, IRQ_ADDR = 0xE0F0, 0xE100, 0xE200

def build_ines(mapper, prg_kb, chr_kb, vertical=True, four=False, reset=None, irq=None, battery=False):
    """markers: every 8 KiB PRG bank starts with (index+1) as 16 bit little endian, every 1 KiB CHR bank likewise"""
    n8, n1 = prg_kb // 8, chr_kb
    prg = bytearray(b"\xFF" * (n8 * 8192))
    for b in range(n8):
        prg[b * 8192:b * 8192 + 2] = struct.pack("<H", b + 1)
    last = (n8 - 1) * 8192
    prg[last + 0xF0] = 0x40                                    # NMI: RTI
    if reset: prg[last + 0x100:last + 0x100 + len(reset)] = reset
    if irq: prg[last + 0x200:last + 0x200 + len(irq)] = irq
    else: prg[last + 0x200] = 0x40
    prg[last + 0x1FFA:last + 0x1FFC] = struct.pack("<H", NMI_ADDR)
    prg[last + 0x1FFC:last + 0x1FFE] = struct.pack("<H", RESET_ADDR)
    prg[last + 0x1FFE:last + 0x2000] = struct.pack("<H", IRQ_ADDR)
    if not reset:                                              # idle loop
        prg[last + 0x100:last + 0x103] = bytes([0x4C, 0x00, 0xE1])
    chrd = bytearray(b"\xFF" * (n1 * 1024))
    for b in range(n1):
        chrd[b * 1024:b * 1024 + 2] = struct.pack("<H", b + 1)
    hdr = bytearray(b"NES\x1a")
    hdr += bytes([n8 // 2, n1 // 8 if n1 else 0,
                  ((mapper & 0xF) << 4) | (1 if vertical else 0) | (8 if four else 0) | (2 if battery else 0), mapper & 0xF0]) + bytes(8)
    return bytes(hdr) + bytes(prg) + bytes(chrd)


def write_rom(name, data):
    p = f"{TMP}/{name}"
    open(p, "wb").write(data)
    return p


class Mon:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port)); self.s.settimeout(30)
        self.prompt()
    def prompt(self):
        b = b""
        while not b.endswith(b"(vnes) "):
            d = self.s.recv(65536)
            if not d: break
            b += d
        return b.decode().replace("\r", "")
    def __call__(self, c):
        self.s.sendall((c + "\n").encode())
        return self.prompt()[:-len("(vnes) ")].strip()


class Emu:
    def __init__(self, rom, extra=()):
        with PORT_LOCK:
            PORT[0] += 1
            self.port = PORT[0]
        self.p = subprocess.Popen([BIN, "-rom", rom, "-display", "none", "-monitor", f"tcp:127.0.0.1:{self.port},server,nowait",
                                   "-snapshot", "-S", "-speed", "max"] + list(extra), stderr=subprocess.PIPE, text=True)
        for _ in range(100):
            try:
                self.m = Mon(self.port); break
            except (ConnectionRefusedError, OSError):
                time.sleep(0.05)
        else:
            raise RuntimeError("emulator did not start")
    def __call__(self, c): return self.m(c)
    def poke(self, a, v): self.m(f"poke {a:#x} {v:#x}")
    def step(self, n): return self.m(f"step {n}")
    def cpu(self, a, n):
        f = f"{TMP}/c{self.port}.bin"; self.m(f"memsave {a:#x} {n} {f}"); return open(f, "rb").read()
    def ppu(self, a, n):
        f = f"{TMP}/p{self.port}.bin"; self.m(f"pmemsave {a:#x} {n} {f}"); return open(f, "rb").read()
    def cycles(self): return int(re.search(r"cycles=(\d+)", self.m("info registers")).group(1))
    def mirroring(self): return re.search(r"mirroring: (.*)", self.m("info cart")).group(1).strip()
    def quit(self):
        try: self.m("quit")
        except Exception: pass
        try: self.p.wait(timeout=10)
        except Exception: self.p.kill()
        return self.p.stderr.read()

    def layout(self, full_chr=True):
        d = self.cpu(0x8000, 0x8000)
        prg = [(d[o] | d[o + 1] << 8) - 1 for o in (0, 0x2000, 0x4000, 0x6000)]
        if full_chr:
            c = self.ppu(0, 0x2000)
            chrs = [c[o] | c[o + 1] << 8 for o in range(0, 0x2000, 0x400)]
        else:                                                   # MMC2/4: do not touch $0FD8.. (the latches watch fetches)
            chrs = []
            for o in range(0, 0x2000, 0x400):
                c = self.ppu(o, 2)
                chrs.append(c[0] | c[1] << 8)
        return prg, [x - 1 if x else "ram" for x in chrs]

    def nt_probe(self, tag):
        base = 0x10 + (tag * 4) % 0xC0
        for i in range(4):
            self.poke(0x2006, 0x20 + i * 4); self.poke(0x2006, 0x00); self.poke(0x2007, base + i)
        return tuple(self.ppu(0x2000 + i * 0x400, 1)[0] - base for i in range(4))


NT_NAMES = {mm.A: "single-screen A", mm.B: "single-screen B", mm.V: "vertical", mm.H: "horizontal", mm.F4: "four-screen"}

def expected_probe(nt):
    out = []
    for i in range(4):
        last = max(k for k in range(4) if nt[k] == nt[i])
        out.append(last)
    return tuple(out)


# ---------------------------------------------------------------- banking fuzz against the models
HOT = {
    79: lambda r: 0x4100 | r.getrandbits(8) | (r.getrandbits(4) << 9),
    38: lambda r: 0x7000 + r.randrange(0x1000),
    87: lambda r: 0x6000 + r.randrange(0x2000),
    140: lambda r: 0x6000 + r.randrange(0x2000),
    184: lambda r: 0x6000 + r.randrange(0x2000),
    34: lambda r: r.choice([0x7FFD, 0x7FFE, 0x7FFF, 0x8000 + r.randrange(0x8000)]),
    71: lambda r: r.choice([0x9000 + r.randrange(0x1000), 0xC000 + r.randrange(0x4000)]),
    73: lambda r: 0xF000 + r.randrange(0x1000),
}

def rand_addr(m, rng):
    x = rng.random()
    if m in HOT and x < 0.6: return HOT[m](rng)
    if x < 0.12: return 0x4020 + rng.randrange(0x3FE0)
    return 0x8000 + rng.randrange(0x8000)

def fuzz(mapper, variant="", four=False, vertical=True, runs=2, steps=50, chr_override=None, seed=1):
    cls, prg_kb, chr_kb = mm.REG[mapper]
    if chr_override is not None: chr_kb = chr_override
    rom = write_rom(f"m{mapper}{variant}.nes", build_ines(mapper, prg_kb, chr_kb, vertical=vertical, four=four))
    e = Emu(rom)
    n8, n1 = prg_kb // 8, chr_kb
    rng = random.Random(seed * 1000 + mapper)
    bad = []
    probes = 0
    full = mapper not in (9, 10)
    for run in range(runs):
        e("system_reset")
        model = cls(n8, n1, vertical, four=four, chr_ram=(chr_kb == 0))
        log = []
        for step in range(steps + 1):
            if step:
                a, v = rand_addr(mapper, rng), rng.randrange(256)
                e.poke(a, v); model.write(a, v); log.append((a, v))
            prg, chrs = e.layout(full)
            mprg, mchr, mnt = model.state()
            why = None
            if prg != mprg: why = f"PRG {prg} != {mprg}"
            elif mchr is not None:
                want = [("ram" if isinstance(x, str) else x) for x in mchr]
                if chrs != want: why = f"CHR {chrs} != {want}"
            if not why:
                name = NT_NAMES.get(tuple(mnt))
                if name and e.mirroring() != name: why = f"mirroring {e.mirroring()!r} != {name!r}"
                elif not name:
                    probes += 1
                    got = e.nt_probe(probes)
                    if got != expected_probe(mnt): why = f"nametable probe {got} != {expected_probe(mnt)} (map {mnt})"
            if why:
                bad.append(f"run {run} step {step}: {why}; last writes {[(hex(a), hex(v)) for a, v in log[-int(os.environ.get("LOGN", "4")):]]}")
                break
    err = e.quit()
    return bad, err


NAMES = {m: mm.REG[m][0].__name__ for m in mm.REG}
print("== banking: random register writes vs reference models")
from concurrent.futures import ThreadPoolExecutor
with ThreadPoolExecutor(max_workers=8) as pool:
    futs = {m: pool.submit(fuzz, m) for m in sorted(mm.REG)}
    for mapper in sorted(mm.REG):
        bad, err = futs[mapper].result()
        check(f"mapper {mapper:3d}: layout, mirroring and nametables match the model after every write", not bad, bad[0] if bad else "")

# CHR-RAM-less / alternate configurations
for mapper, kw, label in ((4, dict(four=True), "mapper 4 with four-screen cartridge"),
                          (21, dict(four=True), "mapper 21 with four-screen cartridge"),
                          (75, dict(four=True), "mapper 75 with four-screen cartridge"),
                          (34, dict(chr_override=0), "mapper 34 as BNROM (CHR RAM)"),
                          (1, dict(chr_override=0), "mapper 1 with CHR RAM (SNROM)"),
                          (4, dict(vertical=False), "mapper 4 with horizontal header")):
    bad, err = fuzz(mapper, variant="_alt" + label[-6:].replace(" ", ""), **kw)
    check(f"{label}", not bad, bad[0] if bad else "")
if True:
    # mapper 34 with CHR ROM is NINA-001: registers live at $7FFD-$7FFF
    bad, err = fuzz(34, variant="_nina", chr_override=64)
    check("mapper 34 as NINA-001 (CHR ROM, registers at $7FFD-$7FFF)", not bad, bad[0] if bad else "")

rom = write_rom("m6.nes", build_ines(6, 128, 128))
p = subprocess.run([BIN, "-rom", rom, "-display", "none"], capture_output=True, text=True, timeout=10)
check("an unsupported mapper is refused with a clear message", p.returncode != 0 and "unsupported mapper 6" in p.stderr, p.stderr.strip()[:80])

# ---------------------------------------------------------------- MMC2 / MMC4 latches (CHR switches on tile $FD/$FE fetches)
print("== MMC2/MMC4 CHR latches")
for mapper in (9, 10):
    cls, prg_kb, chr_kb = mm.REG[mapper]
    e = Emu(write_rom(f"latch{mapper}.nes", build_ines(mapper, prg_kb, chr_kb)))
    model = cls(prg_kb // 8, chr_kb, True)
    for reg, val in ((0xB000, 1), (0xC000, 2), (0xD000, 3), (0xE000, 4)):
        e.poke(reg, val); model.write(reg, val)
    ok = True; why = ""
    for addr in (None, 0x0FD8, 0x0FDF, 0x0FE8, 0x1FD8, 0x1FE0, 0x1FE8, 0x1FEF, 0x0FD7, 0x0FE0, 0x1FD8, 0x0FD8, 0x1FE8):
        if addr is not None:
            e.ppu(addr, 1)                                      # a pattern fetch at that address
            model.fetch(addr)
        got = e.layout(False)[1]
        want = model.chr()
        if got != want: ok = False; why = f"after fetch {addr and hex(addr)}: {got} != {want}"; break
    check(f"mapper {mapper}: CHR bank follows the $FD/$FE latches (incl. address edges $0FD7, $0FE0)", ok, why)
    e.quit()

# ---------------------------------------------------------------- CPROM: 4 KiB banks of CHR RAM
print("== CPROM")
e = Emu(write_rom("cprom.nes", build_ines(13, 32, 0)))
ok = True
for b in range(4):
    e.poke(0x8000, b)
    e.poke(0x2006, 0x10); e.poke(0x2006, 0x00); e.poke(0x2007, 0xC0 + b)
e.poke(0x2006, 0x00); e.poke(0x2006, 0x10); e.poke(0x2007, 0x55)      # $0010 belongs to the fixed bank 0
for b in range(4):
    e.poke(0x8000, b)
    ok = ok and e.ppu(0x1000, 1)[0] == 0xC0 + b and e.ppu(0x0010, 1)[0] == 0x55
check("mapper 13 (CPROM): 4 KiB CHR RAM banks at $1000 switch, $0000 stays on bank 0", ok)
e.quit()


# ---------------------------------------------------------------- IRQ counters: 6502 programs that count interrupts
print("== mapper IRQs")
def lda(n): return bytes([0xA9, n & 0xFF])
def sta(a): return bytes([0x8D, a & 0xFF, a >> 8])
def reset_prog(setup):
    code = bytes([0x78, 0xD8, 0xA2, 0xFF, 0x9A]) + lda(0x40) + sta(0x4017) + setup + bytes([0x58])
    loop = RESET_ADDR + len(code)
    return code + bytes([0x4C, loop & 0xFF, loop >> 8])
def irq_prog(ack):                                       # PHA; INC $00; BNE +2; INC $01; <ack>; PLA; RTI
    return bytes([0x48, 0xE6, 0x00, 0xD0, 0x02, 0xE6, 0x01]) + ack + bytes([0x68, 0x40])

def count(e):
    d = e.cpu(0, 2)
    return d[0] | d[1] << 8

def irq_rate(mapper, setup, ack, frames=10, warm=3, prg_kb=256, chr_kb=256, extra=()):
    rom = write_rom(f"irq{mapper}_{abs(hash((setup, ack)))}.nes", build_ines(mapper, prg_kb, chr_kb, reset=reset_prog(setup), irq=irq_prog(ack)))
    e = Emu(rom, extra)
    if warm: e.step(warm)
    c0, y0 = (count(e), e.cycles()) if warm else (0, 0)
    e.step(frames)
    c1, y1 = count(e), e.cycles()
    e.quit()
    return (c1 - c0) & 0xFFFF, y1 - y0

# --- MMC3 family: scanline counter from the synthesized A12 edges
for mapper in (4, 118, 119):
    for latch, ctrl, label in ((7, 0x08, "BG $0000 / sprites $1000"), (7, 0x10, "BG $1000 / sprites $0000"), (7, 0x28, "8x16 sprites"), (30, 0x08, "BG $0000 / sprites $1000")):
        hide = lda(0xFF) + bytes([0xA2, 0x00, 0x8D, 0x04, 0x20, 0xE8, 0xD0, 0xFA])          # OAM Y = $FF: no sprites on screen
        setup = hide + lda(ctrl) + sta(0x2000) + lda(0x18) + sta(0x2001) + lda(latch) + sta(0xC000) + sta(0xC001) + sta(0xE000) + sta(0xE001)
        got, cyc = irq_rate(mapper, setup, sta(0xE000) + sta(0xE001), prg_kb=128 if mapper == 119 else 256, chr_kb=64 if mapper == 119 else 256)
        want = 241 * 10 / (latch + 1)
        if True:
            check(f"mapper {mapper}: scanline IRQ every {latch + 1} lines ({label}): {got} vs {want:.1f} in 10 frames", abs(got - want) <= 3)
setup = lda(0x08) + sta(0x2000) + lda(0x00) + sta(0x2001) + lda(7) + sta(0xC000) + sta(0xC001) + sta(0xE000) + sta(0xE001)
got, _ = irq_rate(4, setup, sta(0xE000) + sta(0xE001))
check("mapper 4: no scanline IRQs while rendering is disabled", got == 0, f"{got}")

# --- VRC2/4: cycle mode and scanline-prescaler mode
for mapper in (21, 23, 25):
    ad = lambda r, m=mapper: mm.vrc_addr(m, 0xF000, r)
    for latch, ctrl, period_fn, label in ((0x80, 0x07, lambda L: 256 - L, "cycle mode"),
                                         (0xF0, 0x03, lambda L: (256 - L) * 341 / 3, "scanline mode")):
        setup = lda(latch & 0xF) + sta(ad(0)) + lda(latch >> 4) + sta(ad(1)) + lda(ctrl) + sta(ad(2))
        got, cyc = irq_rate(mapper, setup, sta(ad(3)))
        want = cyc / period_fn(latch)
        check(f"mapper {mapper} (VRC4): {label} IRQ period {period_fn(latch):.1f} cycles: {got} vs {want:.1f}", abs(got - want) <= 3)

# --- VRC6
for mapper in (24, 26):
    ad = lambda r, m=mapper: 0xF000 | (r if m == 24 else ((r & 1) << 1) | (r >> 1))
    for latch, ctrl, period_fn, label in ((0x80, 0x07, lambda L: 256 - L, "cycle mode"),
                                         (0xF0, 0x03, lambda L: (256 - L) * 341 / 3, "scanline mode")):
        setup = lda(latch) + sta(ad(0)) + lda(ctrl) + sta(ad(1))
        got, cyc = irq_rate(mapper, setup, sta(ad(2)))
        want = cyc / period_fn(latch)
        check(f"mapper {mapper} (VRC6): {label} IRQ: {got} vs {want:.1f}", abs(got - want) <= 3)

# --- VRC3, FME-7, Sunsoft-3
setup = lda(0) + sta(0x8000) + lda(0) + sta(0x9000) + lda(0xF) + sta(0xA000) + lda(0xF) + sta(0xB000) + lda(0x03) + sta(0xC000)
got, cyc = irq_rate(73, setup, sta(0xD000), prg_kb=128, chr_kb=0)
check(f"mapper 73 (VRC3): 16-bit counter, period 256 cycles: {got} vs {cyc / 256:.1f}", abs(got - cyc / 256) <= 3)
setup = lda(0x00) + sta(0x8000) + lda(0x00) + sta(0x9000) + lda(0) + sta(0xA000) + lda(0) + sta(0xB000) + lda(0x07) + sta(0xC000)
got, cyc = irq_rate(73, setup, sta(0xD000), prg_kb=128, chr_kb=0)
check(f"mapper 73 (VRC3): 8-bit mode with latch 0, period 256 cycles: {got} vs {cyc / 256:.1f}", abs(got - cyc / 256) <= 3)

def fme7_setup(counter):
    return (lda(0x0E) + sta(0x8000) + lda(counter & 0xFF) + sta(0xA000) + lda(0x0F) + sta(0x8000) + lda(counter >> 8) + sta(0xA000)
            + lda(0x0D) + sta(0x8000) + lda(0x81) + sta(0xA000))
fme_ack = lda(0x81) + sta(0xA000)
for frames, want in ((1, 1), (4, 2), (8, 4)):                    # first IRQ after 513 cycles, then every 65536
    got, _ = irq_rate(69, fme7_setup(0x0200), fme_ack, frames=frames, warm=0)
    check(f"mapper 69 (FME-7): CPU-cycle IRQ counter wraps every 65536 cycles ({frames} frames -> {want} IRQs)", got == want, f"{got}")

setup = lda(0x03) + sta(0xC800) + lda(0x00) + sta(0xC800) + lda(0x10) + sta(0xD800)
got, _ = irq_rate(67, setup, lda(0) + sta(0xD800), frames=6, warm=0, prg_kb=128, chr_kb=128)
check("mapper 67 (Sunsoft-3): one-shot IRQ after the loaded count", got == 1, f"{got}")

# --- snapshot replay with an active mapper IRQ and mapper state
setup = lda(0x08) + sta(0x2000) + lda(0x18) + sta(0x2001) + lda(7) + sta(0xC000) + sta(0xC001) + sta(0xE000) + sta(0xE001)
rom = write_rom("mmc3_snap.nes", build_ines(4, 256, 256, reset=reset_prog(setup), irq=irq_prog(sta(0xE000) + sta(0xE001))))
e = Emu(rom)
e.step(6); e("savevm s")
e.step(25); a = (count(e), e.cycles(), e.mem(0x8000, 1) if False else e.cpu(0x8000, 0x8000)[:1])
e("loadvm s"); e.step(25); b = (count(e), e.cycles(), e.cpu(0x8000, 0x8000)[:1])
check("snapshots: an MMC3 with a running IRQ counter replays identically after loadvm", a == b, f"{a[:2]} vs {b[:2]}")
e.quit()

# --- VRC6 expansion audio: pitch of a pulse and the saw
def wav_freq(path, skip=0.3, down=False):
    w = wave.open(path); n = w.getnframes(); rate = w.getframerate()
    s = struct.unpack("<%dh" % n, w.readframes(n))[int(skip * rate):]
    cross = sum(1 for x, y in zip(s, s[1:]) if (x > 0 >= y if down else x <= 0 < y))
    return cross / (len(s) / rate), max(abs(x) for x in s)

for mapper in (24, 26):
    reg = lambda base, r, m=mapper: base | (r if m == 24 else ((r & 1) << 1) | (r >> 1))
    wavp = f"{TMP}/vrc6_{mapper}.wav"
    rom = write_rom(f"vrc6_{mapper}.nes", build_ines(mapper, 128, 128))
    e = Emu(rom, ["-audiodev", f"wav,id=snd0,path={wavp}", "-machine", "nes-ntsc,audiodev=snd0"])
    e.step(10)
    e.poke(reg(0x9000, 0), 0x7F); e.poke(reg(0x9000, 1), 0xFF); e.poke(reg(0x9000, 2), 0x80)     # pulse 1: duty 7 (50%), volume 15, period 255
    e.step(60)
    e.quit()
    f, peak = wav_freq(wavp)
    want = 1789773 / (16 * 256)
    check(f"mapper {mapper} (VRC6): pulse channel plays {want:.0f} Hz ({f:.0f} Hz measured, peak {peak})", abs(f - want) / want < 0.03 and peak > 1000)
    wavp2 = f"{TMP}/vrc6s_{mapper}.wav"
    e = Emu(rom, ["-audiodev", f"wav,id=snd0,path={wavp2}", "-machine", "nes-ntsc,audiodev=snd0"])
    e.step(10)
    e.poke(reg(0xB000, 0), 0x0F); e.poke(reg(0xB000, 1), 0x7F); e.poke(reg(0xB000, 2), 0x80)     # saw: rate 15, period 127
    e.step(60)
    e.quit()
    f, peak = wav_freq(wavp2, down=True)
    want = 1789773 / (14 * 128)
    check(f"mapper {mapper} (VRC6): saw channel plays {want:.0f} Hz ({f:.0f} Hz measured, peak {peak})", abs(f - want) / want < 0.03 and peak > 1000)

print(f"\n{sum(results)}/{len(results)} mapper checks passed")
sys.exit(0 if all(results) else 1)
