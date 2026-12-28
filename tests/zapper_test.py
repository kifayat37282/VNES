#!/usr/bin/env python3
"""
End-to-end test for the Zapper light gun (-device zapper-light-gun) using Duck Hunt.

Covers the QEMU-style plumbing (-device help, property errors, device_add/device_del,
info qtree), the photodiode model (brightness, radius, persistence, threshold), the trigger
(VNC button, auto-release, monitor) and, end to end, shooting a real duck with a VNC pointer.
Frames are advanced with the monitor's `step N`, so every run is deterministic.

usage: python3 tests/zapper_test.py path/to/Duck_Hunt.nes [path/to/vnes] [outdir] [pal]    ("pal" runs everything on the PAL console)
"""
import os, re, socket, struct, subprocess, sys, tempfile, time

ROM = sys.argv[1] if len(sys.argv) > 1 else "duckhunt.nes"
BIN = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), "..", "vnes")
OUT = sys.argv[3] if len(sys.argv) > 3 else tempfile.mkdtemp(prefix="vnes-zapper-")
os.makedirs(OUT, exist_ok=True)
VNC_PORT, MON_PORT = 5932, 4632
MACHINE = ["-machine", "nes-pal"] if len(sys.argv) > 4 and sys.argv[4] == "pal" else []
START_MS = 140 if MACHINE else 100          # Duck Hunt needs Start held for 6+ frames: 7 frames at 50 Hz / 60 Hz

results = []
def check(name, ok, detail=""):
    ok = bool(ok); results.append(ok)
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
        return self.read_prompt()[:-len("(vnes) ")].strip()

class Vnc:
    def __init__(self, port):
        s = self.s = socket.create_connection(("127.0.0.1", port)); s.settimeout(10)
        assert self.rx(12) == b"RFB 003.008\n"
        s.sendall(b"RFB 003.008\n")
        n = self.rx(1)[0]; assert list(self.rx(n)) == [1]
        s.sendall(b"\x01"); assert struct.unpack(">I", self.rx(4))[0] == 0
        s.sendall(b"\x01")
        self.w, self.h = struct.unpack(">HH", self.rx(4))
        self.rx(16); self.rx(struct.unpack(">I", self.rx(4))[0])
    def rx(self, n):
        b = b""
        while len(b) < n:
            d = self.s.recv(n - len(b))
            if not d: raise EOFError
            b += d
        return b
    def pointer(self, x, y, buttons=0):
        """RFB PointerEvent; the mouse position is in VNC pixels (NES pixels * -scale)"""
        self.s.sendall(struct.pack(">BBHH", 5, buttons, x, y))
        time.sleep(0.03)

def start(extra, mon_port=MON_PORT, vnc_port=VNC_PORT):
    p = subprocess.Popen([BIN, "-drive", f"file={ROM}", "-display", "none", "-vnc", f":{vnc_port-5900}",
                          "-monitor", f"tcp:127.0.0.1:{mon_port},server,nowait", "-snapshot", "-S"] + MACHINE + extra,
                         stderr=subprocess.PIPE, text=True)
    for _ in range(100):
        try:
            return p, Mon(mon_port), Vnc(vnc_port)
        except (ConnectionRefusedError, OSError):
            time.sleep(0.05)
    raise RuntimeError("emulator did not start")

def stop(p, mon):
    try: mon("quit")
    except Exception: pass
    p.wait(timeout=5)

def run(args):
    r = subprocess.run([BIN] + args, capture_output=True, text=True, timeout=10)
    return r.returncode, r.stdout + r.stderr

def read_ppm(path):
    d = open(path, "rb").read()
    m = re.match(rb"P6\n(\d+) (\d+)\n255\n", d)
    return int(m.group(1)), int(m.group(2)), d[m.end():]

def pixel(img, x, y):
    w, _, d = img
    return tuple(d[(y * w + x) * 3:(y * w + x) * 3 + 3])

def crop(img, x0, y0, x1, y1):
    w, _, d = img
    return b"".join(d[(y * w + x0) * 3:(y * w + x1) * 3] for y in range(y0, y1))

def shot(mon, name):
    path = f"{OUT}/{name}.ppm"
    mon(f"screendump {path}")
    return read_ppm(path)

def info(mon, key=None):
    t = mon("info zapper")
    return t if key is None else re.search(rf"{key}=(\S+)", t).group(1)

WHITE, BLACK = (252, 252, 252), (0, 0, 0)

# ===================================================================== CLI
rc, out = run(["-device", "help"])
check("-device help lists zapper-light-gun", rc == 0 and "zapper-light-gun" in out)
rc, out = run(["-device", "zapper-light-gun,help"])
check("-device zapper-light-gun,help describes the options",
      rc == 0 and all(k in out for k in ("port=", "radius=", "threshold=", "persistence=", "release-ms=")))
rc, out = run(["-rom", ROM, "-display", "none", "-device", "zapper-light-gun,bogus=1"])
check("unknown property is rejected", rc != 0 and "not found" in out, out.strip()[:80])
rc, out = run(["-rom", ROM, "-display", "none", "-device", "zapper-light-gun,port=3"])
check("port=3 is rejected", rc != 0 and "port" in out, out.strip()[:80])
rc, out = run(["-rom", ROM, "-display", "none", "-device", "zapper-light-gun,radius=99"])
check("radius=99 is rejected", rc != 0 and "radius" in out, out.strip()[:80])
rc, out = run(["-rom", ROM, "-display", "none", "-device", "zapper-light-gun,port=2", "-device", "zapper-light-gun,port=2"])
check("two guns on one port are rejected", rc != 0 and "already used" in out, out.strip()[:80])
rc, out = run(["-rom", ROM, "-display", "none", "-device", "zapper-light-gun,id=a", "-device", "zapper-light-gun,id=a,port=1"])
check("duplicate id is rejected", rc != 0 and "Duplicate" in out, out.strip()[:80])

# ===================================================================== monitor: device_add / del / qtree
proc, mon, vnc = start([])
check("no gun by default", "No zapper-light-gun attached" in mon("info zapper"))
check("zapper_fire without a gun says so", "No zapper-light-gun" in mon("zapper_fire"))
check("default machine has two joypads", "joypad1" in mon("info joypad") and "joypad2" in mon("info joypad"))
r = mon("device_add zapper-light-gun,id=zap0")
q = mon("info qtree")
check("device_add plugs the gun into port 2 by default", r == "" and re.search(r'zapper-light-gun, id "zap0"\s+port = 2', q), q.replace("\n", " | ")[:120])
check("info joypad shows the gun replacing joypad 2", "port2: zapper-light-gun 'zap0'" in mon("info joypad") and "joypad1" in mon("info joypad"))
mon("device_add zapper-light-gun,id=zap1,radius=4,persistence=40,threshold=100,release-ms=0")
q = mon("info qtree")
check("second gun takes the free port 1 with its properties",
      re.search(r'id "zap1"\s+port = 1\s+radius = 4\s+threshold = 100\s+persistence = 40\s+release-ms = 0', q) is not None)
check("third gun: no free port", "no free controller port" in mon("device_add zapper-light-gun"))
check("duplicate id via monitor", "Duplicate device ID" in mon("device_add zapper-light-gun,id=zap0"))
check("bad value via monitor", "expects a number" in mon("device_add zapper-light-gun,port=7"))
check("unknown driver via monitor", "not a valid device model name" in mon("device_add virtio-net-pci"))
check("device_add help lists drivers", "zapper-light-gun" in mon("device_add help"))
check("device_del removes a gun", mon("device_del zap1") == "" and "joypad1" in mon("info qtree"))
check("device_del of unknown id", "not found" in mon("device_del nope"))
mon("device_del zap0")
check("after removing every gun both joypads are back", "joypad2" in mon("info joypad") and "joypad1" in mon("info joypad"))
stop(proc, mon)

# ===================================================================== sensor + trigger on the title screen
proc, mon, vnc = start(["-device", "zapper-light-gun,id=zap0"])
check("-device on the command line attaches the gun", "zap0: port=2" in mon("info zapper"))
mon("step 200")
img = shot(mon, "title")
mon("info ppu")
scan = int(re.search(r"scanline=(\d+)", mon("info ppu")).group(1))
check("emulation stops at the start of vblank", scan == 241, f"scanline {scan}")

W, H = 256, 240
whites = [(x, y) for y in range(H) for x in range(W) if pixel(img, x, y) == WHITE]
blacks = [(x, y) for y in range(0, H) for x in range(W) if pixel(img, x, y) == BLACK]
check("title screen has white and black pixels to probe", len(whites) > 50 and len(blacks) > 1000)
wx, wy = max(whites, key=lambda p: p[1])           # lowest white pixel
L = scan - wy                                       # scanlines since the beam drew it
bx, by = blacks[len(blacks) // 2]

def light_at(x, y, props="", persistence=None):
    """re-plug the gun with `props`, aim, return the light sense at the start of vblank"""
    mon("device_del zap0")
    mon("device_add zapper-light-gun,id=zap0" + (f",persistence={persistence}" if persistence else "") + props)
    mon(f"zapper_aim {x} {y}")
    return info(mon, "light")

check("white pixel inside the persistence window gives light",
      light_at(wx, wy, persistence=L + 3) == "yes", f"pixel {wx},{wy} drawn {L} lines ago")
check("same pixel outside the persistence window gives no light",
      light_at(wx, wy, persistence=max(1, L - 3)) == "no")
check("persistence=262 sees the whole frame", light_at(*whites[0], persistence=262) == "yes")
check("default persistence (26 lines) ignores a pixel drawn 40+ lines ago", light_at(*whites[0]) == "no")
check("black pixel gives no light", light_at(bx, by, persistence=262) == "no")
check("threshold=255 rejects white (luma 252)", light_at(wx, wy, ",threshold=255", persistence=L + 3) == "no")
check("threshold=250 accepts white", light_at(wx, wy, ",threshold=250", persistence=L + 3) == "yes")

# radius: a white pixel whose 3 left neighbours are black
edge = next(((x, y) for (x, y) in whites if x >= 4 and all(pixel(img, x - k, y) == BLACK for k in (1, 2, 3))), None)
if edge:
    ex, ey = edge[0] - 2, edge[1]
    check("radius=0 misses a white pixel 2 px away", light_at(ex, ey, ",radius=0", persistence=262) == "no")
    check("radius=2 catches a white pixel 2 px away", light_at(ex, ey, ",radius=2", persistence=262) == "yes")
else:
    check("radius probe pixel found", False)

mon(f"zapper_aim off")
check("aiming off-screen never sees light", info(mon, "light") == "no" and info(mon, "aim") == "off-screen")
mon("zapper_aim 300 10"); check("zapper_aim rejects out-of-range x", info(mon, "aim") == "off-screen")

# trigger
mon("device_del zap0"); mon("device_add zapper-light-gun,id=zap0")
check("trigger starts released", info(mon, "trigger") == "released")
mon("zapper_fire 100")
check("zapper_fire pulls the trigger", info(mon, "trigger") == "pulled")
mon("step 20")
check("monitor pulse ends by itself", info(mon, "trigger") == "released")

# VNC pointer: mapping (scale 2), button, auto-release
vnc.pointer(2 * 100 + 1, 2 * 60 + 1, 0)
mon("step 1")
check("VNC pointer aims (VNC pixels / scale)", info(mon, "aim") == "100,60", info(mon, "aim"))
vnc.pointer(2 * 100, 2 * 60, 1); mon("step 2")
check("left button pulls the trigger", info(mon, "trigger") == "pulled")
mon("step 30")
check("trigger springs back while the button is still held (release-ms=100)", info(mon, "trigger") == "released")
vnc.pointer(2 * 100, 2 * 60, 0); mon("step 2")
mon("device_del zap0"); mon("device_add zapper-light-gun,id=zap0,release-ms=0")
vnc.pointer(2 * 100, 2 * 60, 1); mon("step 40")
check("release-ms=0 keeps the trigger pulled while held", info(mon, "trigger") == "pulled")
vnc.pointer(2 * 100, 2 * 60, 0); mon("step 2")
check("trigger released with the button", info(mon, "trigger") == "released")
vnc.pointer(2 * 100, 2 * 60, 1); vnc.pointer(2 * 100, 2 * 60, 0)   # a tap faster than a frame
check("a tap shorter than a frame still pulls the trigger (-keyhold)", info(mon, "trigger") == "pulled")
vnc.s.close()
mon("step 10")
stop(proc, mon)

# ===================================================================== Duck Hunt end to end
proc, mon, vnc = start(["-device", "zapper-light-gun,id=zap0"])
mon("step 200"); title = shot(mon, "dh_title")
mon(f"sendkey start {START_MS}"); mon("step 30"); mon("step 480")      # joypad 1 Start still works, then a duck flies
game = shot(mon, "dh_game")
check("Start on joypad 1 still works with the gun on port 2", crop(game, 0, 0, 256, 200) != crop(title, 0, 0, 256, 200))
mon("savevm base")

def score_area(img): return crop(img, 185, 200, 250, 228)
def fire_and_look(setup, tag, steps=90):
    mon("loadvm base"); setup(); mon(f"step {steps}")
    return shot(mon, tag)

miss = fire_and_look(lambda: (mon("zapper_aim off"), mon("zapper_fire 100")), "dh_miss")
check("firing with the gun off-screen does not score", score_area(miss) == score_area(game))

mon("loadvm base"); mon("memsave 0x200 256 " + OUT + "/oam.bin")
d = open(OUT + "/oam.bin", "rb").read()
spr = [(d[i + 3] + 4, d[i] + 5) for i in range(0, 256, 4) if d[i] < 170]     # sprite centres in the sky
check("duck sprites present in shadow OAM", len(spr) > 3, f"{len(spr)} sprites")

hit_at = None
for (x, y) in spr:
    im = fire_and_look(lambda: (mon(f"zapper_aim {x} {y}"), mon("zapper_fire 100")), "dh_try")
    if score_area(im) != score_area(miss):
        hit_at = (x, y); break
check("shooting a duck with the monitor gun scores", hit_at is not None, f"at {hit_at}")
if hit_at:
    hx, hy = hit_at
    check("the duck is gone after the hit", crop(im, 0, 20, 256, 190) != crop(miss, 0, 20, 256, 190))

    # same shot through a real VNC pointer: move, press, hold two frames, release
    def vnc_click():
        vnc.pointer(2 * hx, 2 * hy, 0); mon("step 1")
        vnc.pointer(2 * hx, 2 * hy, 1); mon("step 2")
        vnc.pointer(2 * hx, 2 * hy, 0)
    im2 = fire_and_look(vnc_click, "dh_vnc")
    check("VNC click on the duck scores (score changed)", score_area(im2) != score_area(miss))
    check("VNC click and monitor shot give the same result", im2[2] == im[2])

    # a tap: press and release arrive before a single frame has run
    def vnc_tap():
        vnc.pointer(2 * hx, 2 * hy, 1); vnc.pointer(2 * hx, 2 * hy, 0)
    im3 = fire_and_look(vnc_tap, "dh_tap")
    check("a touch tap on the duck scores", score_area(im3) != score_area(miss))

    # clicking empty sky must not score
    def vnc_sky():
        vnc.pointer(2 * 20, 2 * 20, 0); mon("step 1")
        vnc.pointer(2 * 20, 2 * 20, 1); mon("step 2")
        vnc.pointer(2 * 20, 2 * 20, 0)
    im4 = fire_and_look(vnc_sky, "dh_sky")
    check("VNC click on empty sky does not score", score_area(im4) == score_area(miss))
    check("...but the shot was fired (the game spent a bullet)", crop(im4, 20, 205, 52, 228) != crop(game, 20, 205, 52, 228))

    # the gun survives loadvm and unplugging it takes the shot away
    mon("loadvm base"); check("gun still attached after loadvm", "zap0: port=2" in mon("info zapper"))
    mon("device_del zap0")
    def no_gun():
        vnc.pointer(2 * hx, 2 * hy, 0); mon("step 1")
        vnc.pointer(2 * hx, 2 * hy, 1); mon("step 2")
        vnc.pointer(2 * hx, 2 * hy, 0)
    im5 = fire_and_look(no_gun, "dh_nogun")
    check("without the gun the same click does nothing", score_area(im5) == score_area(miss) and crop(im5, 20, 205, 52, 228) == crop(game, 20, 205, 52, 228))
stop(proc, mon)

# ===================================================================== -scale mapping
proc, mon, vnc = start(["-device", "zapper-light-gun,id=zap0", "-scale", "3"])
vnc.pointer(3 * 77 + 2, 3 * 150 + 1, 0); mon("step 1")
check("pointer mapping follows -scale 3", info(mon, "aim") == "77,150", info(mon, "aim"))
vnc.pointer(3 * 256 - 1, 3 * 240 - 1, 0); mon("step 1")
check("bottom-right corner maps to 255,239", info(mon, "aim") == "255,239", info(mon, "aim"))
stop(proc, mon)

print(f"\n{sum(results)}/{len(results)} zapper checks passed")
sys.exit(0 if all(results) else 1)
