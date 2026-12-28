#!/usr/bin/env python3
"""
Tests for the NES region support (NTSC RP2A03/RP2C02 vs PAL RP2A07/RP2C07). No game ROMs needed: synthetic iNES images with
small 6502 programs measure the timing the real consoles define.

usage: python3 tests/pal_test.py [path/to/vnes]
"""
import os, re, socket, struct, subprocess, sys, tempfile, time, wave

BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "vnes")
TMP = tempfile.mkdtemp(prefix="vnes-pal-")
PORT = [5600]
results = []


def check(name, ok, detail=""):
    ok = bool(ok)
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"   [{detail}]" if detail else ""), flush=True)


# ---------------------------------------------------------------- tiny 6502 + iNES helpers
def lda(n): return bytes([0xA9, n & 0xFF])
def sta(a): return bytes([0x8D, a & 0xFF, a >> 8])
def reset_prog(setup, frame_irq_off=True):
    pre = bytes([0x78, 0xD8, 0xA2, 0xFF, 0x9A]) + (lda(0x40) + sta(0x4017) if frame_irq_off else b"")
    code = pre + setup + bytes([0x58])
    loop = 0xE100 + len(code)
    return code + bytes([0x4C, loop & 0xFF, loop >> 8])
def count_irq(ack):                                      # PHA; INC $00; BNE +2; INC $01; <ack>; PLA; RTI
    return bytes([0x48, 0xE6, 0x00, 0xD0, 0x02, 0xE6, 0x01]) + ack + bytes([0x68, 0x40])

def build_ines(mapper=0, prg_kb=32, chr_kb=8, reset=None, irq=None, hdr9=0, nes2_timing=None, junk=False):
    n8 = prg_kb // 8
    prg = bytearray(b"\xFF" * (n8 * 8192))
    last = (n8 - 1) * 8192
    prg[last + 0xF0] = 0x40
    code = reset or bytes([0x4C, 0x00, 0xE1])
    prg[last + 0x100:last + 0x100 + len(code)] = code
    prg[last + 0x200:last + 0x200 + len(irq or b"\x40")] = irq or b"\x40"
    prg[last + 0x1FFA:last + 0x2000] = struct.pack("<HHH", 0xE0F0, 0xE100, 0xE200)
    h = bytearray(b"NES\x1a") + bytes([n8 // 2, chr_kb // 8, ((mapper & 0xF) << 4) | 1, (mapper & 0xF0) | (0x08 if nes2_timing is not None else 0)])
    h += bytes(8)
    h[9] = hdr9
    if nes2_timing is not None: h[12] = nes2_timing
    if junk: h[12:16] = b"\x44\x69\x73\x6b"
    return bytes(h) + bytes(prg) + b"\xFF" * (chr_kb * 1024)


def write_rom(name, data):
    p = f"{TMP}/{name}"
    open(p, "wb").write(data)
    return p


class Mon:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port)); self.s.settimeout(60)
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
    def step(self, n): return self.m(f"step {n}")
    def cpu(self, a, n):
        f = f"{TMP}/c{self.port}.bin"; self.m(f"memsave {a:#x} {n} {f}"); return open(f, "rb").read()
    def cycles(self): return int(re.search(r"cycles=(\d+)", self.m("info registers")).group(1))
    def scanline(self): return int(re.search(r"scanline=(\d+)", self.m("info ppu")).group(1))
    def region(self): return re.search(r"region: (\w+)", self.m("info cart")).group(1)
    def count(self):
        d = self.cpu(0, 2); return d[0] | d[1] << 8
    def quit(self):
        try: self.m("quit")
        except Exception: pass
        try: self.p.wait(timeout=10)
        except Exception: self.p.kill()
        return self.p.stderr.read()


def run_cli(args, timeout=10):
    r = subprocess.run([BIN] + args, capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout + r.stderr


def wav_samples(path):
    w = wave.open(path); n = w.getnframes()
    return struct.unpack("<%dh" % n, w.readframes(n)), w.getframerate()

def rising_freq(path, skip=0.3):
    s, rate = wav_samples(path)
    s = s[int(skip * rate):]
    cross = sum(1 for x, y in zip(s, s[1:]) if x <= 0 < y)
    return cross / (len(s) / rate), max(abs(x) for x in s)

def autocorr_period(path, lo, hi, skip=0.3, n=8000):
    s, rate = wav_samples(path)
    s = s[int(skip * rate):int(skip * rate) + n + hi]
    best, bl = None, 0
    for lag in range(lo, hi):
        v = sum(s[i] * s[i + lag] for i in range(0, n, 2))
        if best is None or v > best: best, bl = v, lag
    return bl, rate


PAL_CPU, NTSC_CPU = 1662607.0, 1789773.0
RENDER = lda(0x00) + sta(0x2000) + lda(0x18) + sta(0x2001)

# =====================================================================================================
print("== region selection")
idle = write_rom("idle.nes", build_ines(reset=reset_prog(RENDER)))
rc, out = run_cli(["-machine", "help"])
check("-machine help lists nes-pal", rc == 0 and "nes-pal" in out and "RP2A07" in out)
for args, want, label in (([], "NTSC", "default is NTSC"), (["-machine", "nes-pal"], "PAL", "-machine nes-pal"),
                          (["-machine", "pal"], "PAL", "-machine pal (alias)"), (["-machine", "nes-ntsc"], "NTSC", "-machine nes-ntsc")):
    e = Emu(idle, args); got = e.region(); e.quit()
    check(f"{label} selects {want}", got == want, got)
for kw, want, label in ((dict(hdr9=1), "PAL", "iNES header flag 9 = PAL"), (dict(hdr9=0), "NTSC", "iNES header flag 9 = NTSC"),
                        (dict(nes2_timing=1), "PAL", "NES 2.0 timing 1 (PAL)"), (dict(nes2_timing=0), "NTSC", "NES 2.0 timing 0 (NTSC)"),
                        (dict(nes2_timing=2), "NTSC", "NES 2.0 timing 2 (multi-region) plays as NTSC"),
                        (dict(hdr9=1, junk=True), "NTSC", "a header full of junk (old dump) is not trusted")):
    rom = write_rom("hdr.nes", build_ines(reset=reset_prog(RENDER), **kw))
    e = Emu(rom); got = e.region(); e.quit()
    check(f"header autodetect: {label}", got == want, got)
rom = write_rom("hdr_pal.nes", build_ines(reset=reset_prog(RENDER), hdr9=1))
e = Emu(rom, ["-machine", "nes-ntsc"]); got = e.region(); e.quit()
check("an explicit -machine nes-ntsc overrides a PAL header", got == "NTSC")
rom = write_rom("Some Game (Europe).nes", build_ines(reset=reset_prog(RENDER)))
e = Emu(rom); err = e.quit()
check("a European-looking file name with an NTSC header gets a hint", "looks like a PAL release" in err)
rom = write_rom("dendy.nes", build_ines(reset=reset_prog(RENDER), nes2_timing=3))
e = Emu(rom); err = e.quit()
check("Dendy timing is reported as not emulated", "Dendy" in err)

# =====================================================================================================
print("== frame timing")
def frame_cycles(extra, frames=400):
    e = Emu(idle, extra)
    e.step(20)
    c0 = e.cycles()
    e.step(frames)
    c1 = e.cycles()
    sl = e.scanline()
    e.quit()
    return (c1 - c0) / frames, sl

for extra, name, want in (([], "NTSC", 262 * 341 / 3 - 0.5 / 3 * 1), (["-machine", "nes-pal"], "PAL", 312 * 341 / 3.2)):
    avg, sl = frame_cycles(extra)
    exp = 29780.5 if name == "NTSC" else 33247.5
    check(f"{name}: a frame lasts {exp} CPU cycles on average ({avg:.2f} measured over 400 frames)", abs(avg - exp) < 0.1)
    check(f"{name}: emulation stops at scanline 241 (start of V-Blank)", sl == 241, str(sl))
fps_pal = PAL_CPU / 33247.5
check(f"PAL frame rate works out to {fps_pal:.3f} Hz (not 60)", abs(fps_pal - 50.007) < 0.001)

# =====================================================================================================
print("== APU frame counter, DMC and noise tables")
def irq_count(extra, setup, ack, frames=100, warm=3, frame_irq=True):
    rom = write_rom(f"irq{abs(hash((setup, ack)))}.nes", build_ines(reset=reset_prog(setup, frame_irq_off=not frame_irq), irq=count_irq(ack)))
    e = Emu(rom, extra)
    e.step(warm)
    c0, y0 = e.count(), e.cycles()
    e.step(frames)
    c1, y1 = e.count(), e.cycles()
    e.quit()
    return (c1 - c0) & 0xFFFF, y1 - y0

ack_frame = bytes([0xAD, 0x15, 0x40])                     # LDA $4015 acknowledges the frame IRQ
for extra, name, period in (([], "NTSC", 29830), (["-machine", "nes-pal"], "PAL", 33254)):
    got, cyc = irq_count(extra, lda(0x00) + sta(0x4017), ack_frame)
    check(f"{name}: 4-step frame counter IRQ every {period} cycles ({got} vs {cyc / period:.1f})", abs(got - cyc / period) <= 2)

dmc_setup = lda(0x80) + sta(0x4010) + lda(0x00) + sta(0x4012) + lda(0x01) + sta(0x4013) + lda(0x10) + sta(0x4015)   # 17-byte sample
dmc_ack = lda(0x10) + sta(0x4015)                          # restarting right after the IRQ keeps the DMC fetching every 8 x rate cycles
periods = {}
for extra, name, rate in (([], "NTSC", 428), (["-machine", "nes-pal"], "PAL", 398)):
    got, cyc = irq_count(extra, dmc_setup, dmc_ack, frames=400, frame_irq=False)
    periods[name] = cyc / got
    check(f"{name}: DMC rate 0: one IRQ per 17 byte fetches = 136 x {rate} = {136 * rate} cycles ({periods[name]:.0f} measured)",
          abs(periods[name] - 136 * rate) / (136 * rate) < 0.02)
ratio = periods["NTSC"] / periods["PAL"]
check(f"DMC: the PAL rate table is faster in the ratio 428:398 = {428 / 398:.4f} ({ratio:.4f} measured)", abs(ratio - 428 / 398) < 0.01)

def record(extra, setup, name, frames=70):
    wavp = f"{TMP}/{name}.wav"
    rom = write_rom(f"{name}.nes", build_ines(reset=reset_prog(setup)))
    mach = "nes-pal" if "nes-pal" in extra else "nes-ntsc"
    e = Emu(rom, ["-audiodev", f"wav,id=snd0,path={wavp}", "-machine", f"{mach},audiodev=snd0"])
    e.step(frames)
    e.quit()
    return wavp

pulse = lda(0x01) + sta(0x4015) + lda(0xBF) + sta(0x4000) + lda(0x7F) + sta(0x4002) + lda(0x00) + sta(0x4003)       # 50% duty, period 127
tri = lda(0x04) + sta(0x4015) + lda(0xFF) + sta(0x4008) + lda(0x7F) + sta(0x400A) + lda(0x00) + sta(0x400B)         # period 127
noise = lda(0x08) + sta(0x4015) + lda(0x3F) + sta(0x400C) + lda(0x89) + sta(0x400E) + lda(0x00) + sta(0x400F)       # short mode, period index 9
for extra, name, hz in (([], "NTSC", NTSC_CPU), (["-machine", "nes-pal"], "PAL", PAL_CPU)):
    f, peak = rising_freq(record(extra, pulse, f"pulse_{name}"))
    want = hz / (16 * 128)
    check(f"{name}: pulse channel pitch {want:.1f} Hz ({f:.1f} measured)", abs(f - want) / want < 0.015 and peak > 1000)
    f, peak = rising_freq(record(extra, tri, f"tri_{name}"))
    want = hz / (32 * 128)
    check(f"{name}: triangle channel pitch {want:.1f} Hz ({f:.1f} measured)", abs(f - want) / want < 0.015 and peak > 1000)
for extra, name, per, hz in (([], "NTSC", 254, NTSC_CPU), (["-machine", "nes-pal"], "PAL", 236, PAL_CPU)):
    lag, rate = autocorr_period(record(extra, noise, f"noise_{name}"), 450, 750)
    want = rate / (hz / (per * 93))
    check(f"{name}: noise (short mode, period {per}) repeats every {want:.0f} samples ({lag} measured)", abs(lag - want) <= 8)
want_wrong = 44100 / (PAL_CPU / (254 * 93))
check(f"PAL noise would be {want_wrong - want:.0f} samples off if the NTSC table were used", abs(want_wrong - want) > 20)

# =====================================================================================================
print("== PPU / mappers on PAL")
hide = lda(0xFF) + bytes([0xA2, 0x00, 0x8D, 0x04, 0x20, 0xE8, 0xD0, 0xFA])
mmc3 = hide + lda(0x08) + sta(0x2000) + lda(0x18) + sta(0x2001) + lda(7) + sta(0xC000) + sta(0xC001) + sta(0xE000) + sta(0xE001)
rom = write_rom("mmc3_pal.nes", build_ines(4, 256, 256, reset=reset_prog(mmc3), irq=count_irq(sta(0xE000) + sta(0xE001))))
for extra, name in (([], "NTSC"), (["-machine", "nes-pal"], "PAL")):
    e = Emu(rom, extra)
    e.step(3); c0 = e.count(); e.step(10); c1 = e.count()
    e.quit()
    got, want = c1 - c0, 241 * 10 / 8
    check(f"{name}: MMC3 scanline counter clocks 241 times per frame (pre-render line {'311' if name == 'PAL' else '261'}): {got} vs {want:.1f}", abs(got - want) <= 3)

# savestate round trip on PAL
e = Emu(rom, ["-machine", "nes-pal"])
e.step(5); e("savevm s")
e.step(25); a = (e.count(), e.cycles(), e.scanline())
e("loadvm s"); e.step(25); b = (e.count(), e.cycles(), e.scanline())
check("PAL snapshots replay identically (PPU dot fraction is part of the state)", a == b, f"{a} vs {b}")
e.quit()

print(f"\n{sum(results)}/{len(results)} PAL checks passed")
sys.exit(0 if all(results) else 1)
