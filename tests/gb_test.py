#!/usr/bin/env python3
"""
End-to-end tests for the Game Boy (-machine dmg) core.

No game ROMs are needed: the tests build their own cartridges (tests/gb_rom.py) and check the emulator against
independent Python models (ALU/DAA/shifts, LD HL,SP+e, a BG/window/sprite renderer, timer arithmetic).
Both boot ROM revisions are exercised.  An optional game ROM (e.g. Pokemon Red) adds a smoke test.

usage: python3 tests/gb_test.py dmg_boot.bin dmg_v0.rom [path/to/vnes] [game.gb]
"""
import os, random, re, socket, struct, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gb_rom import Asm, make_cart, LOGO

BIOS = sys.argv[1] if len(sys.argv) > 1 else "dmg_boot.bin"
BIOS0 = sys.argv[2] if len(sys.argv) > 2 else "dmg_v0.rom"
BIN = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "vnes")
GAME = sys.argv[4] if len(sys.argv) > 4 else None
TMP = tempfile.mkdtemp(prefix="vnes-gb-")
PORT = [4900]

results = []
def check(name, ok, detail=""):
    ok = bool(ok)
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"   [{detail}]" if detail else ""), flush=True)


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
    def __init__(self, rom, bios=None, extra=(), keep_sav=False):
        bios = bios or BIOS
        PORT[0] += 1
        self.port = PORT[0]
        self.rom = rom
        args = [BIN, "-rom", rom, "-bios", bios, "-display", "none", "-monitor", f"tcp:127.0.0.1:{self.port},server,nowait",
                "-snapshot", "-S", "-speed", "max", "-palette", "gray"] + list(extra)
        self.p = subprocess.Popen(args, stderr=subprocess.PIPE, text=True)
        for _ in range(100):
            try:
                self.m = Mon(self.port); break
            except (ConnectionRefusedError, OSError):
                time.sleep(0.05)
        else:
            raise RuntimeError("emulator did not start")
    def __call__(self, c): return self.m(c)
    def step(self, n): return self.m(f"step {n}")
    def mem(self, addr, n):
        f = f"{TMP}/mem{self.port}.bin"
        self.m(f"memsave {addr:#x} {n} {f}")
        return open(f, "rb").read()
    def regs(self):
        t = self.m("info registers")
        d = {k: int(v, 16) for k, v in re.findall(r"(PC|SP|AF|BC|DE|HL|IE|IF|DIV)=([0-9A-F]+)", t)}
        d["cycles"] = int(re.search(r"cycles=(\d+)", t).group(1))
        d["text"] = t
        return d
    def shot(self, name):
        path = f"{TMP}/{name}.ppm"
        self.m(f"screendump {path}")
        d = open(path, "rb").read()
        mm = re.match(rb"P6\n(\d+) (\d+)\n255\n", d)
        return int(mm.group(1)), int(mm.group(2)), d[mm.end():]
    def run_until(self, addr, value, first=345, chunk=40, limit=6000):
        """step past the boot ROM, then until the byte at `addr` equals `value`"""
        self.step(first)
        n = first
        while n < limit:
            if self.mem(addr, 1)[0] == value: return True
            self.step(chunk); n += chunk
        return False
    def quit(self):
        try: self.m("quit")
        except Exception: pass
        try: self.p.wait(timeout=10)
        except Exception: self.p.kill()
        return self.p.stderr.read() if self.p.stderr else ""


def write_rom(name, data):
    path = f"{TMP}/{name}"
    open(path, "wb").write(data)
    return path


def run_cli(args, timeout=10):
    r = subprocess.run([BIN] + args, capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout + r.stderr


# =====================================================================================================
# 0. command line
# =====================================================================================================
idle = Asm(); idle.label("l"); idle.jr("l")
idle_rom = write_rom("idle.gb", make_cart(idle.link()))

rc, out = run_cli(["-machine", "help"])
check("-machine help lists the Game Boy", rc == 0 and "dmg" in out and "gameboy" in out)
rc, out = run_cli(["-rom", idle_rom, "-display", "none"])
check("Game Boy without -bios is refused with a clear message", rc != 0 and "-bios" in out, out.strip()[:90])
short = write_rom("short.bin", b"\x00" * 100)
rc, out = run_cli(["-rom", idle_rom, "-bios", short, "-display", "none"])
check("boot ROM of the wrong size is refused", rc != 0 and "256 bytes" in out, out.strip()[:90])
rc, out = run_cli(["-rom", idle_rom, "-bios", "/nonexistent/boot.bin", "-display", "none"])
check("missing boot ROM is reported", rc != 0 and "cannot open" in out)
rc, out = run_cli(["-rom", idle_rom, "-bios", BIOS, "-display", "none", "-device", "zapper-light-gun"])
check("the NES Zapper is refused on the Game Boy", rc != 0 and "NES peripheral" in out, out.strip()[:90])
rc, out = run_cli(["-rom", idle_rom, "-bios", BIOS, "-display", "none", "-palette", "pink"])
check("unknown palette is refused", rc != 0 and "palette" in out)
bad_logo = bytearray(make_cart(idle.link())); bad_logo[0x110] ^= 0xFF
e = Emu(write_rom("badlogo.gb", bytes(bad_logo)))
err = e.quit()
check("a wrong Nintendo logo is flagged", "Nintendo logo" in err)
unsupported = bytearray(make_cart(idle.link())); unsupported[0x147] = 0x20          # MBC6
rc, out = run_cli(["-rom", write_rom("mbc6.gb", bytes(unsupported)), "-bios", BIOS, "-display", "none"])
check("unsupported mapper is refused", rc != 0 and "unsupported cartridge type" in out)
nes_like = write_rom("fake.nes", b"NES\x1a" + b"\x00" * 100)
rc, out = run_cli(["-rom", nes_like, "-machine", "dmg", "-bios", BIOS, "-display", "none"])
check("an NES image with -machine dmg is refused", rc != 0 and "NES image" in out)

# =====================================================================================================
# 1. both boot ROM revisions: identification and hand-off state
# =====================================================================================================
HANDOFF = {   # documented register values when the boot ROM jumps to the cartridge
    BIOS:  ("DMG boot ROM", 0x59C8598E, "AF=01B0", "BC=0013", "DE=00D8", "HL=014D"),
    BIOS0: ("DMG0 boot ROM", 0xC2F5CC97, "AF=0100", "BC=FF13", "DE=00C1", "HL=8403"),
}
for bios, (label, crc, af, bc, de, hl) in HANDOFF.items():
    e = Emu(idle_rom, bios=bios)
    info = e("info bios")
    check(f"{os.path.basename(bios)}: recognised as {label}", f"{crc:08x}" in info and label in info, info.splitlines()[2])
    check(f"{os.path.basename(bios)}: boot ROM is mapped at power-on", "mapped over $0000-$00FF: yes" in info)
    seen = None
    for n in range(40):
        e.step(10)
        t = e("info registers")
        if "boot_rom=off" in t:
            seen = t; break
    check(f"{os.path.basename(bios)}: boot ROM finishes and unmaps itself", seen is not None)
    if seen:
        flat = seen.replace("\n", " ")
        for want in (af, bc, de, hl):
            check(f"{os.path.basename(bios)}: hand-off {want}", want in flat, flat.split("[")[0].strip())
        check(f"{os.path.basename(bios)}: LCD on with BGP=FC after boot", "LCDC=91" in e("info ppu") and "BGP=FC" in e("info ppu"))
    e.step(5)
    check(f"{os.path.basename(bios)}: execution continues in the cartridge", 0x150 <= e.regs()["PC"] < 0x160)
    e.quit()

# the boot logo: top of the screen at the first frames is blank, the logo then scrolls down to the middle.
e = Emu(idle_rom)
e.step(20)
w, h, img = e.shot("boot_early")
e.step(315)
w2, h2, img2 = e.shot("boot_late")
dark = lambda im: sum(1 for i in range(0, len(im), 3) if im[i] < 0x40)
check("boot logo: blank screen early, logo visible once it has scrolled in", dark(img) == 0 and dark(img2) > 300, f"{dark(img)} -> {dark(img2)} dark pixels")
check("boot logo: LCD is 160x144", (w, h) == (160, 144))
e.quit()

# =====================================================================================================
# 2. cartridge RAM (SRAM) - 8 KiB, persisted in <rom>.sav
# =====================================================================================================
def sram_rom(ram_code=0x02, cart_type=0x03):
    a = Asm()
    a.di(); a.ld_sp_nn(0xDFFF)
    a.ld_r_n("a", 0x0A); a.ld_mem_a(0x0000)                     # enable cartridge RAM
    for i, ch in enumerate(b"VNES"):                             # magic present?
        a.ld_a_mem(0xA001 + i); a.alu_n("cp", ch); a.jr_nz("fresh")
    a.ld_a_mem(0xA000); a.inc("a"); a.jr("store")
    a.label("fresh")
    for i, ch in enumerate(b"VNES"):
        a.ld_r_n("a", ch); a.ld_mem_a(0xA001 + i)
    a.ld_r_n("a", 1)
    a.label("store")
    a.ld_mem_a(0xA000); a.ld_mem_a(0xC000)                       # boot counter -> $A000 and WRAM
    a.ld_rr_nn("hl", 0xA100)                                     # fill $A100-$BFFF with low^high
    a.label("w"); a.ld_r_r("a", "l"); a.alu("xor", "h"); a.ld_hli_a()
    a.ld_r_r("a", "h"); a.alu_n("cp", 0xC0); a.jr_nz("w")
    a.ld_rr_nn("hl", 0xA100); a.ld_rr_nn("bc", 0)                # verify, count mismatches in BC
    a.label("v"); a.ld_r_r("a", "l"); a.alu("xor", "h"); a.ld_r_r("e", "a")
    a.ld_r_r("a", "(hl)"); a.alu("cp", "e"); a.jr_z("ok"); a.inc16("bc")
    a.label("ok"); a.inc16("hl"); a.ld_r_r("a", "h"); a.alu_n("cp", 0xC0); a.jr_nz("v")
    a.ld_r_r("a", "c"); a.ld_mem_a(0xC001); a.ld_r_r("a", "b"); a.ld_mem_a(0xC002)
    a.ld_r_n("a", 0x00); a.ld_mem_a(0x0000)                      # disable RAM: reads must give $FF
    a.ld_a_mem(0xA000); a.ld_mem_a(0xC003)
    a.ld_r_n("a", 0x0A); a.ld_mem_a(0x0000)
    a.ld_a_mem(0xBFFF); a.ld_mem_a(0xC004)                       # last byte of the 8 KiB window
    a.ld_r_n("a", 0xA5); a.ld_mem_a(0xC0FF)
    a.label("end"); a.jr("end")
    return write_rom(f"sram_{ram_code}_{cart_type}.gb", make_cart(a.link(), cart_type=cart_type, ram_code=ram_code))

rom = sram_rom()
sav = rom[:-3] + ".sav"
if os.path.exists(sav): os.remove(sav)
e = Emu(rom)
ok = e.run_until(0xC0FF, 0xA5)
m = e.mem(0xC000, 8)
check("SRAM: test program completed", ok)
check("SRAM: counter starts at 1 on a fresh cartridge", m[0] == 1, f"{m[0]}")
check("SRAM: all 8 KiB window writes read back correctly ($A100-$BFFF)", m[1] == 0 and m[2] == 0, f"{m[1] | m[2] << 8} mismatches")
check("SRAM: RAM disabled reads $FF", m[3] == 0xFF, f"{m[3]:02X}")
check("SRAM: $BFFF (last byte) holds its own value", m[4] == (0xFF ^ 0xBF), f"{m[4]:02X}")
check("SRAM: info sram reports 8 KiB", "8192 bytes = 8 KiB" in e("info sram"), e("info sram"))
e.quit()
check("SRAM: .sav file is exactly 8192 bytes", os.path.exists(sav) and os.path.getsize(sav) == 8192,
      str(os.path.getsize(sav)) if os.path.exists(sav) else "missing")
d = open(sav, "rb").read()
check("SRAM: file holds the program's data", d[0] == 1 and d[1:5] == b"VNES" and d[0x100] == (0x00 ^ 0xA1) and d[0x1FFF] == 0x40)
e = Emu(rom)
e.run_until(0xC0FF, 0xA5)
check("SRAM: contents survive a restart (counter 1 -> 2)", e.mem(0xC000, 1)[0] == 2)
e.quit()
e = Emu(rom)
e.run_until(0xC0FF, 0xA5)
check("SRAM: ... and again (3)", e.mem(0xC000, 1)[0] == 3)
e("system_reset")
e.step(345)
n = 0
while e.mem(0xC0FF, 1)[0] != 0xA5 and n < 200: e.step(10); n += 1
check("SRAM: survives system_reset (counter 4)", e.mem(0xC000, 1)[0] == 4)
e.quit()
os.remove(sav)
e = Emu(rom, extra=["-sram", "none"])
e.run_until(0xC0FF, 0xA5); e.quit()
check("SRAM: -sram none writes no file", not os.path.exists(sav))
custom = f"{TMP}/custom.sav"
e = Emu(rom, extra=["-sram", custom])
e.run_until(0xC0FF, 0xA5); e.quit()
check("SRAM: -sram file selects the save path", os.path.exists(custom) and os.path.getsize(custom) == 8192)
# a cartridge with no RAM at all: -sram forces the 8 KiB window
norom = sram_rom(ram_code=0, cart_type=0x01)
nosav = f"{TMP}/forced.sav"
e = Emu(norom, extra=["-sram", nosav])
e.run_until(0xC0FF, 0xA5)
m = e.mem(0xC000, 5)
check("SRAM: -sram forces 8 KiB on a RAM-less cartridge", m[0] == 1 and m[1] == 0 and m[2] == 0)
e.quit()
check("SRAM: forced file is 8192 bytes", os.path.exists(nosav) and os.path.getsize(nosav) == 8192)
nonbat = sram_rom(ram_code=2, cart_type=0x02)                    # MBC1+RAM, no battery
nbsav = nonbat[:-3] + ".sav"
e = Emu(nonbat)
e.run_until(0xC0FF, 0xA5); e.quit()
check("SRAM: no .sav is written for a RAM cartridge without battery", not os.path.exists(nbsav))

# =====================================================================================================
# 3. mapper bank switching
# =====================================================================================================
def bank_rom(cart_type, nbanks=8):
    a = Asm()
    a.di(); a.ld_sp_nn(0xDFFF)
    a.ld_rr_nn("de", 0xC010)
    for bank in list(range(0, nbanks)) + [0]:
        a.ld_r_n("a", bank); a.ld_mem_a(0x2000)
        a.ld_a_mem(0x4000); a.ld_de_a(); a.inc16("de")
    a.ld_r_n("a", 0xA5); a.ld_mem_a(0xC0FF)
    a.label("end"); a.jr("end")
    size = nbanks * 0x4000
    cart = bytearray(make_cart(a.link(), cart_type=cart_type, ram_code=0, rom_size=size))
    for b in range(1, nbanks):                                          # marker at the first byte of every switchable bank
        cart[b * 0x4000] = 0x40 + b
    return write_rom(f"bank_{cart_type:02x}.gb", bytes(cart))

for ctype, name, expect in ((0x01, "MBC1", [1, 1, 2, 3, 4, 5, 6, 7, 1]), (0x11, "MBC3", [1, 1, 2, 3, 4, 5, 6, 7, 1]),
                            (0x19, "MBC5", [None, 1, 2, 3, 4, 5, 6, 7, None])):
    rom = bank_rom(ctype)
    e = Emu(rom)
    e.run_until(0xC0FF, 0xA5)
    got = e.mem(0xC010, 9)
    e.quit()
    want = []
    for b in range(9):
        eb = expect[b]
        want.append(None if eb is None else 0x40 + eb)
    cart = open(rom, "rb").read()
    if expect[0] is None: want[0] = cart[0x0000]                                # MBC5 really maps bank 0 at $4000
    if expect[8] is None: want[8] = cart[0x0000]
    ok = all(w is None or g == w for g, w in zip(got, want))
    check(f"{name}: ROM bank switching (bank 0 request maps as on hardware)", ok, " ".join(f"{g:02X}" for g in got))

# =====================================================================================================
# 4. CPU: ALU / DAA / rotates / CB ops against an independent Python model
# =====================================================================================================
FTAB = [0x00, 0x10, 0x40, 0x50, 0x20, 0x30, 0x60, 0x70, 0x80, 0x90, 0xC0, 0xD0, 0xA0, 0xB0, 0xE0, 0xF0]
BTAB = [0x01, 0x0F, 0x80, 0xFF, 0x00, 0x10, 0x7F, 0xF0]

def mk(a, b, c, h, n=0, z=0):
    return (0x80 if z else 0) | (0x40 if n else 0) | (0x20 if h else 0) | (0x10 if c else 0)

def ref_alu(op, a, b, f):
    c = 1 if f & 0x10 else 0
    if op in (0, 1):
        cin = c if op == 1 else 0
        r = a + b + cin
        return r & 0xFF, mk(0, 0, r > 0xFF, (a & 0xF) + (b & 0xF) + cin > 0xF, 0, (r & 0xFF) == 0)
    if op in (2, 3, 7):
        cin = c if op == 3 else 0
        r = a - b - cin
        flags = mk(0, 0, r < 0, (a & 0xF) - (b & 0xF) - cin < 0, 1, (r & 0xFF) == 0)
        return (a if op == 7 else r & 0xFF), flags
    r = (a & b, a ^ b, a | b)[op - 4]
    return r, mk(0, 0, 0, op == 4, 0, r == 0)

def ref_daa(a, f):
    n, h, c = f & 0x40, f & 0x20, f & 0x10
    adj = 0
    if h or (not n and (a & 0xF) > 9): adj |= 6
    if c or (not n and a > 0x99): adj |= 0x60; c = 0x10
    a = (a - adj if n else a + adj) & 0xFF
    return a, (0x80 if a == 0 else 0) | n | c

def ref_cbshift(kind, a, f):
    c = 1 if f & 0x10 else 0
    if kind == 0: out = a >> 7; r = ((a << 1) | out) & 0xFF
    elif kind == 1: out = a & 1; r = (a >> 1) | (out << 7)
    elif kind == 2: out = a >> 7; r = ((a << 1) | c) & 0xFF
    elif kind == 3: out = a & 1; r = (a >> 1) | (c << 7)
    elif kind == 4: out = a >> 7; r = (a << 1) & 0xFF
    elif kind == 5: out = a & 1; r = (a >> 1) | (a & 0x80)
    elif kind == 6: out = 0; r = ((a << 4) | (a >> 4)) & 0xFF
    else: out = a & 1; r = a >> 1
    return r, (0x80 if r == 0 else 0) | (0x10 if out else 0)

def ref_acc_rot(kind, a, f):                     # RLCA RRCA RLA RRA: Z is always cleared
    r, fl = ref_cbshift(kind, a, f)
    return r, fl & 0x10

TESTS = []                                       # (name, [bytes], nf, nb, model(a,b,f)->(a,f))
for i, nm in enumerate(("ADD", "ADC", "SUB", "SBC", "AND", "XOR", "OR", "CP")):
    TESTS.append((f"{nm} A,B", [0x80 | i << 3], 4, 8, lambda a, b, f, i=i: ref_alu(i, a, b, f)))
TESTS.append(("INC A", [0x3C], 16, 1, lambda a, b, f: ((a + 1) & 0xFF, (f & 0x10) | (0x80 if ((a + 1) & 0xFF) == 0 else 0) | (0x20 if (a & 0xF) == 0xF else 0))))
TESTS.append(("DEC A", [0x3D], 16, 1, lambda a, b, f: ((a - 1) & 0xFF, (f & 0x10) | 0x40 | (0x80 if ((a - 1) & 0xFF) == 0 else 0) | (0x20 if (a & 0xF) == 0 else 0))))
TESTS.append(("DAA", [0x27], 16, 1, lambda a, b, f: ref_daa(a, f)))
TESTS.append(("CPL", [0x2F], 16, 1, lambda a, b, f: (a ^ 0xFF, (f & 0x90) | 0x60)))
TESTS.append(("SCF", [0x37], 16, 1, lambda a, b, f: (a, (f & 0x80) | 0x10)))
TESTS.append(("CCF", [0x3F], 16, 1, lambda a, b, f: (a, (f & 0x80) | (0 if f & 0x10 else 0x10))))
for opc, nm, kind in ((0x07, "RLCA", 0), (0x0F, "RRCA", 1), (0x17, "RLA", 2), (0x1F, "RRA", 3)):
    TESTS.append((nm, [opc], 4, 1, lambda a, b, f, k=kind: ref_acc_rot(k, a, f)))
for kind, nm in enumerate(("RLC", "RRC", "RL", "RR", "SLA", "SRA", "SWAP", "SRL")):
    TESTS.append((f"{nm} A", [0xCB, kind << 3 | 7], 4, 1, lambda a, b, f, k=kind: ref_cbshift(k, a, f)))
for bit in range(8):
    TESTS.append((f"BIT {bit},A", [0xCB, 0x40 | bit << 3 | 7], 16, 1,
                  lambda a, b, f, bit=bit: (a, (f & 0x10) | 0x20 | (0 if a >> bit & 1 else 0x80))))
    TESTS.append((f"RES {bit},A", [0xCB, 0x80 | bit << 3 | 7], 2, 1, lambda a, b, f, bit=bit: (a & ~(1 << bit) & 0xFF, f)))
    TESTS.append((f"SET {bit},A", [0xCB, 0xC0 | bit << 3 | 7], 2, 1, lambda a, b, f, bit=bit: (a | (1 << bit), f)))

def make_alu_cart():
    a = Asm()
    a.labels["btab"] = 0x1010
    a.di(); a.ld_sp_nn(0xDFFF)
    for i, (nm, code, nf, nb, model) in enumerate(TESTS):
        b1 = code[0]; b2 = code[1] if len(code) > 1 else 0xC9
        a.ld_r_n("a", b1); a.ld_mem_a(0xC000)
        a.ld_r_n("a", b2); a.ld_mem_a(0xC001)
        a.ld_r_n("a", 0xC9); a.ld_mem_a(0xC002)
        a.ld_r_n("a", nf); a.ld_mem_a(0xC0E0)
        a.ld_r_n("a", nb); a.ld_mem_a(0xC0E1)
        a.call("runner")
        a.ld_r_r("a", "e"); a.ld_mem_a(0xC100 + 2 * i)
        a.ld_r_r("a", "d"); a.ld_mem_a(0xC101 + 2 * i)
    a.ld_r_n("a", 0xA5); a.ld_mem_a(0xC0FF)
    a.label("end"); a.jr("end")
    a.label("runner")
    a.ld_rr_nn("de", 0)
    a.ld_r_n("a", 0); a.ld_mem_a(0xC0F0)
    a.label("r_f")
    a.ld_r_n("a", 0); a.ld_mem_a(0xC0F1)
    a.label("r_a")
    a.ld_rr_label("hl", "btab")
    a.ld_a_mem(0xC0E1); a.ld_mem_a(0xC0F2)
    a.label("r_b")
    a.ld_a_hli(); a.ld_r_r("b", "a")
    a.push("hl")
    a.ld_a_mem(0xC0F0); a.ld_r_r("l", "a"); a.ld_r_n("h", 0x10); a.ld_r_r("a", "(hl)"); a.ld_r_r("c", "a")
    a.ld_a_mem(0xC0F1); a.ld_r_r("h", "a"); a.ld_r_r("l", "c")
    a.push("hl"); a.pop("af"); a.pop("hl")
    a.call_abs(0xC000)
    a.push("af"); a.pop("bc")
    a.ld_r_r("a", "b"); a.call("mix")
    a.ld_r_r("a", "c"); a.call("mix")
    a.ld_a_mem(0xC0F2); a.dec("a"); a.ld_mem_a(0xC0F2); a.jr_nz("r_b")
    a.ld_a_mem(0xC0F1); a.inc("a"); a.ld_mem_a(0xC0F1); a.jr_nz("r_a")
    a.ld_a_mem(0xC0F0); a.inc("a"); a.ld_mem_a(0xC0F0); a.ld_r_r("b", "a")
    a.ld_a_mem(0xC0E0); a.alu("cp", "b"); a.jr_nz("r_f")
    a.ret()
    a.label("mix")
    a.cb(4, "e"); a.cb(2, "d"); a.jr_nc("m1"); a.cb_raw(0xC3)
    a.label("m1"); a.alu("xor", "e"); a.ld_r_r("e", "a"); a.ret()
    code = a.link()
    assert 0x150 + len(code) < 0x1000, 0x150 + len(code)
    return make_cart(code, vectors={0x1000: bytes(FTAB), 0x1010: bytes(BTAB)})

def py_checksum(model, nf, nb):
    de = 0
    for f in FTAB[:nf]:
        for av in range(256):
            for b in BTAB[:nb]:
                ra, rf = model(av, b, f)
                for x in (ra & 0xFF, rf & 0xF0):
                    de = ((de << 1) | (de >> 15)) & 0xFFFF
                    de ^= x
    return de

alu_path = write_rom("alu.gb", make_alu_cart())
e = Emu(alu_path)
ok = e.run_until(0xC0FF, 0xA5, chunk=100, limit=20000)
check("CPU: ALU test program ran to completion", ok)
words = e.mem(0xC100, 2 * len(TESTS))
e.quit()
bad = []
for i, (nm, code, nf, nb, model) in enumerate(TESTS):
    got = words[2 * i] | words[2 * i + 1] << 8
    want = py_checksum(model, nf, nb)
    if got != want: bad.append(f"{nm} got {got:04X} want {want:04X}")
groups = {"ALU A,B (ADD ADC SUB SBC AND XOR OR CP)": TESTS[:8], "INC/DEC A": TESTS[8:10], "DAA": TESTS[10:11],
          "CPL SCF CCF": TESTS[11:14], "RLCA RRCA RLA RRA": TESTS[14:18], "CB rotates/shifts/SWAP": TESTS[18:26],
          "BIT/RES/SET b,A": TESTS[26:]}
for gname, tl in groups.items():
    names = {t[0] for t in tl}
    gb = [b for b in bad if b.split(" got")[0] in names]
    check(f"CPU: {gname} - every input/flag combination matches the model ({len(tl)} ops)", not gb, "; ".join(gb[:3]))

# ---- LD HL,SP+e and ADD SP,e: flags from the low-byte carries
SPV = [0x0000, 0x000F, 0x00FF, 0x0FFF, 0xFFFF, 0x1234, 0x8000, 0xFFF8]
EV = [0x00, 0x01, 0x0F, 0x10, 0x7F, 0x80, 0xFF, 0xF8]
def sp_rom():
    a = Asm()
    a.di(); a.ld_sp_nn(0xDFFF)
    ptr = 0xC200
    for spv in SPV:
        for ev in EV:
            for opc in (0xF8, 0xE8):
                a.ld_rr_nn("hl", spv); a.ld_sp_hl()
                a.db(opc, ev)
                a.ld_mem_sp(0xC1F0)                 # SP after the instruction
                a.ld_sp_nn(0xDFFF)
                a.push("af"); a.pop("bc")
                a.ld_r_r("a", "c"); a.ld_mem_a(ptr); ptr += 1
                a.ld_r_r("a", "h"); a.ld_mem_a(ptr); ptr += 1
                a.ld_r_r("a", "l"); a.ld_mem_a(ptr); ptr += 1
                a.ld_a_mem(0xC1F0); a.ld_mem_a(ptr); ptr += 1
                a.ld_a_mem(0xC1F1); a.ld_mem_a(ptr); ptr += 1
    a.ld_r_n("a", 0xA5); a.ld_mem_a(0xC0FF)
    a.label("end"); a.jr("end")
    return a.link(), ptr
code, end_ptr = sp_rom()
sp_path = write_rom("sp.gb", make_cart(code, rom_size=0x8000))
e = Emu(sp_path)
ok = e.run_until(0xC0FF, 0xA5)
raw = e.mem(0xC200, end_ptr - 0xC200)
e.quit()
mism = []
idx = 0
for spv in SPV:
    for ev in EV:
        for opc in (0xF8, 0xE8):
            f, h, l, sl, sh = raw[idx:idx + 5]; idx += 5
            res = (spv + (ev - 256 if ev >= 128 else ev)) & 0xFFFF
            wf = (0x20 if (spv & 0xF) + (ev & 0xF) > 0xF else 0) | (0x10 if (spv & 0xFF) + ev > 0xFF else 0)
            if f != wf: mism.append(f"{'LD HL,SP+e' if opc == 0xF8 else 'ADD SP,e'} sp={spv:04X} e={ev:02X} F={f:02X} want {wf:02X}")
            if opc == 0xF8 and (h << 8 | l) != res: mism.append(f"LD HL,SP+e result sp={spv:04X} e={ev:02X}")
            if opc == 0xE8 and (sh << 8 | sl) != res: mism.append(f"ADD SP,e result sp={spv:04X} e={ev:02X}")
check("CPU: LD HL,SP+e and ADD SP,e results and H/C flags (128 cases)", ok and not mism, "; ".join(mism[:3]))

# =====================================================================================================
# 5. timer, interrupts, HALT
# =====================================================================================================
def timer_rom(tac, tma):
    a = Asm()
    a.di(); a.ld_sp_nn(0xDFFF)
    a.ld_r_n("a", 0); a.ld_mem_a(0xC200); a.ld_mem_a(0xC201); a.ld_mem_a(0xC202)
    a.ld_r_n("a", tma); a.ldh_mem(0x06)
    a.ld_r_n("a", tac); a.ldh_mem(0x07)
    a.ld_r_n("a", 0x40); a.ldh_mem(0x45)          # LYC = $40
    a.ld_r_n("a", 0x40); a.ldh_mem(0x41)          # STAT: LYC interrupt
    a.ld_r_n("a", 0x07); a.ldh_mem(0xFF)          # IE: vblank + STAT + timer
    a.ld_r_n("a", 0); a.ldh_mem(0x0F)
    a.ei()
    a.label("loop"); a.halt(); a.nop(); a.jr("loop")
    def handler(addr_counter):
        h = Asm(org=0)
        h.push("af"); h.ld_a_mem(addr_counter); h.inc("a"); h.ld_mem_a(addr_counter); h.pop("af"); h.reti()
        return h.link()
    vec = {0x40: bytes([0xC3, 0x00, 0x02]), 0x48: bytes([0xC3, 0x10, 0x02]), 0x50: bytes([0xC3, 0x20, 0x02]),   # JP stubs
           0x200: handler(0xC200), 0x210: handler(0xC202), 0x220: handler(0xC201)}
    return write_rom(f"timer_{tac}.gb", make_cart(a.link(), vectors=vec))

for tac, div in ((5, 16), (6, 64), (7, 256), (4, 1024)):
    tma = 0xF0 if tac == 4 else 0x00
    period = (256 - tma) * div                   # T-cycles between TIMA overflows
    e = Emu(timer_rom(tac, tma))
    e.step(345)
    r0 = e.regs(); c0 = e.mem(0xC200, 3)
    e.step(240)
    r1 = e.regs(); c1 = e.mem(0xC200, 3)
    e.quit()
    dc = r1["cycles"] - r0["cycles"]
    got = (c1[1] - c0[1]) % 256                                    # the handler counts in one byte
    want = dc / period
    err = (got - want + 128) % 256 - 128
    check(f"timer: TAC={tac:#04x} overflow interrupts match {period}-cycle period", abs(err) <= 1.01,
          f"{got} vs {want:.2f} (mod 256), {want:.0f} overflows in {dc} cycles")
    if tac == 5:
        frames = 240
        check("interrupts: one VBlank interrupt per frame", abs((c1[0] - c0[0]) - frames) <= 1, f"{c1[0] - c0[0]} in {frames} frames")
        check("interrupts: one LYC (STAT) interrupt per frame", abs((c1[2] - c0[2]) - frames) <= 1, f"{c1[2] - c0[2]}")

# =====================================================================================================
# 6. OAM DMA
# =====================================================================================================
def dma_rom():
    a = Asm()
    a.di(); a.ld_sp_nn(0xDFFF)
    a.ld_rr_nn("hl", 0xC300); a.ld_r_n("b", 160); a.ld_r_n("a", 7)
    a.label("fill"); a.ld_hli_a(); a.alu_n("add", 3); a.dec("b"); a.jr_nz("fill")
    # wait for vblank so the PPU does not block OAM
    a.label("w"); a.ldh_a(0x44); a.alu_n("cp", 0x90); a.jr_nz("w")
    a.ld_r_n("a", 0xC3); a.ldh_mem(0x46)
    a.ld_r_n("b", 60); a.label("d"); a.dec("b"); a.jr_nz("d")            # > 160 cycles
    a.ld_r_n("a", 0); a.ldh_mem(0x40)                                    # LCD off: OAM is readable at any time
    a.ld_rr_nn("hl", 0xFE00); a.ld_rr_nn("de", 0xC400); a.ld_r_n("b", 160)
    a.label("cp"); a.ld_a_hli(); a.ld_de_a(); a.inc16("de"); a.dec("b"); a.jr_nz("cp")
    a.ld_r_n("a", 0xA5); a.ld_mem_a(0xC0FF)
    a.label("end"); a.jr("end")
    return write_rom("dma.gb", make_cart(a.link()))
e = Emu(dma_rom())
ok = e.run_until(0xC0FF, 0xA5)
src = e.mem(0xC300, 160); dst = e.mem(0xC400, 160)
e.quit()
check("OAM DMA copies 160 bytes from the source page", ok and src == dst and src[0] == 7 and src[1] == 10)

# =====================================================================================================
# 7. PPU: BG / window / sprites against an independent renderer
# =====================================================================================================
SHADE = [0xFF, 0xAA, 0x55, 0x00]

def make_scene(seed):
    r = random.Random(seed)
    tiles = bytes(r.randrange(256) for _ in range(0x1800))
    maps = bytes(r.randrange(256) for _ in range(0x800))
    oam = bytearray()
    for i in range(40):
        oam += bytes([r.randrange(16, 60), r.randrange(0, 168), r.randrange(256),
                      (r.randrange(2) << 7) | (r.randrange(2) << 6) | (r.randrange(2) << 5) | (r.randrange(2) << 4)])
    return tiles, maps, bytes(oam)

def ppu_rom(scene, regs):
    tiles, maps, oam = scene
    lcdc, scx, scy, wx, wy, bgp, obp0, obp1 = regs
    a = Asm()
    a.di(); a.ld_sp_nn(0xDFFF)
    a.label("w"); a.ldh_a(0x44); a.alu_n("cp", 0x90); a.jr_nz("w")
    a.ld_r_n("a", 0); a.ldh_mem(0x40)                                 # LCD off
    for dst, label, n in ((0x8000, "tiles", 0x1800), (0x9800, "maps", 0x800), (0xFE00, "oam", 160)):
        a.ld_rr_nn("hl", dst); a.ld_rr_label("de", label); a.ld_rr_nn("bc", n); a.call("copy")
    for reg, v in ((0x47, bgp), (0x48, obp0), (0x49, obp1), (0x43, scx), (0x42, scy), (0x4B, wx), (0x4A, wy)):
        a.ld_r_n("a", v); a.ldh_mem(reg)
    a.ld_r_n("a", lcdc); a.ldh_mem(0x40)
    a.label("end"); a.jr("end")
    a.label("copy"); a.ld_a_de(); a.ld_hli_a(); a.inc16("de"); a.dec16("bc"); a.ld_r_r("a", "b"); a.alu("or", "c"); a.jr_nz("copy"); a.ret()
    a.labels["tiles"] = 0x1000
    a.labels["maps"] = 0x1000 + 0x1800
    a.labels["oam"] = 0x1000 + 0x1800 + 0x800
    code = a.link()
    assert 0x150 + len(code) < 0x1000
    return make_cart(code, vectors={0x1000: tiles + maps + oam})

def ref_render(scene, regs):
    tiles, maps, oam = scene
    lcdc, scx, scy, wx, wy, bgp, obp0, obp1 = regs
    vram = tiles + maps

    def tile_px(addr, x, y):
        lo, hi = vram[addr + 2 * y], vram[addr + 2 * y + 1]
        return ((hi >> (7 - x)) & 1) << 1 | ((lo >> (7 - x)) & 1)

    def bg_color(t, x, y):
        addr = t * 16 if lcdc & 0x10 else 0x1000 + (t - 256 if t > 127 else t) * 16
        return tile_px(addr, x, y)

    img = []
    for y in range(144):
        bgc = [0] * 160
        line = [0] * 160
        if lcdc & 1:
            base = 0x1C00 if lcdc & 8 else 0x1800
            for x in range(160):
                px, py = (x + scx) & 255, (y + scy) & 255
                bgc[x] = bg_color(vram[base + (py >> 3) * 32 + (px >> 3)], px & 7, py & 7)
            if lcdc & 0x20 and y >= wy and wx <= 166:
                wbase = 0x1C00 if lcdc & 0x40 else 0x1800
                for x in range(max(0, wx - 7), 160):
                    px, py = x - (wx - 7), y - wy
                    bgc[x] = bg_color(vram[wbase + (py >> 3) * 32 + (px >> 3)], px & 7, py & 7)
            line = [(bgp >> (2 * c)) & 3 for c in bgc]
        if lcdc & 2:
            h = 16 if lcdc & 4 else 8
            on_line = [i for i in range(40) if oam[4 * i] - 16 <= y < oam[4 * i] - 16 + h][:10]
            for x in range(160):
                cands = []
                for i in on_line:
                    sy, sx, tile, attr = oam[4 * i] - 16, oam[4 * i + 1] - 8, oam[4 * i + 2], oam[4 * i + 3]
                    if not (sx <= x < sx + 8): continue
                    row = y - sy
                    if attr & 0x40: row = h - 1 - row
                    if h == 16: tile &= 0xFE
                    col = x - sx
                    if attr & 0x20: col = 7 - col
                    c = tile_px(tile * 16, col, row) if row < 8 else tile_px((tile + 1) * 16, col, row - 8)
                    if c: cands.append((oam[4 * i + 1], i, c, attr))
                if cands:
                    _, _, c, attr = min(cands)
                    if not (attr & 0x80 and bgc[x]):
                        line[x] = ((obp1 if attr & 0x10 else obp0) >> (2 * c)) & 3
        img.append(line)
    return img

SCENES = [
    ("BG, 8000 tiles, map 9800",              0x91, 0, 0, 0, 0, 0xE4, 0xE4, 0xE4),
    ("BG scrolled + 8x8 sprites + palettes",  0x93, 13, 37, 0, 0, 0x1B, 0xD2, 0x4B),
    ("signed tile addressing + 8x16 sprites", 0x87, 250, 100, 0, 0, 0xE4, 0xE4, 0x1B),
    ("window at (53,40), map 9C00",           0xFB, 5, 9, 60, 40, 0xE4, 0xD2, 0xE4),
    ("full-screen window, 8x16 sprites",      0xFF, 77, 3, 7, 0, 0x1B, 0xE4, 0xD2),
    ("BG off, window off-screen, sprites",    0x82, 0, 0, 166, 10, 0xE4, 0xE4, 0xE4),
]
for si, (name, lcdc, scx, scy, wx, wy, bgp, obp0, obp1) in enumerate(SCENES):
    scene = make_scene(100 + si)
    regs = (lcdc, scx, scy, wx, wy, bgp, obp0, obp1)
    e = Emu(write_rom(f"ppu{si}.gb", ppu_rom(scene, regs)))
    e.step(360)
    w, h, img = e.shot(f"ppu{si}")
    e.quit()
    want = ref_render(scene, regs)
    diff = 0
    first = None
    for y in range(144):
        for x in range(160):
            got = img[(y * 160 + x) * 3]
            if got != SHADE[want[y][x]]:
                diff += 1
                if first is None: first = (x, y)
    check(f"PPU: {name}", diff == 0, f"{diff} wrong pixels, first at {first}" if diff else "pixel-exact")

# =====================================================================================================
# 8. snapshots, VNC, optional game
# =====================================================================================================
e = Emu(alu_path)
e.step(400)
e("savevm a")
e.step(300)
shot_a = e.shot("snap_a")[2]; regs_a = e.regs()
e("loadvm a")
e.step(300)
shot_b = e.shot("snap_b")[2]; regs_b = e.regs()
check("snapshots: loadvm replays the exact same machine state", shot_a == shot_b and regs_a == regs_b)
info = e("info snapshots")
check("snapshots: a Game Boy snapshot lists its size", "a" in info and "KiB" in info, info.splitlines()[-1])
e.quit()

PORT[0] += 1
vp = 5960 + (PORT[0] % 20)
p = subprocess.Popen([BIN, "-rom", idle_rom, "-bios", BIOS, "-vnc", f":{vp - 5900}", "-display", "none", "-S", "-snapshot", "-scale", "3"],
                     stderr=subprocess.DEVNULL)
time.sleep(0.4)
try:
    s = socket.create_connection(("127.0.0.1", vp)); s.settimeout(5)
    s.recv(12); s.sendall(b"RFB 003.008\n"); s.recv(2); s.sendall(b"\x01"); s.recv(4); s.sendall(b"\x01")
    w, h = struct.unpack(">HH", s.recv(4))
    check("VNC: framebuffer is 160x144 times -scale", (w, h) == (480, 432), f"{w}x{h}")
    s.close()
except Exception as ex:
    check("VNC: framebuffer is 160x144 times -scale", False, str(ex))
p.terminate(); p.wait()

if GAME and os.path.exists(GAME):
    e = Emu(GAME, extra=["-sram", f"{TMP}/game.sav"])
    cart = e("info cart")
    e.step(420)
    img = e.shot("game")[2]
    dark = sum(1 for i in range(0, len(img), 3) if img[i] < 0x60)
    e.step(1000)
    img2 = e.shot("game2")[2]
    check(f"game {os.path.basename(GAME)}: boots through the boot ROM and draws", dark > 200 and img != img2, cart.splitlines()[2][:60])
    e.quit()
else:
    print("SKIP game smoke test (pass a .gb path as 4th argument)")

print(f"\n{sum(results)}/{len(results)} Game Boy checks passed")
sys.exit(0 if all(results) else 1)
