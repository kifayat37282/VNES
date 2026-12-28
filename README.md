<p align="center">
  <img src="logo.svg" alt="VNES logo" width="480">
</p>

<h1 align="center">🎮 VNES</h1>

<p align="center">
  <b>NES, Game Boy and Game Boy Advance emulator you play over VNC</b><br>
  🕹️ QEMU-style options · 🖥️ QEMU-style monitor · 📄 One C file
</p>

## ✨ Features

- 🌐 Built-in VNC server, so it runs headless
- 👾 NES (NTSC and PAL) with 43 mappers, including MMC3 and MMC5
- 🟩 Game Boy (DMG),Color and Game Boy Advance (both need a BIOS file)
- 💾 Monitor with `savevm`, `loadvm`, `screendump`, memory inspection and device hotplug
- 🎵 Sound through PulseAudio or WAV recording
- 🔋 Battery saves and 🔫 NES Zapper light gun
- ⌨️ NESPC support: keyboard, mouse, MIDI and SD card (experimental)

## 🔨 Build

```sh
make
# or: cc -O2 -o vnes vnes.c -pthread -ldl
```

## 🚀 Quick start

```sh
./vnes -drive file=game.nes -vnc :1 -monitor stdio
```

Then connect a VNC viewer to `localhost:5901`.

```sh
./vnes -rom game.gb  -bios dmg_boot.bin -vnc :1   # Game Boy (256-byte boot ROM)
./vnes -rom game.gba -bios gba_bios.bin -vnc :1   # Game Boy Advance (16 KiB BIOS)
```

No ROMs or BIOS files are included. The VNC server has no password, so tunnel it over SSH for remote use.

## 🎯 Controls

| Button | Keys |
|---|---|
| D-pad | Arrows or W A S D |
| A | X, K or Space |
| B | Z or J |
| Start | Enter or E |
| Select | Right Shift, Backspace or Q |

F5 quick-saves, F7 quick-loads and F8 pauses.

## ⚙️ Common options

| Option | Meaning |
|---|---|
| `-vnc [host]:N` | VNC on port 5900+N |
| `-monitor stdio` | Interactive monitor |
| `-scale N` | Picture scale, 1 to 6 |
| `-machine help` | List console models |
| `-sram file` | Battery save file |
| `-snapshot` | Discard snapshots on exit |
| `-device help` | List devices |

## 🔊 Sound

```sh
./vnes -rom game.nes -vnc :1 \
  -audiodev pa,id=snd0,server=127.0.0.1 \
  -machine nes-ntsc,audiodev=snd0
```

To record instead, use `-audiodev wav,id=snd0,path=out.wav`.

## 🖱️ NESPC (experimental)

VNES emulates the NESPC cartridge (mapper 773). Build the ROM from the NESPC source (needs cc65):

```sh
make -C NESPC-main/desk nes      # makes desk/build/desk.nes
```

```sh
mkdir -p sdcard
./vnes -drive file=desk.nes \
  -nodefaults \
  -drive if=none,id=sd0,file=fat:rw:sdcard \
  -device sd-card,drive=sd0 \
  -device usb-kbd -device usb-mouse -device usb-midi \
  -vnc :1 -monitor stdio
```

- The SD card is a folder on your computer. NESPC can change and delete files in it.
- For a MIDI keyboard, use `-device usb-midi,file=/dev/snd/midiC1D0`.
- The Windows key opens Start and Alt+F4 closes a program.

**Status:** the devices pass a test program, but the real NESPC desktop has not been verified. Launching ROMs from the desktop, raw SD images and save states are not supported.

## 🧪 Tests

```sh
python3 tests/mapper_test.py ./vnes   # NES mappers, no ROM needed
python3 tests/nespc_test.py ./vnes    # NESPC devices
make test ROM=game.nes                # end-to-end checks
```

## 🚧 Limitations

- Raw VNC encoding only
- No Dendy, Famicom Disk System or Game Boy Color
- Some NES unofficial opcodes and expansion sound chips are missing

---

<sub>VNES is an project, not affiliated with or endorsed by Nintendo. Nintendo, NES and Game Boy are trademarks of Nintendo.</sub>
