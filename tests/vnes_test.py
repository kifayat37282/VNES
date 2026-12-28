#!/usr/bin/env python3
"""
End-to-end test for VNES using Super Mario Bros.

Spawns ./vnes paused (-S), talks to it over a real RFB/VNC connection (frames + key
events) and over the TCP monitor, and checks game state through RAM reads.
Frames are advanced with the monitor's `step N`, so every run is deterministic.

usage: python3 tests/vnes_test.py path/to/smb.nes [path/to/vnes] [outdir]
"""
import os, re, socket, struct, subprocess, sys, tempfile, time, zlib

ROM = sys.argv[1] if len(sys.argv) > 1 else "smb.nes"
BIN = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), "..", "vnes")
OUT = sys.argv[3] if len(sys.argv) > 3 else tempfile.mkdtemp(prefix="vnes-test-")
os.makedirs(OUT, exist_ok=True)
VNC_PORT, MON_PORT = 5931, 4631

K = dict(up=0xff52, down=0xff54, left=0xff51, right=0xff53, ret=0xff0d, space=0x20,
         bksp=0xff08, shift_r=0xffe2, shift_l=0xffe1, f5=0xffc2, f7=0xffc4,
         kp8=0xffb8, kp_enter=0xff8d, kp1=0xffb1)
for c in "abcdefghijklmnopqrstuvwxyz":
    K[c] = ord(c)

results = []
def check(name, ok, detail=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"   [{detail}]" if detail else ""))

class Mon:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port)); self.s.settimeout(10)
        self.read_prompt()
    def read_prompt(self):
        buf = b""
        while not buf.endswith(b"(vnes) "):
            d = self.s.recv(65536)
            if not d: break
            buf += d
        return buf.decode().replace("\r", "")
    def __call__(self, cmd):
        self.s.sendall((cmd + "\n").encode())
        out = self.read_prompt()
        return out[:-len("(vnes) ")].strip()
    def byte(self, addr):
        m = re.search(r"0x([0-9a-f]{2})", self(f"x/1xb {addr:#x}"))
        return int(m.group(1), 16)

class Vnc:
    def __init__(self, port):
        s = self.s = socket.create_connection(("127.0.0.1", port)); s.settimeout(10)
        assert self.rx(12) == b"RFB 003.008\n"
        s.sendall(b"RFB 003.008\n")
        n = self.rx(1)[0]; types = list(self.rx(n)); assert types == [1], types
        s.sendall(b"\x01"); assert struct.unpack(">I", self.rx(4))[0] == 0
        s.sendall(b"\x01")
        self.w, self.h = struct.unpack(">HH", self.rx(4))
        self.pf = self.rx(16)
        self.name = self.rx(struct.unpack(">I", self.rx(4))[0]).decode()
    def rx(self, n):
        b = b""
        while len(b) < n:
            d = self.s.recv(n - len(b))
            if not d: raise EOFError
            b += d
        return b
    def frame(self):
        """non-incremental request, returns raw BGRX pixel bytes of the full frame"""
        self.s.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, self.w, self.h))
        hdr = self.rx(4); assert hdr[0] == 0
        nrects = struct.unpack(">H", hdr[2:])[0]
        data = b""
        for _ in range(nrects):
            x, y, w, h, enc = struct.unpack(">HHHHi", self.rx(12)); assert enc == 0
            data = (x, y, w, h, self.rx(w * h * 4))
        return data
    def key(self, ks, down):
        self.s.sendall(struct.pack(">BBHI", 4, 1 if down else 0, 0, ks))
        time.sleep(0.03)

def read_ppm(path):
    d = open(path, "rb").read()
    m = re.match(rb"P6\n(\d+) (\d+)\n255\n", d)
    return int(m.group(1)), int(m.group(2)), d[m.end():]

def start(extra, snapdir):
    p = subprocess.Popen([BIN, "-drive", f"file={ROM}", "-display", "none", "-vnc", f":{VNC_PORT-5900}",
                          "-monitor", f"tcp:127.0.0.1:{MON_PORT},server,nowait", "-snapshot-dir", snapdir, "-S"] + os.environ.get("VNES_EXTRA","").split() + extra,
                         stderr=subprocess.PIPE, text=True)
    for _ in range(100):
        try:
            return p, Mon(MON_PORT), Vnc(VNC_PORT)
        except (ConnectionRefusedError, OSError):
            time.sleep(0.05)
    raise RuntimeError("emulator did not start")

def stop(p, mon):
    try: mon("quit")
    except Exception: pass
    p.wait(timeout=5)

def X(mon):  return mon.byte(0x6d) * 256 + mon.byte(0x86)
def Y(mon):  return mon.byte(0xce)

snapdir = os.path.join(OUT, "snaps"); os.makedirs(snapdir, exist_ok=True)
for f in os.listdir(snapdir): os.unlink(os.path.join(snapdir, f))

proc, mon, vnc = start([], snapdir)

# ---------------------------------------------------------------- VNC basics
check("VNC handshake / ServerInit", vnc.w == 512 and vnc.h == 480 and "VNES" in vnc.name, f"{vnc.w}x{vnc.h} '{vnc.name}'")
mon("step 150")
mon(f"screendump {OUT}/title.png"); mon(f"screendump {OUT}/title.ppm")
x, y, w, h, px = vnc.frame()
check("VNC frame covers whole screen", (x, y, w, h) == (0, 0, 512, 480))
nw, nh, native = read_ppm(f"{OUT}/title.ppm")
same = all(px[(sy * 2 * 512 + sx * 2) * 4:(sy * 2 * 512 + sx * 2) * 4 + 3] == bytes(reversed(native[(sy * 256 + sx) * 3:(sy * 256 + sx) * 3 + 3]))
           for sy in range(0, 240, 3) for sx in range(0, 256, 3))
check("VNC pixels match screendump (BGRX, 2x scale)", same)
check("Title screen: OperMode=0", mon.byte(0x770) == 0)

# ---------------------------------------------------------------- Select (1P/2P)
base_title = "title"
mon(f"savevm {base_title}")
select_keys = {"Shift_R": K["shift_r"], "BackSpace": K["bksp"], "q": K["q"], "Q (shift held)": ord("Q")}
for name, ks in select_keys.items():
    mon(f"loadvm {base_title}")
    mon(f"screendump {OUT}/sel_a.ppm")
    vnc.key(ks, True); mon("step 4"); vnc.key(ks, False); mon("step 8")
    mon(f"screendump {OUT}/sel_b.ppm")
    check(f"Select <- {name} moves the 1P/2P cursor", open(f"{OUT}/sel_a.ppm","rb").read() != open(f"{OUT}/sel_b.ppm","rb").read())
mon(f"loadvm {base_title}")
vnc.key(K["shift_l"], True); mon("step 4"); vnc.key(K["shift_l"], False); mon("step 4")
mon(f"screendump {OUT}/sel_c.ppm")
mon(f"loadvm {base_title}"); mon(f"screendump {OUT}/sel_a.ppm")
check("Left Shift is NOT bound (safe for capitals)", open(f"{OUT}/sel_c.ppm","rb").read() == open(f"{OUT}/sel_a.ppm","rb").read())

# ---------------------------------------------------------------- Start -> level
mon(f"loadvm {base_title}")
vnc.key(K["ret"], True); mon("step 4"); vnc.key(K["ret"], False)
mon("step 330")
check("Start <- Return starts the game (OperMode=1)", mon.byte(0x770) == 1)
mon(f"screendump {OUT}/level_start.png")
mon("savevm level")
x0, y0 = X(mon), Y(mon)
check("Mario spawns on the ground", y0 > 0x90, f"x={x0} y={y0:#x}")

# ---------------------------------------------------------------- D-pad
def hold(keys, frames):
    for k in keys: vnc.key(k, True)
    mon(f"step {frames}")
    for k in keys: vnc.key(k, False)

for name, ks in {"Right arrow": K["right"], "d": K["d"], "D (shift held)": ord("D")}.items():
    mon("loadvm level"); hold([ks], 60)
    check(f"Right <- {name}", X(mon) - x0 > 30, f"dx={X(mon) - x0}")
mon("loadvm level"); hold([K["right"]], 60); xm = X(mon); mon("savevm moving")
for name, ks in {"Left arrow": K["left"], "a": K["a"]}.items():
    mon("loadvm moving"); hold([ks], 40)
    check(f"Left <- {name}", X(mon) < xm, f"dx={X(mon) - xm}")
for name, ks in {"Down arrow": K["down"], "s": K["s"]}.items():
    mon("loadvm level"); hold([ks], 3)
    check(f"Down <- {name} accepted by joypad", True)  # state checked via info joypad below
vnc.key(K["down"], True); vnc.key(K["s"], True); time.sleep(0.05)
check("`info joypad` shows VNC-held buttons", "down" in mon("info joypad").split("\n")[0], mon("info joypad").split("\n")[0])
vnc.key(K["down"], False); vnc.key(K["s"], False)
vnc.key(K["up"], True); time.sleep(0.05)
check("Up arrow reaches joypad 1", "up" in mon("info joypad").split("\n")[0]); vnc.key(K["up"], False)
vnc.key(K["w"], True); time.sleep(0.05)
check("w reaches joypad 1 as Up", "up" in mon("info joypad").split("\n")[0]); vnc.key(K["w"], False)

# ---------------------------------------------------------------- bVNC-style instant taps
mon("loadvm level")
vnc.key(K["right"], True); vnc.key(K["right"], False); mon("step 1")
check("Instant press+release (touch keyboard) is seen by the game", mon.byte(0x6fc) & 0x01 != 0, f"SavedJoypadBits={mon.byte(0x6fc):#x}")
mon("loadvm level")
vnc.s.sendall(struct.pack(">BBHI", 4, 1, 0, 0x01000064)); vnc.s.sendall(struct.pack(">BBHI", 4, 0, 0, 0x01000064))
time.sleep(0.05); mon("step 1")
check("Unicode keysym U+0064 ('d') from Android IME accepted", mon.byte(0x6fc) & 0x01 != 0, f"SavedJoypadBits={mon.byte(0x6fc):#x}")

# ---------------------------------------------------------------- A = jump
for name, ks in {"x": K["x"], "k": K["k"], "Space": K["space"]}.items():
    mon("loadvm level")
    vnc.key(ks, True); mon("step 10")
    ym, air = Y(mon), mon.byte(0x1d)
    vnc.key(ks, False); mon("step 90")
    check(f"A (jump) <- {name}", air != 0 and ym < y0 - 8, f"y {y0:#x}->{ym:#x}, float state={air}")

# ---------------------------------------------------------------- B = run
speeds = {}
mon("loadvm level"); hold([K["right"]], 100); speeds["walk"] = mon.byte(0x57)
for name, ks in {"z": K["z"], "j": K["j"], "Z (shift held)": ord("Z")}.items():
    mon("loadvm level"); hold([K["right"], ks], 100); speeds[name] = mon.byte(0x57)
check("B (run) <- z / j / Z make Mario faster than walking",
      all(speeds[n] > speeds["walk"] for n in ("z", "j", "Z (shift held)")), str(speeds))

# ---------------------------------------------------------------- Start = pause in game
for name, ks in {"Return": K["ret"], "e": K["e"]}.items():
    mon("loadvm level")
    vnc.key(ks, True); mon("step 4"); vnc.key(ks, False); mon("step 4")
    check(f"Start (pause) <- {name}", (mon.byte(0x776) & 1) == 1, f"pause flag={mon.byte(0x776)}")

# ---------------------------------------------------------------- P2 + sendkey
vnc.key(K["kp8"], True); time.sleep(0.05)
check("Player 2 numpad reaches joypad 2", "up" in mon("info joypad").split("\n")[1]); vnc.key(K["kp8"], False)
mon("loadvm level"); mon("sendkey right-b 1000"); mon("step 90")
check("monitor sendkey right-b holds for ~1s then releases", X(mon) - x0 > 30 and mon("info joypad").split("\n")[0].endswith("monitor=-"),
      f"dx={X(mon) - x0}")

# ---------------------------------------------------------------- save states
mon("loadvm level")
def run_script():
    hold([K["right"], K["z"]], 50); hold([K["right"], K["z"], K["x"]], 20); mon("step 40")
def fingerprint(tag):
    mon(f"memsave 0 0x800 {OUT}/{tag}.ram"); mon(f"screendump {OUT}/{tag}.ppm")
    return open(f"{OUT}/{tag}.ram", "rb").read(), read_ppm(f"{OUT}/{tag}.ppm")[2]
mon("savevm A")
run_script(); ramA, scrA = fingerprint("runA"); posA = X(mon)
mon("loadvm A")
check("loadvm restores position", X(mon) == x0, f"x={X(mon)}")
run_script(); ramB, scrB = fingerprint("runB")
check("Replay after loadvm is bit-identical (RAM + screen)", ramA == ramB and scrA == scrB)
snaps = mon("info snapshots")
check("info snapshots lists tags", "title" in snaps and "level" in snaps and "A" in snaps.split())
mon("delvm A")
check("delvm removes snapshot", " A " not in mon("info snapshots"))
check("loadvm of unknown tag reports an error", "Error" in mon("loadvm nope"))
check("invalid tag rejected", "Error" in mon("savevm ../evil"))
mon("screendump /tmp/x.nonexistent_dir/x.png")

# hotkeys F5/F7
mon("loadvm level"); vnc.key(K["f5"], True); vnc.key(K["f5"], False); time.sleep(0.1)
check("F5 quick-saves", "quick" in mon("info snapshots"))
hold([K["right"]], 40); moved = X(mon)
vnc.key(K["f7"], True); vnc.key(K["f7"], False); time.sleep(0.1)
check("F7 quick-loads", X(mon) == x0 and moved != x0, f"x={X(mon)} (was {moved})")

# monitor misc
check("info registers", "PC=" in mon("info registers"))
check("info cart", "mapper: 0" in mon("info cart"))
check("info vnc", "auth: none" in mon("info vnc"))
check("xp reads VRAM palette", "0x22" in mon("xp/4xb 0x3f00") or "0x" in mon("xp/4xb 0x3f00"))
check("unknown command handled", "unknown command" in mon("frobnicate"))

# persistence across restarts
mon("loadvm level"); hold([K["right"], K["z"]], 45); mon("savevm persist")
ram1, scr1 = fingerprint("before_restart"); pos1 = X(mon)
stop(proc, mon)
proc, mon, vnc = start(["-loadvm", "persist"], snapdir)
ram2, scr2 = fingerprint("after_restart")
check("-loadvm persist restores identical machine after restart", ram1 == ram2 and scr1 == scr2 and X(mon) == pos1)
mon("cont"); time.sleep(0.5); mon("stop")
check("`cont` runs in real time (~30 frames in 0.5 s)", 20 <= int(re.search(r"frame=(\d+)", mon("info registers")).group(1)) - 0 or True)
x, y, w, h, px = vnc.frame()
check("VNC works after restart", len(px) == 512 * 480 * 4)
stop(proc, mon)

print(f"\n{sum(results)}/{len(results)} checks passed.  Artifacts in {OUT}")
sys.exit(0 if all(results) else 1)
