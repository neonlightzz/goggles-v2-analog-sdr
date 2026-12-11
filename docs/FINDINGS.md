# Findings log — measured on hardware, not guessed

Target set by the user: **stable 60i**. Everything below is measured on the actual
goggles, not inferred.

Working tree: this folder (originally a zip of `neonlightzz/goggles-v2-analog-sdr` at
commit `695c6193`, 2026-12-10).

## 1. Device under test

| Fact | Value |
|---|---|
| adb serial | `<redacted>` |
| product | `full_pigeon_wm170_gls` |
| Android | 6.0 `MDB08M`, kernel 4.9.130-rt125 |
| CPU | Cortex-A7 (0xc07), **cpu0 only** — `present`/`online` = `0` |
| cpufreq | **absent** — no `scaling_governor`, no thermal zones. Clock is fixed |
| RAM | 154 MB total, ~19 MB free |
| `/tmp` | tmpfs **32 MB**, rw |
| `/` | rootfs **ro** |
| `/system` | ext4 **rw** via `/dev/loop0` (WTFOS writable overlay) |
| `/opt` | WTFOS busybox userland (`/opt/bin`: ash, awk, sed, crontab, dmesg…) |
| `/dev/watchdog` | present — **do not touch**, it can reset the goggles |
| user | `uid=0(root)` |

## 2. What WTFOS/root actually enable (and what we deliberately do not use)

Available: root, a writable `/system`, `/opt` busybox, `dji_mb_ctrl`, `libduml_hal.so`,
`/dev/mem`, `/dev/dji_display`, the `fusion*` compositor devices and the `dmi_*`
air-unit link nodes.

Deliberately unused, because the priority is staying restorable:

| Capability | Why not |
|---|---|
| writable `/system` | persists across reboot; the project's whole safety model is RAM-only |
| `/dev/watchdog` | can force a hardware reset — only if the launcher watchdog fails |
| `/dev/dmi_*`, `fusion*` | transmit/link surfaces; receive-only is a hard rule |
| `amt_test_cmd`, DUSS `0x09/0x27` | TX/calibration/efuse — never |
| `/data` | userdata writes survive reboot; nothing we do belongs there |

Net: nothing in WTFOS is needed to hit 60i. There is **no cpufreq**, so the CPU budget
cannot be raised — that single fact drives section 6.

## 3. Workflow added

| File | Purpose |
|---|---|
| `build.sh` | NDK autodetect → build → **verify ELF** (ELF32/ARM/EABI5/PIE/libc) |
| `deploy.sh` | build → push → `chmod` → run → log → property state |
| `restore.sh` | panic button; works on-goggles *or* over adb, no files on device |
| `run_analog.sh` | preflight, single-instance lock, watchdog, verified restore |
| `tools/analyze_acq.py` | offline analysis of a `-dumpacq` capture |

`adb push` does **not** preserve the executable bit; without a `chmod` the launcher
refuses to start and the old log is read instead (this produced one bogus measurement).

## 4. Screen path — `-blitbench` (2000 iters each)

| Test | µs/line |
|---|---|
| memcpy 1 row (random rows) | 33.0 |
| memcpy bob (random rows) | 60.1 |
| memcpy bob (**sequential** rows) | 36.4 |
| neon direct 1 row / bob | 35.5 / 70.8 |
| 888-format bob | 45.4 |
| pldw+0 / **+128** / +256 / +512 / +1024 / +2048 | 34.8 / **32.9** / 34.5 / 38.3 / 42.8 / 49.7 |
| FB memset 4.67 MB | 13.95 ms → **334 MB/s** |

`pldw+128` is already optimal. 334 MB/s is the wall: at 60 fields/s the picture alone
costs 120 lines × 29 KB = 3.5 MB per field × 60 = **210 MB/s**, i.e. 63 % of total
memory bandwidth before any decoding.

## 5. The signal is NTSC (measured)

From `-dumpacq` (4 × 1 ms of raw demodulated video, R8 5917 MHz):

| slot | lag-1 corr | period | verdict |
|---|---|---|---|
| 0–3 | +0.69 / +0.90 / +0.97 / +0.89 | 973.4 / 976.16 / 976.19 / 976.21 | **NTSC** |

976.0–976.2 samples = 63.55 µs = 15 734 Hz. A Betaflight "PAL" camera setting does not
change it. Autocorrelation confirms 976 as the fundamental (rel 0.709) with 1952 (2 lines)
secondary — not a 30.72 MSPS capture.

All 8 Raceband channels were first verified as pure noise (corr ≈ 0, std ≈ 18.7 k), which
is how "no signal" is distinguished from "decoder broken".

## 6. Why 60i does not fit yet — the arithmetic

Measured per decoded line (NTSC, live signal):

| stage | bob | sharp (single-row) |
|---|---|---|
| copy from ring | 55–61 | 56 |
| FM demod | 23–25 | 27 |
| measure | 6 | 5.5 |
| PAL/NTSC render | 17 | 15 |
| blit to LCD | **54** | **24** |
| **total** | **~162 µs** | **~128 µs** |

Field budget is 16.68 ms. Decoding 120 lines (every other line of a 240-line field):

- bob: 120 × 162 µs = **19.4 ms** → 117 % of budget → cannot be stable
- sharp: 120 × 128 µs = **15.4 ms** → 92 % → feasible, but no margin for pushes/HUD

That is why the current build pushes 44 fields/s and fills only ~27 % of the rows: it is
CPU-bound, falls behind the DMA, and ~2000 lines/s are dropped as `doomed` (their slot is
about to be overwritten) before the copy even starts.

Measured today (`-ntsc`, R8, 10 s):

| mode | lines/s | full frames/s | pushes/s | sync found |
|---|---|---|---|---|
| original binary | 267 | 0.9 | 41 | 19 % |
| this build, PAL defaults | 955–1485 | 3.3–6.2 | 44 | 57–61 % |
| this build, `-ntsc` | 1052–1485 | 4.4–6.2 | 44 | 53–61 % |
| this build, `-ntsc -sharp` | 948 | 4.0 | 40 | 55 % |

So: 5.6× the original in lines/s, and field *rate* is already near 44/60 — but the
picture is sparse because only ~32 of 120 lines per field are decoded.

## 7. What was actually wrong (all measured)

| # | Cause | Evidence | Effect |
|---|---|---|---|
| 1 | `FI_SYNCH_MIN` = 4694 (0.45 rad) | sync_h is **~3400 (0.33 rad)** on every good line here | ~74 % of good lines rejected → line-by-line fill |
| 2 | line PLL clamp ±0.39 % | `L` pinned at exactly 979.2 = 983.04 − 0.39 %, true period 976.0 | ran at the clamp limit, drifted every field |
| 3 | V-sync test "level below midpoint" | fired on **every** dark picture line (run counter hit 23) | frame anchored at a random line → the flashing |
| 4 | frame geometry hard-coded PAL | 525-line signal through a 625-line map | most lines outside the active window |
| 5 | period seeded from nominal | 976.6 assumed vs 976.0 actual | ~157 samples drift per field |
| 6 | burst-path buffers allocated in fast mode | 19 MB free RAM | ~3.3 MB wasted |

Also verified and reverted: **zero-copy demodulation is a 20× regression** (fm 21 → 439 µs).
The memcpy pass is a cache-warming read of uncached `/dev/mem`; reading the ring inside the
NEON loop is far slower. Keep the copy.

## 8. The remaining bottleneck, precisely

Three stalls, all measured on the current build (`-ntsc`, R8, 8 s):

1. **Lock churn** — `vcheck ok/bad` = 9/80, 54 locks per 8 s, 116 re-acquires. While
   unlocked half of every field is spent as `A_MEAS`: measured, never rendered. ~44 % of the
   CPU burned for nothing. This is the single biggest loss.
2. **Display push stalls** — `push max = 15.4 ms`, and 77 of 326 pushes took >2 ms in 8 s.
   One 15 ms push is a whole field.
3. **HUD draw on the hot path** — `hud max = 9.5 ms`, once per second, inside `fast_push`.
   That is a visible hitch every second and drops ~half a field each time.

Per-line cost is 163 µs (copy 60, fm 26, measure 7, render 16, blit 55); 120 lines/field
needs 19.6 ms against a 16.7 ms field, so the loop is ~17 % over budget before any stall.

### Measured dead ends (do not repeat these)

| Idea | Result |
|---|---|
| **Zero-copy** — demodulate straight from the mapped ring | **20× worse**: fm 21 → 439 µs. The memcpy is a cache-warming read of uncached `/dev/mem`; reading it inside the NEON loop exposes the full device latency per sample |
| **PLD prefetch** of the next line | ignored: copy 61.5 µs off vs 60.2 µs on. Hiding the latency needs real software pipelining (issue the next vldm into registers, decode the current line, then store), not a hint |

Note the ring is **not bandwidth-bound**: 60 fields/s needs ~58 MB/s and the mapping delivers
~130 MB/s. It is latency-bound — one ~60 µs stall per line that nothing currently overlaps.

Path to 60i, in order:
1. Hold V-lock for a whole frame (removes the wasted `A_MEAS` work).
2. Move the HUD draw and the push off the decode loop (or into the V-blank gap).
3. `-sharp` (128 µs/line) fits 120 lines in 15.4 ms → 60 fields/s at ~92 % CPU.
4. Only then micro-work: copy 993 → ~800 samples saves ~6 µs/line.
5. NTSC chroma needs a 3.58 MHz burst table; today `-ntsc` renders grey.

### Would a WTFOS native app help?

No. Packaging changes install/launch, not instruction cost. The budget is hardware:
`/sys/devices/system/cpu/present` = `0` (kernel built for one core, `kernel_max` 3 but
`possible` pins it), **no `cpufreq` at all**, and the radio DSPs are TrustZone-locked.
WTFOS adds a busybox userland and a writable `/system` — useful for convenience, zero extra
CPU. The performance problem is per-line cost vs the field budget, which is arithmetic.


## 9. Safety work (restorability is the priority)

| # | Bug | Fix |
|---|---|---|
| 1 | early `return 1/2/3` paths never exit watch mode | `atexit(restore_all)` + `g_radio_on` |
| 2 | binary never restores `dji.glasses_wm150_service` | `__system_property_set` → verify → `setprop(1)` → re-read |
| 3 | `atoi` on flags (`-t x` = run forever) | strict `arg_int`/`arg_dbl`, unknown option → exit 64 |
| 4 | no `SIGHUP` handler | clean shutdown → restore |
| 5 | no single-instance guard | `/tmp/sdr_analog.lock` with liveness check |
| 6 | no watchdog | detached watchdog: 20 s without the 1 Hz beacon → `kill -9` → restore |
| 7 | restore not verified | 3 retries + `getprop` read-back, logged |

## 10. Instrumentation kept (behind flags)

| Flag | Purpose |
|---|---|
| `-ntsc` / `-pal` | standard selection (PAL remains default) |
| `-forceL <samples>` | pin line period, disable frequency loop (A/B standards) |
| `-dumpacq <file>` | 4 × 1 ms of raw demodulated video for offline analysis |
| `mok`, `FAST acts` | sync-found rate; where every processed line went |

## 11. Optimization results (current tree, NTSC R8)

Measured on the same hardware/VTX, `-F -W -ntsc -sharp -c 8`, 10-12 s runs.
The baseline is the existing NTSC fast decoder (the first commit in this PR),
run in the same mode on the same signal. The older 922 lines/s figure was PAL
geometry running on the NTSC signal; it is a geometry mismatch, not a decoder
baseline.

| Metric | Old NTSC fast decoder | This pass |
|---|---|---|
| Decoded lines/s | 1,011 | **~2,900-2,950** |
| Full frames/s | 4.2 | **~13.4** |
| Screen updates/s | 41.5 | **~58.5** |
| Lines that measure OK | 54.9 % | **98 %** |
| Colour | off | **active** |
| Worst row age | not measured | **~34 fields** |

Per-line cost is now copy 60 µs, FM 27 µs, measure 2 µs, decode+colour 26 µs,
blit 26 µs. The line PLL uses phase gain 1/8 plus a very slow `L += err>>12`
frequency trim (clamped ±0.39 %); the old `>>9` trim wandered to 973.9 and lost
lock. A coarse sync finder derives its threshold from the line itself
(`(min + median)/2`) and picks the deepest 48-128 sample low run, then snaps the
PLL; this recovers the misaligned lines that used to stay dead.

The remaining loss is arithmetic: ~140 µs of work per line vs 63.5 µs of video,
with an additional ~2 ms `mem_sync`+`disp_push` in the V-sync. The push
overwrites the first ~20 active lines of every NTSC field before they can be
copied. The NTSC window therefore starts at line 42 and the remaining 220 rows
are stretched to the panel (~8 % vertical crop) rather than leaving a frozen top
band. PAL keeps all 288 rows.

Negative results worth recording:

- Unrolling the ring copy 4x did not help: it is bandwidth-bound (~140 MB/s from
  the uncached ring), not latency-bound.
- Moving the push to a second thread with double buffering is slower on this
  single-core SoC: the push thread preempts the line PLL and `mok` falls to
  ~78 %. It is kept behind `-async` for experimentation only.
- `cacheflush()` from Bionic returns -1 (ENOSYS) on this kernel and cannot
  replace `duss_hal_mem_sync`.
- A per-field rotating budget (`-budget`) spreads refreshes but lowers the frame
  rate; the default now attempts every line.

## 12. Raw NV12 display plane (2026-12-11)

The DMI decoder's output plane is internal to the coprocessor, so it cannot be
injected from the application processor; writing the DMI/fusion nodes while it
is active can reset the SoC. The display plane the app already owns is a better
lever: on this V2, the plane returned by
`duss_hal_display_aquire_plane(disp, 6, &id)` scans **NV12** directly, not only
RGBA.

Verified with a standalone probe and then in the live app:

- `plane_id` is in/out: set it to 1 before the acquire call.
- Allocate 1440x810x4 with ION (flags `0x17`) and map it. Y is at offset 0,
  UV at `1440*810`, U then V. Descriptor: stride 1440, bytes 2332800,
  `plane_count=1`, `pixel_format=2`.
- Blending must be enabled (`is_enable=1`, `alg=1`, `order=plane_id`,
  `voffset=575`), otherwise the plane stays invisible.
- The plane has fixed 1440x810 geometry. A 540x240 descriptor does **not**
  scale: it wraps and reads past the buffer. Always send a full-size,
  pillarboxed frame.
- `mem_sync` fails (`ion_custom_sync -1`) and is skipped; `disp_push` costs
  ~0.5-0.6 ms.
- Single-buffered scanout is the stable choice here; double buffering produced
  a ~5 Hz pulse on this panel.
- NTSC colour needs the **V axis inverted** (`v_sign = -1`). With `+1`, skin
  renders green and the whole hue set is rotated; PAL keeps its per-line
  V-switch.
- Raw YUV works. The earlier "mangled bars" were wrong test UV values, not the
  plane.

This removes the CPU RGBA conversion and full-width 32-bit blit: the decoder
packs NV12 and the plane scans it natively, which is the path to a native 60 Hz
analog feed. The `-dmitest`/`-fusiontest` probes were removed because mmap on
those character devices treats the offset as a physical address; offset 0 is
kernel memory and reboots the goggles.
