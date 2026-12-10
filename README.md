# DJI Goggles V2 as an analog FPV receiver (SDR proof of concept)

**Status: proof of concept. It works, it is not polished, and contributions are welcome.**

This turns stock **DJI FPV Goggles V2** hardware into a **5.8 GHz analog (PAL) FPV receiver**, with no extra module. The goggles' own radio is put in passive receive mode and the raw I/Q samples are read from RAM. On the goggles' single available ARM Cortex-A7 core, the program FM-demodulates them, decodes PAL video and draws it on the goggles' screen.

- Everything runs from RAM (`/tmp`) and is gone after a reboot. Nothing is flashed or written to the goggles' storage.
- The signal path is **pure integer** NEON code: no floating point in the demodulator or decoder.
- Live result (channel R8, 10 s runs): **~3,700–4,000 decoded video lines/s, ~13–14 full 288-row pictures/s, ~48 screen updates/s**, colour, and a stable vertical lock (1–7 relocks per 10 s).

## Files

| File | What it is |
|---|---|
| `sdr_analog_live.c` | Main program: radio control, DMA ring access, LCD output through DJI's display HAL, HUD, joystick (channel / colour / exit), and the older v9 burst decoder |
| `fast_mode.c` | The fast mode (`-F`), `#include`d by the main file: ring tracker, line-locked PAL decoder, field handling, screen drawing |
| `fast_int.h` | Pure-integer NEON kernels: FM demodulator (integer atan2), sync/burst measurement, PAL luma/chroma to BGRA render |
| `run_analog.sh` | Safe launcher: pauses the DJI UI, runs the viewer, and on any exit leaves Watch Mode, restores the UI and deletes its files |

## How it works

1. **Radio.** DJI's `dji_mb_ctrl` sends DUSS command `0x09/0x41` ("Watch Mode"), a passive, continuous receive on the chosen 5.8 GHz frequency. It never transmits. `0x09/0x66` (passive scan) is the fallback without `-W`.
2. **I/Q ring.** The baseband DMA writes three 1 ms subframes of int16 I/Q in a ring at physical `0xFAD76780`. In Watch Mode the rate is 30.72 MSPS, 0x1E000 bytes per subframe. It is read through `/dev/mem`, **read-only**.
   - The DMA runs on a fixed 1 ms grid but pauses ~3 ms every 15–25 ms and resumes at slot 0.
   - So every slot write is stamped on that time grid. Each sample gets an absolute index, which stays valid across the pauses.
3. **Line lock.** A Q16 integer PLL predicts where each PAL line starts (983.04 samples per line at 15.36 MSPS). Only the ~1,000-sample window of a wanted line is copied out of the uncached ring, because copy time equals bytes copied (~150 MB/s).
4. **Frame lock.** The two halves of the broad vertical-sync lines identify frame lines 3 and 313 exactly, giving every line its number in the 625-line frame.
5. **Decode.** Integer FM demodulation runs on each window, then sync/back-porch/burst measurement, then PAL luma + chroma. The burst phase is smoothed along the field, and the PAL V-switch is taken from one line pair per field.
6. **Interlace.** Only odd frame lines are decoded: field 1 fills the even rows, field 2 the odd rows. Each field line is drawn on its own row and the row below (bob, "smooth" view), so motion has no comb edges.
   - Rows that were not decoded are filled from their neighbours.
   - The screen is pushed during vertical blanking, ~48 times per second.
7. **Budget.** Per wanted line it costs copy ~56 µs, FM ~21 µs, render ~25 µs and screen write ~42 µs, against 128 µs of video per two lines. About 40% of each field's lines are still missed: some arrive too late, some fall in DMA pauses.
   - The framebuffer is cached memory that only accepts ~334 MB/s of writes. A write-prefetch (PLDW) makes the stores overlap.

## Requirements

- DJI FPV Goggles V2 with root `adb` access, for example through the fpv.wtf tools. Developed against firmware `gp150_01.00.0606`.
- Android NDK (any recent version) on the PC to cross-compile for `armv7a`.
- An analog 5.8 GHz PAL VTX. The default channel is R8 (5917 MHz). Joystick up/down changes channel.

## Build and run (Windows PowerShell; adjust paths for Linux/macOS)

```powershell
$cc = "$env:ANDROID_NDK_HOME\toolchains\llvm\prebuilt\windows-x86_64\bin\armv7a-linux-androideabi21-clang.cmd"
& $cc -O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -fPIE -pie -Wall -Wextra sdr_analog_live.c -lm -ldl -o sdr_analog_live
adb push sdr_analog_live /tmp/sdr_analog_live
adb push run_analog.sh /tmp/run_analog.sh
adb shell "chmod 755 /tmp/sdr_analog_live /tmp/run_analog.sh"
adb shell "nohup /tmp/run_analog.sh </dev/null >/tmp/sdr_analog.log 2>&1 &"
```

With no arguments, `run_analog.sh` starts fast mode in Watch Mode (`-F -W`).

**To stop it:** press **Back** on the goggles. Or run `adb shell "pkill sdr_analog_live"`; the launcher's trap then cleans up. A reboot also returns everything to stock.

Useful flags:

| Flag | Meaning |
|---|---|
| `-c 1..8` | Start channel R1..R8 |
| `-t <sec>` | Run time |
| `-p <file.ppm>` | Save the final screen picture |
| `-sharp` | Weave instead of bob: more lines, but comb edges on motion |
| `-Fdbg` | Per-second log |
| `-blitbench` | Time screen writes |
| without `-F` | The older v9 burst decoder (10 MHz with `0x66`) |

## Safety rules (please keep them)

- **RAM only.** Binaries, logs and captures live in `/tmp` and are deleted on exit. Never write to `/system`, `/opt`, `/data`, `/amt`, `/blackbox`, NVRAM or firmware.
- **Receive only.** The only radio commands used are passive RX scan `0x09/0x66` and Watch Mode `0x09/0x41`; always leave Watch Mode with `0a0000`. Never call transmit, calibration or efuse commands (`amt_test_cmd`, DUSS `0x09/0x27`).
- `/dev/mem` is opened **`O_RDONLY`**. Don't map the TrustZone-protected CP/DSP ranges (`0x10000000–0x101FFFFF`, `0x12300000–0x12FFFFFF`, `0x3F600000–0x3FBFFFFF`).
- If you pause the DJI UI (`setprop dji.glasses_wm150_service 0`), always restore it with `setprop dji.glasses_wm150_service 1`. The launcher does this for you.

Use at your own risk. Check that receiving and decoding analog video this way is allowed where you live.

## Known limitations and ideas

- About 40% of each field's rows are still missed (the CPU budget, plus DMA pauses), so fast motion can show thin bands. Fewer screen bytes would help most. The display plane only accepts `RGBA8888_GOGGLES_V2` (RGB565 is rejected) and has no hardware scaling.
- PAL only. NTSC, more bands (A/B/E/F/L) and better weak-signal handling are open.
- 10 MHz capture (half the copy cost) only works with the `0x66` scan, whose restarts make it worse than Watch Mode at 20 MHz.
- The CEVA DSPs that do the real modem work are TrustZone-protected, so everything runs on the ARM core.

## Contributing

Issues and pull requests are welcome: profiling numbers, decoder ideas, NTSC support, a cheaper screen path, or tests on other firmware. Please measure with thread CPU time (`CLOCK_THREAD_CPUTIME_ID`), compare with interleaved A/B runs (RF changes minute to minute), and keep the safety rules above.
