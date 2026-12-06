# flasma

A VGA plasma for DOS, written in FC with no C file. It is the demo for FC's
hardware-access features: it programs the VGA and the timer through their
I/O ports, reads memory the BIOS changes under it, and writes a screenshot
whose header has the unaligned layout of the BMP format.

| What it does | FC feature |
|---|---|
| Sets mode 13h and back to text mode with `int 10h` | `asm` |
| Cycles the palette: 768 DAC writes a frame through ports 3C8h/3C9h | `asm` (`outb`) |
| Waits for vertical retrace on port 3DAh | `asm` (`inb`) + a bit-layout struct, `vga_input_status` |
| Times frames by latching the PIT through port 43h | a bit-layout struct, `pit_command` |
| Reads the BIOS tick counter (46Ch) and keyboard buffer (41Ah/41Ch) | `volatile_load` / `volatile_store` |
| Saves `SHOT.BMP` from VRAM and the DAC, read back through its ports | `packed struct` (the BMP file header) |

Esc quits; S or F12 saves `SHOT.BMP`.

## Building and running

You need a DJGPP cross toolchain (`DJGPP=~/djgpp` by default; see
<https://github.com/andrewwutw/build-djgpp>), DOSBox, and `CWSDPMI.EXE`, the
DPMI host DJGPP programs run under, which ships with DJGPP's distribution
archives (`csdpmi7b.zip`).

```sh
demos/flasma/build.sh                                   # out/FLASMA.EXE
CWSDPMI=/path/to/CWSDPMI.EXE demos/flasma/run.sh        # play in DOSBox
CWSDPMI=/path/to/CWSDPMI.EXE demos/flasma/check.sh      # the headless check
```

`build.sh` runs `fcc --len-repr 32` (32-bit slice lengths, DJGPP's native
width) and then `i586-pc-msdosdjgpp-gcc -std=gnu11 -O2 -Wall -Werror`.

## The check

`flasma /shot` renders 16 frames, saves `SHOT.BMP` from what the hardware
holds, restores text mode and prints its frame timings. `check.sh` runs it in
DOSBox with no window and compares the file's SHA-256 with `shot.sha256`. The
image depends only on the frame number, not on timing, so it is the same on
every run.
