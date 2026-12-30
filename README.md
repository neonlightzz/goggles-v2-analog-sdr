# DJI Goggles V2 as an analog FPV receiver (SDR proof of concept)

**A proof of concept that turns the stock DJI FPV Goggles V2 into a 5.8 GHz analog (PAL/NTSC) FPV receiver, with no extra hardware.**

**A working concept here https://github.com/neonlightzz/tinkerv2**

The goggles' digital radio is put in a passive listen-only mode. The raw radio samples it captures are read straight from RAM, and the goggles' own ARM processor demodulates and decodes them into live analog video on the goggles' screen.

It works: live colour video from an ordinary analog VTX, decoded entirely in software on one ARM Cortex-A7 core. It is still a proof of concept, not a finished product, and help is welcome (see [Contributing](#contributing)).

## Highlights

- **No hardware mods.** No analog module or antenna change: only the radio the goggles already have.
- **Leaves no trace.** Everything runs from RAM (`/tmp`) and is gone after a reboot. Nothing is flashed or written to the goggles' storage.
- **Receive only.** It uses only passive receive commands; the goggles never transmit.
- **Pure-integer signal path.** The FM demodulator and PAL/NTSC decoders use fixed-point NEON code, with no floating point.
- **Measured** (channel R8):
  - ~8,700–9,800 decoded lines/s (~18–20 full 480-row pictures/s) on the deterministic synthetic NTSC source;
  - ~4,500 lines/s and 80% line decode on the latest live NTSC VTX run;
  - ~54–60 screen updates per second;
  - colour, with a stable frame lock; native mode resolves 576 PAL / 480 NTSC rows.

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
| `BW` | Capture bandwidth: `10M` scan or `20M` watch; `SHD` means the DMA shadow ring is active |

## How it works

**1. Listen to the radio.** The program asks the goggles' radio, through DJI's own `dji_mb_ctrl` tool, to stay on one 5.8 GHz frequency using passive scan (`0x09/0x66`) or "watch" mode (`0x09/0x41`). The radio then keeps receiving and never transmits.

**2. Read the raw samples.** The radio's DMA writes raw I/Q samples (30.72 million per second) into a ring of three 1 ms slots at physical address `0xFAD76780`. The program reads this ring through `/dev/mem`, read-only.
   - The DMA follows a fixed 1 ms schedule, but pauses for ~3 ms every 15–25 ms and then restarts at slot 0.
   - So the program time-stamps every slot it sees on that schedule. That gives each sample an exact position in time, even across the pauses.

**3. Lock onto video lines.** A PAL line lasts 64 µs (983.04 samples here); NTSC is 1/15734.2657 Hz = 63.5556 µs (976.213 samples). A fixed-point phase-locked loop predicts where each line starts.
   - Only the ~1,000 samples of each wanted line are copied out of the ring. Reading this memory is slow (~150 MB/s), so copying less is the main speed-up.

**4. Lock onto frames.** The vertical sync pulses identify the field-sync lines (PAL 3/313, NTSC 3/263), so every decoded line gets its exact place in the frame.

**5. Decode.** Each line is FM-demodulated with an integer `atan2`, then decoded:
   - its sync, black level and colour burst are measured;
   - it is converted to brightness and PAL/NTSC colour;
   - the colour reference is smoothed along the field, which keeps hues steady.

**6. Draw.** Only every other frame line is decoded, which halves the work:
   - each half-frame fills alternate screen rows, and each decoded line also covers the row below it, so motion looks smooth;
   - rows that could not be decoded are filled from their neighbours;
   - the screen is updated during the vertical blanking gap, when no picture lines arrive;
   - with `-yuv` the framebuffer is NV12 and the display plane scans it directly; the 540-wide source is expanded to 1080 and the decoded rows to 810 in the blit, with no RGBA conversion.
   - with `-native`, every field line is decoded instead: field 1 fills even source rows and field 2 fills odd rows of a 576-row PAL / 480-row NTSC weave.

**The budget.** Direct-ring path, measured on a real NTSC R8 signal (15.36 MSPS, integer decoder, colour on):

| Step | Time per line |
|---|---|
| Copy from the radio ring | ~60 µs |
| FM demodulation | ~27 µs |
| Sync measure / PLL | ~2 µs |
| Decode + NTSC colour | ~26 µs |
| Writing to the screen (NV12) | ~17 µs |

That is ~135 µs per decoded line against 63.5 µs of video per line, so the direct-ring path cannot decode every line. With the DMA shadow ring, the copy drops to ~1.7 µs and the same loop fits much closer to the line budget. On the deterministic synthetic NTSC source the current build reaches **~8,700–9,800 lines/s (~18–20 full 480-row pictures/s)** at **~99% `mok`** and **~59 pushes/s**; the latest live NTSC VTX run measured **80% `mok`**, ~4,500 lines/s and 54–60 pushes/s, limited by live radio/DMA delivery rather than the demodulator.

For comparison, the original NTSC fast decoder measured **1,011 lines/s (4.2 fps, 54.9 % of lines decoding, colour off)** on the same class of signal. The 922 lines/s figure sometimes quoted was PAL geometry running on the NTSC signal; it is a geometry mismatch, not a decoder baseline.

The display handoff (`disp_push`) costs ~0.6 ms; `mem_sync` fails on this firmware and is skipped. It happens in the V-sync, so the first ~20 active lines of each NTSC field can be overwritten before they are copied. The default path starts at line 42 and stretches the remaining 220 rows to the panel (an ~8 % vertical crop); `-native` instead uses the full 22..261 / 285..524 window and the true 480-row weave. `-budget` can cap per-field work to spread refreshes more evenly at a lower frame rate.

The screen writes use a write-prefetch trick: the framebuffer only accepts ~334 MB/s of writes.

## DMA shadow ring (`-shadow`)

The single biggest remaining cost was copying each line out of the uncached RF ring
(~57 µs/line at 20 MHz, ~28 µs at 10 MHz). `-shadow` uses the goggles' otherwise-idle
DW AXI DMA controller (channel 2) to copy each completed 10 MHz subframe (60 KB) into a
four-slot, **cacheable** ION shadow in the background (~0.7–1.3 ms measured). The
decoder then reads cached DDR instead of device memory, and falls back to the live
ring when a slot is not ready.

Measured on the goggles (VTX off, 10 MHz scan, 8 s A/B on the same binary):

| per decoded line | direct ring | `-shadow` |
|---|---:|---:|
| ring/DDR copy | 28.0 µs | **4.7 µs** |
| total (copy+FM+measure+render+blit) | ~99 µs | **~70 µs** |

That is most of the way to the 63.5 µs line budget. DMA health over 8 s was
`starts=4239 done=4239 err=0` with a byte-identical spot-check. If a shadow slot is not
ready yet, the decoder falls back to the live ring, so a DMA hiccup can only reduce
bandwidth, never blank the screen. `-shadow` forces the 10 MHz scan path because watch
mode is fixed at 20 MHz, where one DMA channel cannot keep up. See
[`docs/SHADOW_RING.md`](docs/SHADOW_RING.md) for the design and the cacheable-ION
finding that made it possible.

## Options

`run_analog.sh` with no arguments starts the recommended mode (`-F -W`). You can pass your own flags instead:

| Flag | Meaning |
|---|---|
| `-F` | Fast line-locked decoder (recommended) |
| `-W` | Passive watch mode (recommended) |
| `-shadow` | DMA the uncached RF ring into cacheable DDR before decoding (forces 10 MHz scan; removes ~57 µs/line of copy; see `docs/SHADOW_RING.md`) |
| `-c 1..8` | Start on channel R1..R8 |
| `-f <MHz>` | Tune an explicit frequency instead of `-c` |
| `-sim <file>` | Feed a raw 15.36 MSPS interleaved int16 I/Q file through the real fast decoder and display path (no radio; for synthetic/Pluto captures) |
| `-t <sec>` | Stop after this many seconds |
| `-p <file.ppm>` | Save the last picture when it exits |
| `-ntsc` | Decode an NTSC (525/59.94) signal instead of PAL |
| `-yuv` | Write NV12 straight to the display plane (no RGBA conversion; lowest CPU cost) |
| `-nosync` | Skip `duss_hal_mem_sync` (it fails on this firmware; saves ~1.7 ms/push) |
| `-nv21` | Swap U/V in the NV12 blit (use if red/blue look reversed) |
| `-bw` | Start in black and white |
| `-sharp` | Weave both half-frames: a bit more detail, but jagged edges on motion |
| `-bob` | Smooth bob view (default) |
| `-prog` / `-288p` | Progressive full-field decode (288 PAL / 240 NTSC rows, bilinear upscale, no weave comb on progressive FPV cameras) |
| `-steady` | Complete-frame reconstructor (~25 FPS PAL / ~30 FPS NTSC, ~29 ms latency): decouples real-time decode from quarter-pixel H+V bilinear RGBA render, adds PAL 1H chroma averaging, 3-channel RGB streak killer, feathered hole seams, L2 cache flush, and RF squelch |
| `-small` / `-full` | Centered 540×405 1:1 window vs full-height 1080×810 display |
| `-squelch <rms>` | RF RMS squelch threshold to drop idle/pause static (default `450` in live `-steady`, `5` otherwise) |
| `-kmod <dev>` / `-nokmod` | Optional cached `/dev/sdrring` ring reader (falls back cleanly to `/dev/mem` when absent) |
| `-chain 0\|1` | Select RX antenna chain (`0` = `0xFAD76780`, `1` = `0xFADD0780`) |
| `-ionuncached` | Allocate ION display buffer uncached (`flags=0x01`, implies `-nosync`) |
| `-native` | Decode **every** field line into a true 2× weave (576 PAL / 480 NTSC rows): field 1 on even rows, field 2 on odd rows. Full vertical resolution at native field rate; use `-yuv` for the lowest-cost output |
| `-budget <n>` | Max lines decoded per field (0 = attempt every line) |
| `-acqthr <n>` | Add an offset to the adaptive acquisition threshold (default 0; useful for unusually weak/strong signals) |
| `-async` | Double-buffered display push (experimental; caused visible pulsing on this panel) |
| `-Fdbg` | Print statistics every second |
| `-blitbench` | Measure screen write speed and exit |
| `-copbench` | Measure radio-ring copy speed and exit |
| `-dumplines <file>` | Dump processed lines for offline analysis |

For maximum fidelity on a real NTSC transmitter on R8, use the DMA shadow ring
(10 MHz scan, cache-speed line reads):

```sh
./run_analog.sh -F -shadow -yuv -nosync -ntsc -c 8
```

The conservative passive-watch alternative is `-F -yuv -nosync -W -ntsc -c 8`.
For the complete-frame bilinear RGBA reconstructor (still-frame / smooth playback POC, supports both PAL and NTSC):

```sh
./run_analog.sh -F -W -steady -c 8          # PAL (~25 fps)
./run_analog.sh -F -W -steady -ntsc -c 8    # NTSC (~30 fps)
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

See **[`LIMITATIONS.md`](LIMITATIONS.md)** for the full hardware breakdown (why the 3–4 ms DSP TDMA pauses happen, why Goggles V2's TrustZone-locked CEVA DSP differs from Goggles 3's Sparrow2/Tinkerglass mod, CPU/display ceilings, and where contributors can help).

Key summary:
- **Radio TDMA pauses (~3–4 ms holes every 15–25 ms).** Both RX antenna chains pause in lockstep during the locked DSP's digital TDMA schedule, dropping ~47–62 analog lines per pause and causing horizontal tearing bands on fast motion.
- **Single core & locked DSP.** Linux sees only one Cortex-A7 core (`~1.2 GHz`, no `cpufreq`), the display plane has fixed `1440×810` geometry with no hardware scaler, and `duss_hal_mem_sync` fails (`ion_custom_sync -1`) on firmware `01.00.0606`.
- **Practical reality:** Still/bench scenes look clean (especially in `-steady`), making this a solid zero-hardware POC, but for fast FPV flying an external analog VRX into GV2's native AV-IN jack remains much smoother and lower latency.
- **Raceband shortcuts.** `-c` covers R1–R8; use `-f <MHz>` for any frequency in `5270–5924 MHz` (47 of 48 standard FPV channels; only E8 5945 MHz is out of range). If dark tones show red/orange contours from the Zero-IF DC notch, try tuning `-1 MHz` below center.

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
| `fast_mode.c` | Fast mode: ring tracker, line and frame lock, line decoding, `-steady` reconstructor, and drawing |
| `fast_int.h` | Pure-integer NEON kernels: FM demodulator, line measurement, PAL/NTSC to RGB/NV12 |
| `LIMITATIONS.md` | Honest hardware limits (3–4 ms DSP TDMA holes, TZASC vs Goggles 3, CPU/VOP ceilings) |
| `docs/FINDINGS.md` | Measured engineering log from all hardware & decoder experiments |
| `run_analog.sh` | Safe launcher with automatic cleanup |
| `docs/SHADOW_RING.md` | DMA shadow-ring design, measured copy costs, cacheable-ION finding |
| `tools/analog_signal.py` | Standards-exact PAL/NTSC synthetic I/Q generator |
| `tools/test_analog_signal.py` | Synthetic waveform and decoder-reference regression tests |

## License

MIT License, copyright (c) 2026 NeonLightzz. See [LICENSE](LICENSE).

## Disclaimer

This is an independent hobby project, not affiliated with or endorsed by DJI. It runs unofficial code on your goggles: use it at your own risk. Make sure receiving analog video this way is allowed where you live.
