#!/usr/bin/env python3
"""Tests for audio (WAV + PulseAudio via a fake libpulse-simple), -machine/-rom options and battery SRAM.
usage: python3 tests/audio_sram_test.py path/to/smb.nes path/to/vnes"""
import math, os, socket, struct, subprocess, sys, tempfile, time, wave
ROM = sys.argv[1]; BIN = sys.argv[2]
HERE = os.path.dirname(os.path.abspath(__file__)); T = tempfile.mkdtemp(prefix="vnes-audio-")
ok_all = []
def check(n, ok, d=""):
    ok_all.append(ok); print(("PASS " if ok else "FAIL ") + n + (f"   [{d}]" if d else ""))

def mkrom(writes, path, battery=False, prog=None):
    code = bytearray([0x78])
    if prog is None:
        for a, v in writes: code += bytes([0xA9, v, 0x8D, a & 255, a >> 8])
    else: code += prog
    loop = 0x8000 + len(code); code += bytes([0x4C, loop & 255, loop >> 8])
    prg = bytearray(16384); prg[:len(code)] = code
    prg[0x3FFA:0x4000] = struct.pack("<HHH", 0x8000, 0x8000, 0x8000)
    open(path, "wb").write(b"NES\x1a" + bytes([1, 1, 2 if battery else 0, 0]) + bytes(8) + bytes(prg) + bytes(8192))

def goertzel(x, f, sr=44100):
    w = 2 * math.pi * f / sr; c = 2 * math.cos(w); s1 = s2 = 0.0
    for v in x: s1, s2 = v + c * s1 - s2, s1
    return (s1 * s1 + s2 * s2 - c * s1 * s2) / len(x) ** 2

def samples(path):
    w = wave.open(path); return w.getframerate(), w.getnchannels(), list(struct.unpack("<%dh" % w.getnframes(), w.readframes(w.getnframes())))

class Mon:
    def __init__(self, port):
        for _ in range(100):
            try: self.s = socket.create_connection(("127.0.0.1", port)); break
            except OSError: time.sleep(0.05)
        self.s.settimeout(30); self.rd()
    def rd(self):
        b = b""
        while not b.endswith(b"(vnes) "):
            d = self.s.recv(65536)
            if not d: break
            b += d
        return b.decode().replace("\r", "")
    def __call__(self, c): self.s.sendall((c + "\n").encode()); return self.rd()

def spawn(args, port, env=None):
    return subprocess.Popen([BIN, "-display", "none", "-vnc", "none", "-monitor", f"tcp:127.0.0.1:{port},server,nowait", "-snapshot"] + args,
                            stderr=subprocess.PIPE, text=True, env=env)

def run(cmd, **kw): return subprocess.run([BIN] + cmd, capture_output=True, text=True, timeout=20, **kw)

# ---- options
r = run(["-machine", "help"])
check("-machine help lists nes-ntsc only", "nes-ntsc" in r.stdout and "famicom" not in r.stdout.lower(), r.stdout.split("\n")[1][:40])
tone = f"{T}/tone.nes"; mkrom([(0x4015, 1), (0x4000, 0xBF), (0x4002, 0xFD), (0x4003, 0x08), (0x4017, 0xC0)], tone)
p = spawn(["-rom", tone, "-S"], 4801); m = Mon(4801)
check("-rom loads the cartridge", tone in m("info cart")); m("quit"); p.wait(5)
r = run(["-rom", tone, "-machine", "nes-ntsc,audiodev=nope", "-S", "-monitor", "none", "-vnc", "none"])
check("unknown audiodev id is rejected", r.returncode != 0 and "audiodev 'nope' not found" in r.stderr)
r = run(["-audiodev", "alsa,id=a"]); check("unsupported audio driver rejected", r.returncode != 0 and "not supported" in r.stderr)
r = run(["-machine", "famicom", "-rom", tone]); check("famicom is no longer accepted", r.returncode != 0 and "unsupported machine" in r.stderr)

# ---- WAV backend: pitch + length
def wav_run(rom, frames, name, port, extra=()):
    out = f"{T}/{name}.wav"
    p = spawn(["-rom", rom, "-S", "-audiodev", f"wav,id=snd0,path={out}", "-machine", "nes-ntsc,audiodev=snd0"] + list(extra), port)
    m = Mon(port); m(f"step {frames}"); info = m("info audio"); m("quit"); p.wait(5); return samples(out), info
(sr, ch, x), info = wav_run(tone, 90, "tone", 4802)
check("WAV is 44100 Hz mono", (sr, ch) == (44100, 1))
exp = 90 * 44100 / 60.0988
check("WAV length matches emulated time", abs(len(x) - exp) < 0.01 * exp, f"{len(x)} vs {exp:.0f}")
seg = x[22050:44100]
pw = {f: goertzel(seg, f) for f in (440.4, 300, 600, 880)}
check("Pulse channel plays 440 Hz", pw[440.4] > 50 * max(pw[300], pw[600], pw[880]) and pw[440.4] > 1e5, f"{pw[440.4]:.3g}")
tri = f"{T}/tri.nes"; mkrom([(0x4015, 4), (0x4008, 0xC0), (0x400A, 0x7F), (0x400B, 0x08)], tri)
(_, _, x2), _ = wav_run(tri, 90, "tri", 4803); seg = x2[22050:44100]
check("Triangle channel plays ~437 Hz", goertzel(seg, 437) > 50 * goertzel(seg, 600) and goertzel(seg, 437) > 1e5)
noi = f"{T}/noi.nes"; mkrom([(0x4015, 8), (0x400C, 0x3F), (0x400E, 0x04), (0x400F, 0x08)], noi)
(_, _, x3), _ = wav_run(noi, 60, "noi", 4804); seg = x3[22050:44100]
check("Noise channel is non-silent and broadband", (sum(v * v for v in seg) / len(seg)) ** .5 > 300 and goertzel(seg, 440) < 1e6)
sil = f"{T}/sil.nes"; mkrom([(0x4015, 0), (0x4000, 0xBF), (0x4002, 0xFD), (0x4003, 0x08)], sil)
(_, _, x4), _ = wav_run(sil, 60, "sil", 4805); check("Disabled channels are silent", max(abs(v) for v in x4[8000:]) < 5)
check("info audio reports the backend", "wav" in info and "samples produced" in info)
# Super Mario Bros music
out = f"{T}/smb.wav"
p = spawn(["-rom", ROM, "-S", "-audiodev", f"wav,id=snd0,path={out}", "-machine", "nes-ntsc,audiodev=snd0"], 4806); m = Mon(4806)
m("step 150"); m("sendkey start 100"); m("step 700"); m("quit"); p.wait(5)
_, _, xs = samples(out); tail = xs[-5 * 44100:]
check("SMB: silent on the title screen, music after Start", (sum(v * v for v in tail) / len(tail)) ** .5 > 300 and max(abs(v) for v in xs[2 * 44100:4 * 44100]) < 50)

# ---- PulseAudio (fake libpulse-simple)
lib = f"{T}/lib"; os.makedirs(lib)
subprocess.check_call(["gcc", "-shared", "-fPIC", "-o", f"{lib}/libpulse-simple.so.0", os.path.join(HERE, "fake_pulse.c")])
env = dict(os.environ, LD_LIBRARY_PATH=lib, VNES_FAKE_PA_LOG=f"{T}/pa.log", VNES_FAKE_PA_PCM=f"{T}/pa.pcm")
p = spawn(["-rom", tone, "-audiodev", "pa,id=snd0,server=127.0.0.1", "-machine", "nes-ntsc,audiodev=snd0"], 4807, env)
time.sleep(2.5); m = Mon(4807); info = m("info audio"); p.terminate(); rc = p.wait(5)
log = open(f"{T}/pa.log").read(); pcm = open(f"{T}/pa.pcm", "rb").read()
check("PA: connects to server=127.0.0.1 as S16LE mono 44.1 kHz playback", "server=127.0.0.1" in log and "format=3 rate=44100 channels=1" in log and "dir=1" in log, log.strip())
check("PA: receives ~real-time PCM", 1.5 * 88200 < len(pcm) < 3.5 * 88200, f"{len(pcm)} bytes")
xs = list(struct.unpack("<%dh" % (len(pcm) // 2), pcm)); seg = xs[44100:66150]
check("PA: stream carries the 440 Hz tone", goertzel(seg, 440.4) > 50 * goertzel(seg, 600) and goertzel(seg, 440.4) > 1e5)
check("PA: clean shutdown on SIGTERM", rc == 0 and "pa" in info, f"rc={rc}")
env["VNES_FAKE_PA_FAIL"] = "1"
r = subprocess.run([BIN, "-rom", tone, "-display", "none", "-vnc", "none", "-monitor", "none", "-audiodev", "pa,id=snd0,server=127.0.0.1",
                    "-machine", "nes-ntsc,audiodev=snd0"], capture_output=True, text=True, env=env, timeout=20)
check("PA: connection failure gives a helpful error", r.returncode != 0 and "cannot connect to PulseAudio server '127.0.0.1'" in r.stderr, r.stderr.strip()[:90])

# ---- battery SRAM
bat = f"{T}/bat.nes"
mkrom(None, bat, battery=True, prog=bytes([0xAD, 0x00, 0x60, 0x18, 0x69, 0x01, 0x8D, 0x00, 0x60]))
def val(m): return int(m("x/1xb 0x6000").split("0x")[1][:2], 16)
for n in (1, 2, 3):
    p = spawn(["-rom", bat, "-S"], 4810); m = Mon(4810); m("step 3"); v = val(m); m("quit"); p.wait(5)
    check(f"Battery RAM persists across runs (run {n} -> {v})", v == n)
sav = f"{T}/bat.sav"
check("<rom>.sav is written next to the ROM", os.path.exists(sav) and os.path.getsize(sav) == 8192 and open(sav, "rb").read()[0] == 3)
p = spawn(["-rom", bat, "-S"], 4811); m = Mon(4811); m("step 3"); m("system_reset"); m("step 1"); ok = val(m) >= 3
info = m("info sram"); m("quit"); p.wait(5)
check("system_reset keeps battery RAM; info sram works", ok and "bat.sav" in info, info.strip()[:60])
p = spawn(["-rom", bat, "-S"], 4812); m = Mon(4812); m("step 3"); m("poke 0x6001 0x5a"); m("sramsave"); time.sleep(0.2)
check("sramsave writes immediately", open(sav, "rb").read()[1] == 0x5a); p.kill(); p.wait()
p = spawn(["-rom", tone, "-S"], 4813); m = Mon(4813); m("step 2"); m("quit"); p.wait(5)
check("Cartridges without a battery get no .sav", not os.path.exists(f"{T}/tone.sav"))
p = spawn(["-rom", tone, "-S", "-sram", f"{T}/forced.sav"], 4814); m = Mon(4814); m("poke 0x6000 0x42"); m("quit"); p.wait(5)
check("-sram file forces SRAM saving", os.path.exists(f"{T}/forced.sav") and open(f"{T}/forced.sav", "rb").read()[0] == 0x42)

print(f"\n{sum(ok_all)}/{len(ok_all)} checks passed")
sys.exit(0 if all(ok_all) else 1)
