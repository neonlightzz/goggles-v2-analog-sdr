# DJI Goggles V2 as an analog FPV receiver (SDR proof of concept)

**A proof of concept that turns the stock DJI FPV Goggles V2 into a 5.8 GHz analog (PAL) FPV receiver, with no extra hardware.**

The goggles' digital radio is put in a passive listen-only mode. The raw radio samples it captures are read straight from RAM, and the goggles' own ARM processor demodulates and decodes them into live analog video on the goggles' screen.

It works: live colour video from an ordinary analog VTX, decoded entirely in software on one ARM Cortex-A7 core. It is still a proof of concept, not a finished product, and help is welcome (see [Contributing](#contributing)).

## Highlights

- **No hardware mods.** No analog module or antenna change: only the radio the goggles already have.
- **Leaves no trace.** Everything runs from RAM (`/tmp`) and is gone after a reboot. Nothing is flashed or written to the goggles' storage.
- **Receive only.** It uses only passive receive commands; the goggles never transmit.
- **Pure-integer signal path.** The FM demodulator and PAL decoder use fixed-point NEON code, with no floating point.
- **Measured live** (channel R8, 10 s runs):
  - ~3,700–4,000 decoded video lines per second;
  - ~13–14 full 288-line pictures per second;
  - ~48 screen updates per second;
  - colour, with a stable frame lock (1–7 re-locks per 10 s).

## Quick start

You need:
- DJI FPV Goggles V2 with root `adb` access, for example through the [fpv.wtf](https://fpv.wtf) tools. It was developed on firmware `gp150_01.00.0606`.
- The Android NDK on your PC, to cross-compile for ARMv7.
- A 5.8 GHz analog VTX sending **PAL or NTSC** video on a Raceband channel (R1–R8).

**Build** (Windows PowerShell; on Linux/macOS use `linux-x86_64` or `darwin-x86_64` and drop `.cmd`):

```powershell
$cc = "$env:ANDROID_NDK_HOME\toolchains\llvm\prebuilt\windows-x86_64\bin\armv7a-linux-androideabi21-clang.cmd"
& $cc -O3 -mcpu=cortex-a7 -mfpu=neon-vfpv4 -fPIE -pie -Wall -Wextra sdr_analog_live.c -lm -ldl -o sdr_analog_live
```

**Copy to the goggles' RAM and start:**

```powershell
adb push sdr_analog_live /tmp/sdr_analog_live
adb push run_analog.sh /tmp/run_analog.sh
adb shell "chmod 755 /tmp/sdr_analog_live /tmp/run_analog.sh"
adb shell "nohup /tmp/run_analog.sh </dev/null >/tmp/sdr_analog.log 2>&1 &"
```

The DJI interface pauses for a couple of seconds, then the analog picture appears. It starts on R8 (5917 MHz).

**Stop:** press **Back** on the goggles. The launcher then leaves listen mode, brings back the DJI interface and deletes its own files. Rebooting the goggles also returns everything to stock.

## On the goggles

| Control | Action |
|---|---|
| Joystick up / down | Next / previous channel (R1–R8) |
| Joystick press | Colour ↔ black and white |
| Back | Exit |

The side panel shows live status:

| HUD | Meaning |
|---|---|
| `FPS` | Screen updates per second |
| `LIN` | Video lines decoded per second |
| `RMS` | Signal level: green is good, red is too weak |
| `VSYNC` | `LOCK` = frame timing found, `SRCH` = searching |
| `RX` | Reception health: green is good |
| `BW` | Capture bandwidth: listen mode always captures 20 MHz |

## How it works

**1. Listen to the radio.** The program asks the goggles' radio, through DJI's own `dji_mb_ctrl` tool, to stay on one 5.8 GHz frequency in a passive "watch" mode (DUSS command `0x09/0x41`). The radio then keeps receiving and never transmits.

**2. Read the raw samples.** The radio's DMA writes raw I/Q samples (30.72 million per second) into a ring of three 1 ms slots at physical address `0xFAD76780`. The program reads this ring through `/dev/mem`, read-only.
   - The DMA follows a fixed 1 ms schedule, but pauses for ~3 ms every 15–25 ms and then restarts at slot 0.
   - So the program time-stamps every slot it sees on that schedule. That gives each sample an exact position in time, even across the pauses.

**3. Lock onto video lines.** A PAL line lasts 64 µs (983.04 samples here); NTSC is 63.5 µs (976.6 samples). A fixed-point phase-locked loop predicts where each line starts.
   - Only the ~1,000 samples of each wanted line are copied out of the ring. Reading this memory is slow (~150 MB/s), so copying less is the main speed-up.

**4. Lock onto frames.** The vertical sync pulses identify frame lines 3 and 313, so every decoded line gets its exact place in the 625-line frame.

**5. Decode.** Each line is FM-demodulated with an integer `atan2`, then decoded:
   - its sync, black level and colour burst are measured;
   - it is converted to brightness and PAL colour;
   - the colour reference is smoothed along the field, which keeps hues steady.

**6. Draw.** Only every other frame line is decoded, which halves the work:
   - each half-frame fills alternate screen rows, and each decoded line also covers the row below it, so motion looks smooth;
   - rows that could not be decoded are filled from their neighbours;
   - the screen is updated during the vertical blanking gap, when no picture lines arrive;
   - with `-yuv` the framebuffer is NV12 and the display plane scans it directly; the 540-wide source is expanded to 1080 and the decoded rows to 810 in the blit, with no RGBA conversion.

**The budget.** Measured on a real NTSC R8 signal (15.36 MSPS, integer decoder, colour on):

| Step | Time per line |
|---|---|
| Copy from the radio ring | ~60 µs |
| FM demodulation | ~27 µs |
| Sync measure / PLL | ~2 µs |
| Decode + NTSC colour | ~26 µs |
| Writing to the screen (NV12) | ~17 µs |

That is ~135 µs per decoded line against 63.5 µs of video per line, so only about half of each field can be decoded. The current build reaches **~2,900-2,950 lines/s (13.4 full frames/s)** with **~58.5 screen updates/s**, **98 %** of measured lines decoding, and every screen row refreshed within ~0.6 s (34 fields).

For comparison, the existing NTSC fast decoder (the first commit in this PR) measured **1,011 lines/s (4.2 fps, 54.9 % of lines decoding, colour off)** on the same signal, so this pass is ~3x that. The 922 lines/s figure sometimes quoted was PAL geometry running on the NTSC signal; it is a geometry mismatch, not a decoder baseline.

The display handoff (`disp_push`) costs ~0.6 ms; `mem_sync` fails on this firmware and is skipped. It happens in the V-sync, so the first ~20 active lines of each NTSC field are overwritten before they can be copied. Rather than leave a permanently stale top band, the NTSC window now starts at line 42 and the remaining 220 rows are stretched to the panel (an ~8 % vertical crop). PAL still uses all 288 rows. This is the single biggest visual trade-off; `-budget` can cap the per-field work to spread refreshes more evenly at a lower frame rate.

The screen writes use a write-prefetch trick: the framebuffer only accepts ~334 MB/s of writes.

## Options

`run_analog.sh` with no arguments starts the recommended mode (`-F -W`). You can pass your own flags instead:

| Flag | Meaning |
|---|---|
| `-F` | Fast line-locked decoder (recommended) |
| `-W` | Passive watch mode (recommended) |
| `-c 1..8` | Start on channel R1..R8 |
| `-t <sec>` | Stop after this many seconds |
| `-p <file.ppm>` | Save the last picture when it exits |
| `-ntsc` | Decode an NTSC (525/59.94) signal instead of PAL |
| `-yuv` | Write NV12 straight to the display plane (no RGBA conversion; lowest CPU cost) |
| `-nosync` | Skip `duss_hal_mem_sync` (it fails on this firmware; saves ~1.7 ms/push) |
| `-nv21` | Swap U/V in the NV12 blit (use if red/blue look reversed) |
| `-bw` | Start in black and white |
| `-sharp` | Weave both half-frames: a bit more detail, but jagged edges on motion |
| `-budget <n>` | Max lines decoded per field (0 = attempt every line) |
| `-async` | Double-buffered display push (experimental; caused visible pulsing on this panel) |
| `-Fdbg` | Print statistics every second |
| `-blitbench` | Measure screen write speed and exit |
| `-copbench` | Measure radio-ring copy speed and exit |
| `-dumplines <file>` | Dump processed lines for offline analysis |

For a real NTSC transmitter on R8, the recommended command is:

```sh
./run_analog.sh -F -yuv -nosync -W -ntsc -c 8
```

`run_analog.sh` with no arguments starts the PAL defaults (`-F -W`).

Without `-F`, the program uses its original burst decoder, and without `-W` it uses the radio's scan command (`0x09/0x66`) instead of watch mode. Both are kept for comparison; the defaults are better.

## Troubleshooting

- **`VSYNC:SRCH` and no picture:**
  - check that the VTX is on the same Raceband channel and uses the standard you selected (PAL by default, or pass `-ntsc`);
  - try moving the VTX a little: a very strong signal close by can overload the receiver as badly as a weak one.
- **The DJI interface did not come back** (for example after a crash):
  ```powershell
  adb shell "setprop dji.glasses_wm150_service 1"
  ```
  Or reboot the goggles.

## Safety rules

Please keep these if you change the code:

- **RAM only.** Binaries, logs and captures live in `/tmp` and are deleted on exit. Never write to `/system`, `/opt`, `/data`, `/amt`, `/blackbox`, NVRAM or firmware.
- **Receive only.** The only radio commands used are passive scan `0x09/0x66` and watch mode `0x09/0x41`. Always leave watch mode with `0a0000`.
  - Never call transmit, calibration or efuse commands (`amt_test_cmd`, DUSS `0x09/0x27`).
- **Read-only memory access.** Open `/dev/mem` with `O_RDONLY`.
  - Never map the TrustZone-protected ranges: `0x10000000–0x101FFFFF`, `0x12300000–0x12FFFFFF`, `0x3F600000–0x3FBFFFFF`.
- **Always restore the DJI interface.** If you pause it (`setprop dji.glasses_wm150_service 0`), restore it with `setprop dji.glasses_wm150_service 1`, even on failure. `run_analog.sh` does this for you.

## Known limitations and ideas

- **Missed lines.** About 40% of each half-frame's lines are still missed (CPU time and radio pauses), which can show as thin bands during fast motion.
  - The biggest win would be a cheaper screen path. `-yuv` writes NV12 straight to the display plane, so the RGBA conversion and full-width 32-bit blit are gone; the plane still has fixed 1440x810 geometry and does not scale smaller buffers.
- **Raceband only.** Other bands (A/B/E/F/L) are open.
- **Weak signals.** Weak-signal behaviour could be better.
- **Single core.** The radio's DSPs are locked by TrustZone, and Linux sees only one CPU core, so all the work runs on that core.

## Contributing

Issues and pull requests are welcome. Good places to start:
- speed: a cheaper screen path, or faster decoding;
- picture quality;
- NTSC and more bands;
- test reports from other firmware versions.

Tips that saved a lot of time:
- Measure CPU cost with thread CPU time (`CLOCK_THREAD_CPUTIME_ID`), not wall time.
- Radio conditions change from minute to minute, so compare changes with interleaved A/B runs.
- Follow the safety rules above.

## Files

| File | What it is |
|---|---|
| `sdr_analog_live.c` | Main program: radio control, ring access, screen output, HUD, joystick, and the burst decoder |
| `fast_mode.c` | Fast mode: ring tracker, line and frame lock, line decoding and drawing |
| `fast_int.h` | Pure-integer NEON kernels: FM demodulator, line measurement, PAL to RGB |
| `run_analog.sh` | Safe launcher with automatic cleanup |

## License

MIT License, copyright (c) 2026 NeonLightzz. See [LICENSE](LICENSE).

## Disclaimer

This is an independent hobby project, not affiliated with or endorsed by DJI. It runs unofficial code on your goggles: use it at your own risk. Make sure receiving analog video this way is allowed where you live.
