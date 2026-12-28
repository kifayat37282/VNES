#!/usr/bin/env python3
"""Battery SRAM + save-state test with Zelda II (MMC1, 8 KiB battery RAM, 128K PRG / 128K CHR).
Registers a file name in the game, checks the 8 KiB .sav file, restarts, and checks savevm/loadvm with SRAM.
usage: python3 tests/zelda2_sram_test.py path/to/zelda2.nes path/to/vnes"""
import os, socket, subprocess, sys, tempfile, time
ROM, BIN = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
T = tempfile.mkdtemp(prefix="vnes-z2-"); results = []
rom = f"{T}/zelda2.nes"; sav = f"{T}/zelda2.sav"
open(rom, "wb").write(open(ROM, "rb").read())
def check(n, ok, d=""): results.append(ok); print(("PASS " if ok else "FAIL ") + n + (f"   [{d}]" if d else ""))

class Game:
    def __init__(self, port, extra=()):
        self.p = subprocess.Popen([BIN, "-rom", rom, "-display", "none", "-vnc", "none", "-S", "-snapshot-dir", f"{T}/snaps",
                                   "-monitor", f"tcp:127.0.0.1:{port},server,nowait"] + list(extra), stderr=subprocess.PIPE, text=True)
        for _ in range(100):
            try: self.s = socket.create_connection(("127.0.0.1", port)); break
            except OSError: time.sleep(0.05)
        self.s.settimeout(60); self.rd()
    def rd(self):
        b = b""
        while not b.endswith(b"(vnes) "):
            d = self.s.recv(65536)
            if not d: break
            b += d
        return b.decode().replace("\r", "")
    def __call__(self, c): self.s.sendall((c + "\n").encode()); return self.rd()
    def press(self, k, wait=20, hold=100): self(f"sendkey {k} {hold}"); self(f"step {wait}")
    def sram(self, name): self(f"memsave 0x6000 0x2000 {T}/{name}"); return open(f"{T}/{name}", "rb").read()
    def shot(self, name): self(f"screendump {T}/{name}.ppm"); d = open(f"{T}/{name}.ppm", "rb").read()[15:]; return d
    def name_area(self, name):  # rows 56..82, columns 50..215 of the SELECT screen (names, levels)
        d = self.shot(name); return b"".join(d[(y * 256 + 50) * 3:(y * 256 + 216) * 3] for y in range(56, 82))
    def quit(self): self("quit"); self.p.wait(10)
    def to_select(self): self("step 300"); self.press("start", 150, 150)

# 1) first boot: no .sav -> game formats its SRAM; register the name "A" (Select x3 moves the pointer to END)
g = Game(4930); check("cartridge: MMC1, battery, SRAM 8 KiB", "mapper: 1" in g("info cart") and "battery: yes" in g("info cart") and "8 KiB" in g("info sram"))
g.to_select(); empty = g.name_area("empty"); g.press("start", 60, 150); g.press("a", 20)
for _ in range(3): g.press("select", 20)
g.press("start", 150, 150); g("step 60")
named = g.name_area("named")
check("game registers file 'A' (SELECT screen changes)", named != empty)
ram1 = g.sram("ram1"); g("sramsave")
check("sramsave writes exactly 8192 bytes", os.path.exists(sav) and os.path.getsize(sav) == 8192, f"{os.path.getsize(sav) if os.path.exists(sav) else 'missing'}")
check(".sav equals cartridge RAM $6000-$7FFF", open(sav, "rb").read() == ram1 and any(ram1))
check("game wrote a header/data into SRAM", sum(1 for b in ram1 if b) > 8, f"{sum(1 for b in ram1 if b)} non-zero bytes")
g("savevm filesel"); g.quit()

# 2) restart: the save file is loaded and the game shows the registered name without any input
g = Game(4931); g.to_select()
check("restart: SELECT screen shows the saved file", g.name_area("again") == named)
check("restart: SRAM contents identical", g.sram("ram2") == ram1)

# 3) save states carry SRAM; loadvm also keeps the .sav in step
g("loadvm filesel"); check("loadvm of a state taken in an earlier run", g.sram("ram3") == ram1 and g.name_area("l1") == named)
g("poke 0x6100 0xee"); check("poke changes SRAM", g.sram("ram4")[0x100] == 0xee)
g("sramsave"); check(".sav follows the change", open(sav, "rb").read()[0x100] == 0xee)
g("loadvm filesel"); check("loadvm restores SRAM", g.sram("ram5") == ram1 and g.name_area("l2") == named)
g("sramsave"); check("sramsave after loadvm restores the .sav", open(sav, "rb").read() == ram1)
g("savevm mid"); g("poke 0x6200 0x11"); g("loadvm mid"); check("savevm/loadvm round-trip keeps SRAM", g.sram("ram6") == ram1)
# 4) automatic flush (every ~2 s while the emulator runs) and flush on exit
g("poke 0x6300 0x77"); g("cont"); time.sleep(3.2); g("stop")
check("autosave: changed SRAM is flushed within ~2 s", open(sav, "rb").read()[0x300] == 0x77)
g("poke 0x6301 0x99"); g.quit()
check("SRAM is flushed on exit", open(sav, "rb").read()[0x301] == 0x99)
# 5) a reset keeps the battery RAM
g = Game(4932); g("poke 0x6400 0x5a"); g("system_reset"); check("system_reset keeps SRAM", g.sram("ram7")[0x400] == 0x5a); g.quit()
print(f"\n{sum(results)}/{len(results)} checks passed.  Artifacts in {T}")
sys.exit(0 if all(results) else 1)
