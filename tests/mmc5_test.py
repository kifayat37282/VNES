#!/usr/bin/env python3
"""
Tests for the Nintendo MMC5 (mapper 5). No game ROMs needed: synthetic iNES images carry unique markers in every PRG/CHR bank,
the registers are driven through the monitor (poke) and the resulting layout is compared with an independent model written
from the register documentation. IRQ timing, the multiplier, ExRAM, fill mode, extended attributes, the vertical split,
the A/B CHR register sets and the expansion audio are checked with small 6502 programs or by looking at the rendered picture.

usage: python3 tests/mmc5_test.py [path/to/vnes]
"""
import os, random, re, socket, struct, subprocess, sys, tempfile, time, wave

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "vnes")
TMP = tempfile.mkdtemp(prefix="vnes-mmc5-")
PORT = [5400]
results = []

def check(name, ok, detail=""):
    ok = bool(ok); results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"   [{detail}]" if detail else ""), flush=True)

NMI_ADDR, RESET_ADDR, IRQ_ADDR = 0xE0F0, 0xE100, 0xE200

def build_ines(prg_kb, chr_kb, reset=None, irq=None, nmi=None, ram_units=0, battery=False):
    """every 8 KiB PRG bank starts with (index+1) as 16 bit little endian, every 1 KiB CHR bank likewise"""
    n8, n1 = prg_kb // 8, chr_kb
    prg = bytearray(b"\xFF" * (n8 * 8192))
    for b in range(n8): prg[b * 8192:b * 8192 + 2] = struct.pack("<H", b + 1)
    last = (n8 - 1) * 8192
    prg[last + 0xF0] = 0x40
    if nmi: prg[last + 0xF0:last + 0xF0 + len(nmi)] = nmi
    prg[last + 0x100:last + 0x103] = bytes([0x4C, 0x00, 0xE1])
    if reset: prg[last + 0x100:last + 0x100 + len(reset)] = reset
    prg[last + 0x200] = 0x40
    if irq: prg[last + 0x200:last + 0x200 + len(irq)] = irq
    prg[last + 0x1FFA:last + 0x1FFC] = struct.pack("<H", NMI_ADDR)
    prg[last + 0x1FFC:last + 0x1FFE] = struct.pack("<H", RESET_ADDR)
    prg[last + 0x1FFE:last + 0x2000] = struct.pack("<H", IRQ_ADDR)
    chrd = bytearray(b"\xFF" * (n1 * 1024))
    for b in range(n1): chrd[b * 1024:b * 1024 + 2] = struct.pack("<H", b + 1)
    hdr = bytearray(b"NES\x1a") + bytes([n8 // 2, n1 // 8, (5 & 0xF) << 4 | (2 if battery else 0), 5 & 0xF0, ram_units]) + bytes(7)
    return bytes(hdr) + bytes(prg) + bytes(chrd)

def write_rom(name, data):
    p = f"{TMP}/{name}"; open(p, "wb").write(data); return p

class Mon:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port)); self.s.settimeout(60); self.prompt()
    def prompt(self):
        b = b""
        while not b.endswith(b"(vnes) "):
            d = self.s.recv(65536)
            if not d: break
            b += d
        return b.decode().replace("\r", "")
    def __call__(self, c):
        self.s.sendall((c + "\n").encode()); return self.prompt()[:-len("(vnes) ")].strip()

class Emu:
    def __init__(self, rom, extra=()):
        PORT[0] += 1; self.port = PORT[0]
        self.p = subprocess.Popen([BIN, "-rom", rom, "-display", "none", "-monitor", f"tcp:127.0.0.1:{self.port},server,nowait",
                                   "-snapshot", "-S", "-speed", "max"] + list(extra), stderr=subprocess.PIPE, text=True)
        for _ in range(100):
            try: self.m = Mon(self.port); break
            except OSError: time.sleep(0.05)
        else: raise RuntimeError("emulator did not start")
    def __call__(self, c): return self.m(c)
    def poke(self, a, v): self.m(f"poke {a:#x} {v & 0xFF:#x}")
    def step(self, n): return self.m(f"step {n}")
    def cpu(self, a, n):
        f = f"{TMP}/c{self.port}.bin"; self.m(f"memsave {a:#x} {n} {f}"); return open(f, "rb").read()
    def ppu(self, a, n):
        f = f"{TMP}/p{self.port}.bin"; self.m(f"pmemsave {a:#x} {n} {f}"); return open(f, "rb").read()
    def cycles(self): return int(re.search(r"cycles=(\d+)", self.m("info registers")).group(1))
    def screen(self):
        f = f"{TMP}/s{self.port}.ppm"; self.m(f"screendump {f}")
        d = open(f, "rb").read(); hdr = re.match(rb"P6\n(\d+) (\d+)\n255\n", d); w, h = int(hdr.group(1)), int(hdr.group(2))
        px = d[hdr.end():]
        return lambda x, y: (px[(y * w + x) * 3] << 16) | (px[(y * w + x) * 3 + 1] << 8) | px[(y * w + x) * 3 + 2]
    def quit(self):
        try: self.m("quit")
        except Exception: pass
        try: self.p.wait(timeout=10)
        except Exception: self.p.kill()
        return self.p.stderr.read()

NES_RGB = [int(x, 16) for x in re.findall(r"0x([0-9A-F]{6})", open(os.path.join(HERE, "..", "vnes.c")).read().split("nes_rgb[64]")[1].split("};")[0])]

# ---------------------------------------------------------------- reference models (from the register documentation)
RAM_BANKS = 8

class Model:
    def __init__(self, n8, n1k):
        self.n8, self.n1k = n8, n1k
        self.prg_mode = 3; self.chr_mode = 3; self.chr_hi = 0; self.last = 0
        self.p = {0: 0, 1: 0xFF, 2: 0xFF, 3: 0xFF, 4: 0xFF}
        self.c = [0] * 12
    def write(self, a, v):
        if a == 0x5100: self.prg_mode = v & 3
        elif a == 0x5101: self.chr_mode = v & 3
        elif 0x5113 <= a <= 0x5117: self.p[a - 0x5113] = v
        elif a == 0x5130: self.chr_hi = v & 3
        elif 0x5120 <= a <= 0x512B: self.c[a - 0x5120] = v; self.last = 1 if a >= 0x5128 else 0
    def prg(self):
        """what each of $6000 $8000 $A000 $C000 $E000 holds: ('ram', bank) or ('rom', bank)"""
        out = [("ram", (self.p[0] & 7) % RAM_BANKS)]
        for i in range(4):
            m = self.prg_mode
            if m == 0: reg, rom_only, size, sub = self.p[4], True, 4, i
            elif m == 1: reg, rom_only, size, sub = (self.p[2], False, 2, i) if i < 2 else (self.p[4], True, 2, i - 2)
            elif m == 2:
                if i < 2: reg, rom_only, size, sub = self.p[2], False, 2, i
                elif i == 2: reg, rom_only, size, sub = self.p[3], False, 1, 0
                else: reg, rom_only, size, sub = self.p[4], True, 1, 0
            else: reg, rom_only, size, sub = self.p[i + 1], i == 3, 1, 0
            base = (reg & 0x7F) & ~(size - 1)                      # banks of `size` 8 KiB units: low bits of the register are ignored
            bank = base + sub
            if rom_only or reg & 0x80: out.append(("rom", bank % self.n8))
            else: out.append(("ram", (bank & 7) % RAM_BANKS))
        return out
    def chr(self):
        size = {0: 8, 1: 4, 2: 2, 3: 1}[self.chr_mode]
        res = []
        for s in range(8):
            if self.last == 0: idx = (s // size + 1) * size - 1
            else: idx = 8 + (((s & 3) // size + 1) * size - 1 if size <= 4 else 3)
            if self.last == 1 and size == 8: idx = 11
            val = self.c[idx] | (self.chr_hi << 8)
            res.append((val * size + s % size) % self.n1k)
        return res

def layout(e):
    d = e.cpu(0x6000, 0xA000)
    out = []
    for off in (0, 0x2000, 0x4000, 0x6000, 0x8000):
        w = d[off] | d[off + 1] << 8
        out.append(("ram", w - 0x8000) if w >= 0x8000 else ("rom", w - 1))
    return out

def chr_layout(e):
    c = e.ppu(0, 0x2000)
    return [(c[o] | c[o + 1] << 8) - 1 for o in range(0, 0x2000, 0x400)]

# ---------------------------------------------------------------- PRG banking / RAM
print("== PRG banking, PRG-RAM and write protection")
rom = write_rom("prg.nes", build_ines(256, 512))
e = Emu(rom)
e.poke(0x5102, 2); e.poke(0x5103, 1)
for b in range(8):                                                       # RAM bank markers 0x8000 + bank
    e.poke(0x5113, b); e.poke(0x6000, b); e.poke(0x6001, 0x80)
e.poke(0x5113, 0)
rng = random.Random(55)
bad = None; model = Model(32, 512)
for reg, v in ((0x5100, 3), (0x5113, 0), (0x5114, 0xFF), (0x5115, 0xFF), (0x5116, 0xFF), (0x5117, 0xFF)):
    e.poke(reg, v); model.write(reg, v)
steps = 0
for step in range(400):
    reg = rng.choice([0x5100, 0x5113, 0x5114, 0x5115, 0x5116, 0x5117, 0x5117, 0x5115])
    v = rng.randrange(256) if reg != 0x5100 else rng.randrange(4)
    if reg >= 0x5114 and rng.random() < 0.7: v = rng.randrange(0x80) | (0x80 if rng.random() < 0.6 else 0)
    e.poke(reg, v); model.write(reg, v)
    got, want = layout(e), model.prg()
    steps += 1
    if got != want: bad = f"step {step}: {got} != {want} after {hex(reg)}={hex(v)} (mode {model.prg_mode})"; break
check("PRG modes 0-3: 400 random register writes match the model (ROM/RAM, 8/16/32 KiB granularity)", bad is None, bad or "")
# the boot state: the last 8 KiB of ROM is visible at $E000 whatever the other registers say
e.m("system_reset"); lay = layout(e)
check("power-on: $E000-$FFFF holds the last PRG bank", lay[4] == ("rom", 31), str(lay))
# RAM protection: both $5102 = 2 and $5103 = 1 are needed
e.poke(0x5102, 0); e.poke(0x5103, 0); e.poke(0x5113, 3); e.poke(0x6010, 0x11)
before = e.cpu(0x6010, 1)[0]
e.poke(0x5102, 2); e.poke(0x5103, 0); e.poke(0x6010, 0x22); mid = e.cpu(0x6010, 1)[0]
e.poke(0x5102, 2); e.poke(0x5103, 1); e.poke(0x6010, 0x33); after = e.cpu(0x6010, 1)[0]
check("PRG-RAM writes need $5102=2 and $5103=1", before != 0x11 and mid != 0x22 and after == 0x33, f"{before:#x} {mid:#x} {after:#x}")
# RAM mapped in $8000+ is writable too and ROM is not
e.poke(0x5100, 3); e.poke(0x5114, 0x02); e.poke(0x5115, 0x85)         # $8000 = RAM bank 2, $A000 = ROM bank 5
e.poke(0x8020, 0x5A); e.poke(0xA020, 0x5B)
d = e.cpu(0x8020, 1)[0], e.cpu(0xA020, 1)[0]
check("RAM mapped at $8000 is writable, ROM at $A000 is not", d[0] == 0x5A and d[1] == 0xFF, str(d))
e.quit()

# ---------------------------------------------------------------- CHR banking
print("== CHR banking (register sets A/B, modes 0-3, upper bits)")
rom = write_rom("chr.nes", build_ines(128, 512))
e = Emu(rom)
rng = random.Random(77); model = Model(16, 512); bad = None
for step in range(500):
    x = rng.random()
    if x < 0.12: reg, v = 0x5101, rng.randrange(4)
    elif x < 0.2: reg, v = 0x5130, rng.randrange(4)
    else: reg, v = 0x5120 + rng.randrange(12), rng.randrange(256)
    e.poke(reg, v); model.write(reg, v)
    got, want = chr_layout(e), model.chr()
    if got != want: bad = f"step {step}: {got} != {want} after {hex(reg)}={hex(v)} mode {model.chr_mode} last={'AB'[model.last]}"; break
check("CHR modes 0-3, sets A and B, $5130: 500 random writes match the model", bad is None, bad or "")
e.quit()

# ---------------------------------------------------------------- nametables, ExRAM, fill mode, multiplier
print("== nametable mapping, ExRAM, fill mode, multiplier")
rom = write_rom("nt.nes", build_ines(128, 64))
e = Emu(rom)
rng = random.Random(9); bad = None
for step in range(60):
    reg = rng.randrange(256)
    while any(((reg >> (2 * i)) & 3) == 3 for i in range(4)): reg = rng.randrange(256)       # no fill pages here
    e.poke(0x5105, reg)
    base = 0x10 + step % 0x60
    for i in range(4):
        e.poke(0x2006, 0x20 + i * 4); e.poke(0x2006, 0x00); e.poke(0x2007, base + i)
    got = tuple(e.ppu(0x2000 + i * 0x400, 1)[0] - base for i in range(4))
    pages = [(reg >> (2 * i)) & 3 for i in range(4)]
    want = tuple(max(k for k in range(4) if pages[k] == pages[i]) for i in range(4))
    if got != want: bad = f"$5105={reg:#04x}: {got} != {want}"; break
check("$5105 nametable mapping (CIRAM 0/1, ExRAM): 60 random maps alias like the model", bad is None, bad or "")

e.poke(0x5104, 2)                                                            # ExRAM as plain RAM
for i in range(0, 1024, 37): e.poke(0x5C00 + i, (i * 7 + 3) & 0xFF)
ok = all(e.cpu(0x5C00 + i, 1)[0] == (i * 7 + 3) & 0xFF for i in range(0, 1024, 37))
check("ExRAM mode 2: $5C00-$5FFF is readable and writable RAM", ok)
e.poke(0x5104, 3); e.poke(0x5C00, 0xEE)
check("ExRAM mode 3: read-only", e.cpu(0x5C00, 1)[0] == 3 and True)
e.poke(0x5104, 0); e.poke(0x5C01, 0x77); e.poke(0x5104, 2)
check("ExRAM modes 0/1: CPU writes outside the frame store zero", e.cpu(0x5C01, 1)[0] == 0)
e.poke(0x5105, 0xA8 & 0xAA); e.poke(0x5105, 0xAA)                            # all four screens = ExRAM
e.poke(0x2006, 0x20); e.poke(0x2006, 0x05); e.poke(0x2007, 0x6D)
check("ExRAM used as a nametable: PPU writes land in ExRAM", e.cpu(0x5C05, 1)[0] == 0x6D)
e.poke(0x5106, 0x42); e.poke(0x5107, 2); e.poke(0x5105, 0xFF)                # all four screens = fill
nt = e.ppu(0x2000, 0x400)
check("fill mode: tile $5106 everywhere and attribute = colour*$55", nt[:960] == bytes([0x42]) * 960 and nt[960:] == bytes([0xAA]) * 64)
import itertools
bad = None
for a, b in itertools.islice(((random.Random(3).randrange(256), random.Random(4).randrange(256)) for _ in range(1)), 1): pass
rng = random.Random(21)
for _ in range(40):
    a, b = rng.randrange(256), rng.randrange(256)
    e.poke(0x5205, a); e.poke(0x5206, b)
    got = e.cpu(0x5205, 2); val = got[0] | got[1] << 8
    if val != a * b: bad = f"{a}*{b} = {a * b}, read {val}"; break
check("8x8 multiplier at $5205/$5206 (40 random pairs)", bad is None, bad or "")
e.quit()

# ---------------------------------------------------------------- scanline IRQ
print("== scanline IRQ")
def lda(n): return bytes([0xA9, n & 0xFF])
def sta(a): return bytes([0x8D, a & 0xFF, a >> 8])
def reset_prog(setup):
    code = bytes([0x78, 0xD8, 0xA2, 0xFF, 0x9A]) + lda(0x40) + sta(0x4017) + setup + bytes([0x58])
    loop = RESET_ADDR + len(code)
    # inc $02; bne +2; inc $03; jmp loop: ~11 CPU cycles per pass, the NMI restarts the count at the start of V-Blank
    return code + bytes([0xE6, 0x02, 0xD0, 0x02, 0xE6, 0x03, 0x4C, loop & 0xFF, loop >> 8])
NMI = bytes([0x48, 0xA9, 0x00, 0x85, 0x02, 0x85, 0x03, 0x68, 0x40])
IRQ = bytes([0x48, 0xA5, 0x02, 0x85, 0x10, 0xA5, 0x03, 0x85, 0x11, 0xE6, 0x00, 0xAD, 0x04, 0x52, 0x85, 0x12, 0x68, 0x40])

def irq_run(target, render=0x18, frames=12, enable=0x80):
    setup = lda(0x80) + sta(0x2000) + lda(render) + sta(0x2001) + lda(target) + sta(0x5203) + lda(enable) + sta(0x5204)
    rom = write_rom(f"irq{target}_{render}.nes", build_ines(128, 64, reset=reset_prog(setup), irq=IRQ, nmi=NMI))
    e = Emu(rom); e.step(frames)
    d = e.cpu(0, 0x20); e.quit()
    return d[0], d[0x10] | d[0x11] << 8, d[0x12]

for target in (1, 8, 40, 100, 200, 239):
    cnt, iters, status = irq_run(target)
    line = iters * 11 / 113.667 - 21                         # scanline reached when the IRQ handler ran (NMI = start of line 241)
    check(f"IRQ at scanline {target}: once per frame ({cnt} in 12 frames), handler ran at line {line:.1f}, status {status:#04x}",
          10 <= cnt <= 13 and abs(line - target) <= 2.0 and status == 0xC0, f"{iters} passes")
cnt, _, _ = irq_run(240); check("IRQ compare value 240 never fires (only 240 lines are counted)", cnt == 0, str(cnt))
cnt, _, _ = irq_run(50, render=0); check("no scanline IRQ while rendering is disabled", cnt == 0, str(cnt))
cnt, _, _ = irq_run(50, enable=0); check("IRQ stays quiet while not enabled in $5204", cnt == 0, str(cnt))

# ---------------------------------------------------------------- expansion audio
print("== expansion audio")
def wav_stats(path, skip=0.3):
    w = wave.open(path); n = w.getnframes(); rate = w.getframerate()
    s = struct.unpack("<%dh" % n, w.readframes(n))[int(skip * rate):]
    cross = sum(1 for x, y in zip(s, s[1:]) if x <= 0 < y)
    return cross / (len(s) / rate), max(abs(x) for x in s)
rom = write_rom("snd.nes", build_ines(128, 64))
for name, regs, want in (("pulse 1 (50% duty, period 255)", [(0x5015, 1), (0x5000, 0xBF), (0x5002, 0xFF), (0x5003, 0x08)], 1789773 / (16 * 256)),
                         ("pulse 2 (25% duty, period 127)", [(0x5015, 2), (0x5004, 0x7F), (0x5006, 0x7F), (0x5007, 0x08)], 1789773 / (16 * 128))):
    wavp = f"{TMP}/{name.split()[0]}{name.split()[1]}.wav"
    e = Emu(rom, ["-audiodev", f"wav,id=snd0,path={wavp}", "-machine", "nes-ntsc,audiodev=snd0"])
    e.step(10)
    for a, v in regs: e.poke(a, v)
    e.step(60); e.quit()
    f, peak = wav_stats(wavp)
    check(f"MMC5 {name} plays {want:.0f} Hz ({f:.0f} Hz measured, peak {peak})", abs(f - want) / want < 0.04 and peak > 500)
wavp = f"{TMP}/pcm.wav"
e = Emu(rom, ["-audiodev", f"wav,id=snd0,path={wavp}", "-machine", "nes-ntsc,audiodev=snd0"])
e.step(10)
for i in range(200):
    e.poke(0x5011, 0xC0 if i & 1 else 0x20); e.step(1) if i % 20 == 0 else None
e.step(5); e.quit()
f, peak = wav_stats(wavp, skip=0.05)
check(f"MMC5 PCM channel ($5011) is audible (peak {peak})", peak > 200)

# length counter: a note without halt stops by itself
rom2 = write_rom("len.nes", build_ines(128, 64))
e = Emu(rom2); e.step(5)
e.poke(0x5015, 1); e.poke(0x5000, 0x1F); e.poke(0x5002, 0x40); e.poke(0x5003, 0x18)      # length index 3 = 2 ticks of the 240 Hz clock
s0 = e.cpu(0x5015, 1)[0]; e.step(3); s1 = e.cpu(0x5015, 1)[0]
check("pulse length counter runs out and $5015 reports it", s0 == 1 and s1 == 0, f"{s0} -> {s1}")
e.quit()

# ---------------------------------------------------------------- rendering: CHR sets, extended attributes, split screen, fill
print("== rendering")
def solid_chr(banks_1k=64):
    c = bytearray(banks_1k * 1024)
    return c
def chr_image():
    c = bytearray(512 * 1024)
    def tile(b1k, t, p0, p1):                                 # tile t of 1 KiB bank b1k: both bit planes constant
        o = b1k * 1024 + t * 16; c[o:o + 8] = bytes([p0]) * 8; c[o + 8:o + 16] = bytes([p1]) * 8
    for t in range(64):
        tile(1, t, 0xFF, 0x00)                               # bank 1: colour 1
        tile(2, t, 0x00, 0xFF)                               # bank 2: colour 2
        tile(3, t, 0xFF, 0xFF)                               # bank 3: colour 3
    for t in range(32):                                      # 4 KiB bank 5 (1 KiB banks 20-23): colour 3
        tile(20, t, 0xFF, 0xFF)
    for t in range(32): tile(24, t, 0xFF, 0x00)              # 4 KiB bank 6: colour 1
    return c
def render_rom():
    img = bytearray(build_ines(128, 512))
    chr_off = 16 + 128 * 1024
    img[chr_off:chr_off + 512 * 1024] = chr_image()
    return write_rom("render.nes", bytes(img))

def set_palette(e, entries):
    e.poke(0x2006, 0x3F); e.poke(0x2006, 0x00)
    for v in entries: e.poke(0x2007, v)
    e.poke(0x2006, 0x00); e.poke(0x2006, 0x00)                  # leave the scroll address at the top-left of nametable 0
PAL = [0x0F, 0x16, 0x2A, 0x11] + [0x0F, 0x16, 0x2A, 0x11] * 3 + [0x0F, 0x16, 0x2A, 0x11] + [0x0F, 0x30, 0x27, 0x13] + [0x0F, 0x30, 0x27, 0x13] * 2
def pal_rgb(i): return NES_RGB[PAL[i]]

e = Emu(render_rom())
e.poke(0x5101, 3); e.poke(0x5100, 3); e.poke(0x5105, 0x00)
e.poke(0x5120, 2)                       # set A (sprites): bank 2 = colour 2
for r in (0x5128, 0x5129, 0x512A, 0x512B): e.poke(r, 1)   # set B (background): bank 1 = colour 1
e.poke(0x5120, 2)                       # sprite set last written would win in 8x8 mode; 8x16 below keeps both sets
set_palette(e, PAL)
e.poke(0x2000, 0x20)                    # 8x16 sprites: background uses set B, sprites set A
for i in range(4): e.poke(0x2003, i); e.poke(0x2004, [100, 0, 0, 100][i])    # sprite 0: y=100, tile 0, attr 0, x=100
e.poke(0x2001, 0x1E); e.step(3)
px = e.screen()
check("8x16 sprites: the background fetches CHR set B ($5128-$512B)", px(10, 10) == pal_rgb(1), f"{px(10, 10):06X} vs {pal_rgb(1):06X}")
check("8x16 sprites: sprite fetches use CHR set A ($5120-$5127)", px(104, 104) == pal_rgb(2), f"{px(104, 104):06X} vs {pal_rgb(2):06X}")
# 8x8 sprites: the most recently written set serves background and sprites
e.poke(0x2000, 0x00); e.poke(0x5120, 2); e.step(2); px = e.screen()
a_last = px(10, 10) == pal_rgb(2)
e.poke(0x5128, 1); e.step(2); px = e.screen()
b_last = px(10, 10) == pal_rgb(1)
check("8x8 sprites: the last written CHR register set drives everything", a_last and b_last, f"A-last {px(10, 10):06X}")
e.quit()

# extended attribute mode
e = Emu(render_rom())
e.poke(0x5101, 3); e.poke(0x5105, 0x00); e.poke(0x5130, 0)
for r in range(0x5120, 0x512C): e.poke(r, 0)
set_palette(e, PAL)
e.poke(0x5104, 2)
e.poke(0x5C00, 0x80 | 5)                # tile (0,0): palette 2, 4 KiB CHR bank 5 (colour 3)
e.poke(0x5C01, 0x40 | 6)                # tile (1,0): palette 1, 4 KiB CHR bank 6 (colour 1)
e.poke(0x5104, 1)
e.poke(0x2001, 0x0A); e.step(3)
px = e.screen()
check("extended attributes: palette and 4 KiB CHR bank come from ExRAM (tile 0)", px(3, 3) == pal_rgb(2 * 4 + 3), f"{px(3, 3):06X} vs {pal_rgb(11):06X}")
check("extended attributes: second tile uses its own palette and bank", px(11, 3) == pal_rgb(1 * 4 + 1), f"{px(11, 3):06X} vs {pal_rgb(5):06X}")
check("extended attributes: tiles without ExRAM data fall back to palette 0 / bank 0", px(100, 100) == NES_RGB[PAL[0]], f"{px(100, 100):06X}")
e.quit()

# vertical split screen
e = Emu(render_rom())
e.poke(0x5101, 3); e.poke(0x5105, 0x00)
for r in range(0x5120, 0x512C): e.poke(r, 0)
set_palette(e, PAL)
e.poke(0x5104, 2)
for i in range(960): e.poke(0x5C00 + i, 0)
for i in range(64): e.poke(0x5C00 + 960 + i, 0xAA)       # attribute: palette 2 everywhere in the split nametable
e.poke(0x5202, 5)                                         # split uses 4 KiB bank 5 (colour 3)
e.poke(0x5200, 0x80 | 2)                                  # split on the left, 2 tiles wide
e.poke(0x2001, 0x0A); e.step(3)
px = e.screen()
check("split screen: the left 2 tiles come from ExRAM with the split CHR bank", px(5, 50) == pal_rgb(2 * 4 + 3) and px(14, 50) == pal_rgb(2 * 4 + 3), f"{px(5, 50):06X}")
check("split screen: the rest of the screen is the normal nametable", px(40, 50) == NES_RGB[PAL[0]], f"{px(40, 50):06X}")
e.poke(0x5200, 0xC0 | 30); e.step(2); px = e.screen()                 # split on the right from tile 30
check("split screen on the right side starts at the chosen tile", px(250, 50) == pal_rgb(2 * 4 + 3) and px(100, 50) == NES_RGB[PAL[0]], f"{px(250, 50):06X}")
e.quit()

# fill mode drawn on screen
e = Emu(render_rom())
e.poke(0x5101, 3)
for r in range(0x5120, 0x512C): e.poke(r, 1)
set_palette(e, PAL)
e.poke(0x5105, 0xFF); e.poke(0x5106, 5); e.poke(0x5107, 2)
for i in range(64): e.poke(0x5106, 5)
e.poke(0x2001, 0x0A); e.step(3); px = e.screen()
check("fill mode: the screen shows the fill tile in the fill palette", px(40, 40) == pal_rgb(2 * 4 + 1), f"{px(40, 40):06X} vs {pal_rgb(9):06X}")
e.quit()

# ---------------------------------------------------------------- snapshots
print("== snapshots")
setup = (lda(0x80) + sta(0x2000) + lda(0x18) + sta(0x2001) + lda(77) + sta(0x5203) + lda(0x80) + sta(0x5204)
         + lda(0x02) + sta(0x5102) + lda(0x01) + sta(0x5103) + lda(0x42) + sta(0x6000))
rom = write_rom("snap.nes", build_ines(128, 64, reset=reset_prog(setup), irq=IRQ, nmi=NMI))
e = Emu(rom); e.step(6)
e.poke(0x5104, 2); e.poke(0x5C10, 0x99); e.poke(0x5115, 0x83)
e("savevm a"); e.step(9)
a = (e.cpu(0, 1)[0], e.cpu(0x5C10, 1)[0], e.cpu(0x6000, 1)[0], e.cpu(0xA000, 2).hex(), e.cycles())
e.poke(0x5C10, 0x11); e.poke(0x5115, 0x85)
e("loadvm a"); e.step(9)
b = (e.cpu(0, 1)[0], e.cpu(0x5C10, 1)[0], e.cpu(0x6000, 1)[0], e.cpu(0xA000, 2).hex(), e.cycles())
check("snapshots: MMC5 banks, ExRAM, PRG-RAM and the running scanline IRQ replay identically after loadvm", a == b, f"{a} vs {b}")
e.quit()

# ---------------------------------------------------------------- loader / battery RAM
print("== loader")
for units, want in ((0, 64), (1, 8), (4, 32)):
    rom = write_rom(f"ram{units}.nes", build_ines(128, 64, ram_units=units, battery=True))
    e = Emu(rom, ["-sram", f"{TMP}/ram{units}.sav"])
    info = e("info sram")
    e.quit()
    m = re.search(r"\((\d+) bytes", info)
    check(f"battery RAM file size follows the header ({units} x 8 KiB -> {want} KiB)", m and int(m.group(1)) == want * 1024, info.replace("\n", " "))
e = Emu(write_rom("cartinfo.nes", build_ines(128, 64)))
info = e("info cart"); e.quit()
check("info cart reports the MMC5", "MMC5" in info, info.replace("\n", " | ")[:120])

print(f"\n{sum(results)}/{len(results)} MMC5 checks passed")
sys.exit(0 if all(results) else 1)
