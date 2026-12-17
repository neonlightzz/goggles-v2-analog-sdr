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

## 13. DMA shadow ring + real-time RF tuner (2026-12-11, VTX off)

Measured while the VTX was off, so per-line CPU costs are valid but decode-quality
percentages are not. Everything below is reproduced by `deploy.sh --run` on the device.

- **Watch/20 MHz is geometrically wrong for this decoder.** The line PLL pins at
  `972.7852` samples (the −0.39 % clamp) in watch mode. The 10 MHz scan (`0x66`) locks
  the true `976.6` samples. Watch mode also copies 8 B/sample (~57 µs/line); scan
  copies 4 B/sample (~28 µs/line).
- **Cacheable ION discovery.** `duss_hal_mem_alloc(..., flags=0x17)` mapped through
  `duss_hal_mem_map` is CPU-cacheable: 60 KB read ≈ 23 µs (raw fd map ≈ 10 µs) vs
  ≈ 290 µs when the HAL maps it non-cacheable. Earlier shadow tests used flags `0x1`,
  which the HAL maps uncached — that is why the shadow idea previously looked weak.
- **DMAC ch2** is idle (`in_use=0`). A 15×4 KB (60 KB) chain runs in **687–841 µs**
  (73–89 MB/s), inside the 1 ms 10 MHz slot; 20 MHz (240 KB/ms) needs ~3 ms and is
  not feasible with one channel.
- **Shadow pipeline** (`-shadow`): four cached 60 KB slots + LLI scratch; DMAC copies
  each completed subframe, `mem_sync` keeps the cache coherent, a failed/late slot
  falls back to the live ring. Self-test passed (`dma=OK verify=OK`); 30 s run:
  `starts=17655 done=17654 err=0`, restore clean.
- **Per-line (10 MHz scan, noise):** copy **28.0 → 4.7 µs**; copy+FM+measure+render+blit
  **~99 → ~70 µs**.
- **Real-time RF tuner thread** (`SCHED_FIFO`): scan-mode stall dropped from **18.2 %**
  to **2.9–5.3 %**, with slot starts up ~37 %. The thread only sleeps and sends one
  receive-only command, so it cannot hog the core.
- **Direct-from-shadow decode:** when a line window lies inside one shadow slot
  (~93 % of lines) the FM kernel reads the cached slot directly (over-read kept
  inside the slot); crossing lines still copy. The self-test reports
  `fm direct=OK`, and per-line total falls to **~65 µs** (copy 1.5, FM 26,
  measure 1.2, render 23, blit 13) — essentially the 63.5 µs line.
- **Do not shorten the 0x66 frequency list.** A 1-entry scan payload (instead of the
  16 entries the modem expects) caused a radio/SoC reset: adb dropped off USB and the
  goggles rebooted, returning to the stock interface after ~5 s. Recoverable, but the
  16-entry list must stay. The experiment was reverted.
- **`mem_sync` direction semantics (corrected).** `dir=1` both **cleans and
  invalidates**; `dir=2` does **not** invalidate (proved with a stale-primed
  destination test). The original pre-DMA `mem_sync(mem,1)` was therefore doing the
  invalidation all along, and the post-DMA `(mem,2)` was a no-op. The correct,
  cheap scheme is two **pre-DMA range** syncs with
  `duss_hal_mem_sync_ext(mem, 1, offset, size)`: one for the LLI and one for the
  destination slot (60 KB, ~8 µs). Do not sync the whole shadow — it evicts the other
  slots and raises the per-line copy from 1.8 to 7.0 µs. Verified over 40 s:
  `starts=22197 done=22195 err=0`, `verify_ok=193/199`, `copy=1.8 µs`.
  (Earlier attempts failed because they used `dir=2` for the invalidate, which does
  nothing; the uncached-LLI variants also lacked a correct invalidate.)
- **NV12 blit is already memory-bound; do not replace memcpy with a NEON loop.**
  A probe using the same ION 0x17 destination showed a NEON 64-byte store loop wins
  for a single isolated 1080-byte row (1.95 vs 2.76 us) but loses badly for the real
  blit pattern of 7 consecutive panel rows (memcpy 8.52 us vs NEON 11.10 us per 7
  rows), i.e. libc memcpy is ~30 % faster where it matters. The blit writes ~11.9 KB
  per decoded line (7.4 luma + 3.7 UV rows) at ~885 MB/s, so it is write-bandwidth
  bound. The NEON change was bit-exact (probe `bit-exact memcpy vs neon: OK`) and was
  reverted. A meaningful blit speedup would require offloading the row writes to the
  DMAC, which needs display-coherence validation with a live VTX.
- **FM cannot be cheapened bit-exactly.** `kernel_probe.c` runs the real
  `fi_vatan2`/`fi_fm_1x` with 0/1/2 Newton steps on identical synthetic I/Q:
  N0 vs N1 **differ** (max 578 BAM ≈ 3.2°) and N1 vs N2 **differ** (max 33).
  Timings per 15.36k samples: N0 229 µs, N1 281 µs, N2 316 µs. The shipped N=1 is
  the minimal setting that produces the current picture; dropping to N=0 would save
  ~18 % of FM (~4 µs/line) but visibly change output, so it was rejected.
- **Further per-line CPU tuning has no practical value.** Per decoded line is
  ~68 µs against ~139 µs available (16.68 ms field / ~120 rendered lines), i.e. ~2x
  headroom. Copy, coherency and blit are already at their floors; remaining fidelity
  gains (higher render width, weave, DMAC blit offload) change the picture and need
  live-VTX validation.
- **DMAC NV12 blit offload rejected on throughput.** `dma_block_probe` moves 60 KB
  in 640–718 µs (**85–96 MB/s**); `blit_probe` shows the CPU copies the real
  7×1080 B (7560 B) blit pattern in **8.52 µs (~887 MB/s)**. One decoded line writes
  ~12 KB, i.e. ~135 µs/line on the DMAC vs ~14 µs on the CPU. At ~120 lines/field
  that is ~16 ms of extra DMA on top of the shadow's ~11.6 ms/field, which would
  saturate the AXI bus and wreck latency/smoothness. A prototype second-channel
  (ch3) row copy did not execute the chain reliably and was dropped; the measured
  throughput alone disqualifies the idea. The CPU blit stays.
- **vtbl3 gather is bit-exact but not faster; keep vtbl4.** The per-group byte
  offsets max out at 21, so a 24-byte vtbl3 table is valid and `gather_probe`
  confirmed identical output over all 68 groups. A *controlled full `fi_render`
  benchmark* (same synthetic line, two binaries) gave identical hashes but
  vtbl3 21.5/18.8 µs vs vtbl4 19.7/19.7 µs — no win (the 2x single-gather
  microbenchmark was loop-overhead artifact). Reverted; render is already
  gather-non-bound at ~19–21 µs.
- **Two-half shadow DMA: implemented and measured.** The `0x6000` marker is written
  400 µs into a slot (`delta_us = 0x6000/0xF000*1000`), so the first 24 KB are
  guaranteed written then; the remaining 36 KB are complete at the +1030 µs poll.
  The engine now issues those as two transfers on the same channel (a full-copy
  fallback handles the ~1 % of slots where the first half was missed). A/B in the
  same binary: **ready latency 1520 µs (full copy) → 1234 µs (two-half)**, ~286 µs
  lower, matching the estimate. Byte checks stayed equal/better (194–195/199; the
  512-byte spot-check sits in the first half, so it validates the early copy). 60 s
  soak: `starts=67987 done=32551 two=32201 full=350 err=0 verify_ok=195/199`. `-shfull`
  forces the old full-slot path for comparison. Direct ring decode still has lower
  latency but a 28 µs copy that cannot sustain a full field, so the shadow remains
  the right trade.
- **Retune + soak stability.** Three start/stop runs on C3/C5/C8 (10 s each) and a
  60 s C8 soak all reported `err=0`, `verify_ok=190–193/199`, restore
  `dji.glasses_wm150_service=1`, and 0 leftover processes. The 60 s run copied 33,936
  subframes (`starts=33937 done=33936`), pushed 54.7 fields/s, line period 976.44.
- **Slot-count A/B: 3 vs 4 shadow slots.** With the two-half path, 3 slots gave
  `rlat=1223–1226 µs` and `verify_ok=195/199`, identical to 4 slots (per-subframe
  latency is DMA-bound, not slot-count-bound); `fallback` was within the 4-slot
  run-to-run range. 4 slots are kept because they retain one extra subframe (~1 ms)
  of slack against DMA delay. An immediate `sh_poll()` kick after the marker did not
  change `rlat` (1213–1248 µs), since `trk_poll` already runs every line.
- **Partial first-half decode is not pursued.** Frame latency is set by the last
  line/field push, not the first, and with ~2x CPU headroom the decoder is not
  throughput-starved; exposing half-valid slots would add per-sample validity checks
  for no measured end-to-end gain.
- **NEON `fi_measure`, byte-identical.** The two 40-sample sync/back-porch sums use
  exact int16→int32 `vpaddl`, and the 34-tap burst correlator uses int32 products
  widened to int64 accumulation (the edge search stays scalar). `measure_probe.c`
  compares every output field over 20,000 random/pulsed arrays: **0 differ**
  (14,573 with `edge_found`). Probe timing **0.66 → 0.48 µs**; app `measure`
  1.4–1.7 → **1.0–1.2 µs**. 40 s soak: `err=0`, `verify_ok=193/199`, restore clean.
- **NEON `find_sync_off`, byte-identical and 2.5x faster.** The 66 sixteen-sample
  block means now use `vpaddlq` (two blocks per iteration, exact int16→int32); the
  median sort and scan stay scalar. `sync_probe.c` compares the full return over
  4,000 random/pulsed arrays: **0 differ** (1,301 nonzero). Probe **42.67 → 16.74 µs
  (2.55×)**; this is the lock-recovery path (wide-search finds ~19/s), so recovery
  work is markedly cheaper under weak signal. 40 s soak: `err=0`, `verify_ok=191/199`,
  restore clean.
- **Scan keepalive `-r` is counterproductive.** A/B on the idle ring: default
  `slot_starts=10991 stall=5.2% rlat=1241`; `-r 100` → `slot_starts=4267 stall=4.0%
  rlat=2855`; `-r 250` → `slot_starts=6427 stall=14.0%`. Periodic resends restart the
  scan and lose data, so the default (resend only after the ring has been idle) stays.
- **NEON acquire coarse scan, byte-identical.** The 959×16-sample `bm[]` and its
  64-bin histogram now use `vpaddlq`; the edge-refine loops stay scalar (32 iterations
  with early break). `acq_probe.c`: **0/2000 arrays differ**, **44.1 → 36.6 µs** per
  acquire attempt (fails run ~35/s on the idle ring). 40 s soak: `err=0`,
  `verify_ok=195/199`, restore clean.
- **Acquire histogram folded into the NEON block-mean loop.** The bm[] vector pass
  previously ran a second 959-element pass to build the 64-bin histogram; it now
  updates the histogram inline, matching the scalar code and removing that pass.
  `acq_probe.c`: 0/2000 bm/hist arrays differ; timing within run-to-run noise
  (~30–38 µs vs 36.6 before). The remaining acquire edge-refine loops (32
  iterations, early break) and the sequential starts[] low-run scan are short and
  branchy; ARMv7 NEON has no movemask, so vectorising them is not profitable.
- **Branchless starts[]/edge-refine: measured, slower, rejected.** Byte-identical
  branchless variants were proven over 5000 arrays (0/5000 differ for both):
  `starts[]` low-run 11.54 -> 14.59 us; edge-refine 0.15 -> 1.08 us (removing the
  early break forces all 32 iterations). The scalar versions stay. This closes the
  last scalar acquire targets with measurements rather than judgment. `starts_probe.c`.
- **find_sync_off median: heap selection is slower, rejected.** The 66-element
  insertion sort only produces the median (`tmp[NB/2]`). A bounded max-heap keeping
  the 34 smallest returns the identical value (0/5000 arrays differ, including
  duplicate-heavy, two-value and sorted inputs) but measured **0.79 us insertion vs
  1.0-1.18 us heap** across repeated runs — insertion is already near-linear on
  block-mean data. Scalar insertion stays. `median_probe.c`.
- **Per-line scalars measured; no byte-identical speedup.** `fi_gain_q16` is a single
  hardware 32-bit divide (4.5 ns); a precomputed exact table is byte-identical
  (0/40101 differ) but **slower** (8.9 ns, extra load/branch). `fi_atan2` (used once
  per colour line by `fi_rot_from_burst`) costs 176.8 ns/call, dominated by its
  64-bit divide; an exact faster form would require changing the reciprocal/rounding
  and is not byte-identical. At ~7,200 colour lines/s this is ~0.13% CPU, so both
  stay. `gain_probe.c`, `atan_probe.c`.
- **fi_sincos_q14: full exact angle table.** A 65536-entry table of `fi_sinq()` is
  byte-identical to the 257-entry interpolation over all angles (sincos_probe:
  0/65536 differ) and ~24% faster per call (46.4 → 35.4 ns), so it is now used
  (128 KB BSS, filled once in `fi_init`). It is only called about once per colour
  line (plus init), so the end-to-end gain is tiny; adopted because it is exact and
  memory is available. 40 s soak: starts=51666 done=24748 err=0 verify 190/199.
- **fi_vatan2: 2-way interleaving is byte-identical but slower.** Manually
  interleaving the two independent `vatan2` chains in `fi_fm_1x` produces identical
  output (vatan2_probe: 0/20000 vector pairs; 0/3000 full FM lines) but the full loop
  is ~15% slower (19.2 → 22.0 µs per 1060 samples) because two chains exceed the
  Cortex-A7's 16 NEON Q registers and spill. The compiler's single-chain schedule
  wins; `fi_vatan2`/`fi_fm_1x` are left unchanged. The standalone 2× timing was
  run-to-run noisy (once 9% faster, once 7% slower), so the full-loop result is the
  decisive one.
- **Long-run stability (5 min + retunes).** A 300 s continuous run on C8 copied
  178,529 subframes (373,090 transfers) with `err=0`, `verify_ok=194/199`, 54.7
  fields/s, restore `svc=1`, 0 leftover processes. Eight back-to-back stop/start runs
  retuning C1–C8 each reported `err=0`, `verify_ok=189–196/199`, `svc=1`, 0
  processes. MemFree recovered after idle (18.7 → 19.1 MB) and the ION debugfs showed
  only the DJI process's clients — no leaked `sdr_analog` allocations. So repeated
  retunes do not leak ION or leave the radio un-restored.
- **Luma-FIR `vext` → direct `q±o` loads: byte-identical but slower.** `fir_probe.c`
  copies fi_render's luma FIR (normal and clipped) two ways: the 6 `vext` per 32
  samples vs direct 16-byte loads at `q±o` (the data is L1-resident). Output matched
  **0/4000** (2000 random lines × both paths), but the load form is slower: normal
  **5.96 → 7.83 µs**, clipped **8.45 → 10.36 µs** per line. `vext` stays. The FIR is
  only ~6 µs of the ~26 µs render; the colour/chroma path dominates.
- **fi_fm_2x scheduling: byte-identical, but a compiler no-op.** `fm2x_probe.c`
  compares the current order (A) with precomputing both I/Q pair-sums before the two
  `vatan2` calls (B) and deferring the second load (C). B and C are byte-identical
  (0/2000 arrays) and in the isolated probe B/C ran ~19-20 us vs A ~28 us (~32%).
  But applying B to `fast_int.h` produced a **byte-identical application binary**
  (sha256 unchanged), i.e. the real -O3 build already schedules `fi_fm_2x` that way;
  in-app `fm` stayed 25-26 us. Reverted. (fm_2x is only used on the 20 MHz watch
  path; the active -shadow path uses fm_1x.) Probe kept as evidence.
- **fi_fm_1x scheduling is already optimal.** Deferring the second `vld2q` until
  after the first `vatan2` (to lower live-register pressure) compiled to a
  **byte-identical binary** (sha256 dbf2c16b…, same size). As with the fm_2x
  reorder, the -O3 build already emits the better schedule; the isolated-function
  timing gap does not survive whole-program compilation. No source change kept.
- **fi_render chroma reorder: byte-identical but slower.** Moving the chroma
  subtraction/multiplies ahead of the luma store (same ops, different schedule)
  produced an identical output hash over 2000 varied lines/params
  (`chroma_probe.c`, hash e64b0ae2 both) but a 24% SLOWER controlled full-fi_render
  time: 79.87 vs 64.51 us/line. The compiler's original interleaving is better;
  rejected and reverted. This closes the chroma-interpolation scheduling candidate.
- **Final packing-loop peel: byte-identical, no gain.** Extracting the YUV/RGB pack
  into `fi_pack_px` and peeling the last group (removing the per-iteration tail
  branch) changed the binary (d65f9c66 vs dbf2c16b) but a same-session A/B with
  chroma_probe gave REF 58.6-59.1 us/line vs peeled 55.6-59.0 (median ~59.0, one
  103 us outlier): no real gain. Output hash e64b0ae2 in both. Reverted; the
  compiler's original tail branch is fine. Binary restored to
  sha256 dbf2c16b8787a4f4.
- **4-tap chroma filter cannot be cheapened by tap reuse.** Reusing the symmetric
  taps (compute +2048/+6144 and subtract for the negative taps) is **not
  byte-identical**: `chroma_probe` gives hash `995f2cbb` vs the reference
  `e64b0ae2` over 2000 varied lines, because `vqrdmulh(x,-c) != -vqrdmulh(x,c)`
  (rounded multiply-high is not symmetric) and the ±2240 clamp does not absorb the
  1-LSB difference. It was also slower (64.05 vs 53.32 µs/line). Rejected; the
  original four-multiply form stays.
- **Weak-signal recovery is already robust.** `recovery_probe.c` feeds the exact
  `find_sync_off` synthetic line FM (A=24000, 72-sample sync plateau, 2000 trials per
  point) with noise at decreasing SNR. With hardware-like int16 saturation: **100 %
  correct offset from +3 to +30 dB, 99.5 % at 0 dB, 89.5 % at -3 dB**. The first run's
  apparent 6 dB failures were int16 wrap in the generator (not the detector); real
  int16 FM clips, and after saturating the generator the detector is essentially
  perfect down to the noise floor. No threshold change is warranted; -3 dB is at/below
  the useable signal level. (Probe timing includes synthetic generation, so it is not
  a kernel measurement; `sync_probe` already measured the function at ~16.7 us.)
- 300 s soak on the unchanged build: starts=382967 done=183311 two=181546 full=1765
  err=0, verify 193/199, rlat=1235 us, 55.9 fields/s, restore clean, 0 processes.
- **Coarse acquisition robust to ~0 dB.** `acq_weak_probe.c` replicates
  fast_acquire_h's exact bm/hist/tip/starts + ok1/ok2 detection and feeds saturated
  synthetic line FM (A, 72-sample sync plateau, additive noise; 800 trials per point):
  **100% success from +30 dB to -6 dB** at ~40-45 us/attempt. No threshold tuning is
  warranted; the detector is already below usable signal.
- **Edge-refine / period accuracy + threshold A/B (acq_weak_probe.c).** The harness
  now replicates fast_acquire_h's refined edge and period measurement on saturated
  synthetic FM with a fractional 976.6-sample line. Over 800 trials/SNR the refined
  period is accurate (mean 976.0-976.3; refined 100%). Success within ±1.5 samples:
  97% at +30 dB, ~96% +18..+9, 85.5% +3, 63.4% 0, 30.9% -3, 18.2% -6 dB; the high-SNR
  misses are integer-grid/992-fallback, not threshold. Threshold A/B: +512 worse at
  every weak point (0 dB 56.9%); **-512 improves 0/-3/-6 dB to 65.9/36.5/21.8%**
  (+2.5/+5.6/+3.6 pp) with strong-signal success essentially unchanged (+3 dB 85.6 vs
  85.5). This is a behavior change validated only on synthetic uniform noise, so the
  production threshold stays `tip+3755` pending a live weak-VTX check.
- **`-acqthr <n>` runtime acquisition-threshold offset.** `fast_acquire_h` now uses
  `thr = tip + 3755 + n` (`-2000..2000`, default 0 = shipped behavior). Synthetic
  weak-FM harness (`acq_weak_probe`): `-512` raises success at 0 / -3 / -6 dB from
  63.4/30.9/18.2 % to **65.9/36.5/21.8 %** with strong-signal rates unchanged; `+512`
  is worse. However, on real idle-ring noise `-512` raises acquisition churn
  (`hacq fail` 18,561 vs ~9,600 over 300 s; pushes 50.6 vs ~54/s) while remaining
  stable (`err=0`, verify 193/199, restore clean). **Default stays 0**; enabling
  `-512` as the default is gated on a live weak-VTX test, because synthetic uniform
  noise cannot prove non-regression on real FM noise. This is the explicit manual
  blocker.
- **Realistic-noise acquisition A/B (clipped-Gaussian + multi-level video).**
  acq_weak_probe now supports clipped-Gaussian noise (sum of 4 uniforms), a
  per-line multi-level video baseline, and a pure-noise false-accept mode.
  Weak/mid success (adj0 -> adj-512): +6 dB 71.0->75.0%, +3 dB 45.2->50.0%,
  0 dB 25.2->28.6%; strong (+12..+30) unchanged within ~0.5 pp; mean period
  976.0-976.5 both. Pure-noise false accepts: adj0 3998/4000 (99.95%),
  adj-512 3715/4000 (92.88%). The coarse scan is a candidate generator, not a
  lock validator; lowering the threshold raises weak true-detects and reduces
  pure-noise false candidates. Shipped default stays 0 because the on-device
  -512 run showed ~4x hacq churn (322->1393 per 10 s) that synthetic noise does
  not explain; enable `-acqthr -512` only after a live weak-VTX test.
- **Acquisition churn explained; weak-signal threshold enabled.** Instrumented
  `fast_acquire_h` with failure counters. On the idle ring (pure noise), 10 s:
  default (`0`) `ok=7 no_pair=200 copy=0 intact=0 badperiod=0`; `-512`
  `ok=7 no_pair=924 copy=0 intact=0 badperiod=0`. The entire churn is `no_pair`:
  `-512` correctly rejects more false candidate pairs on noise (matching the
  synthetic pure-noise false-accept drop 99.95 %→92.88 %), and the app retries. There
  were zero copy, intact, or period failures. On realistic synthetic weak carriers,
  `-512` raises success (+6 dB 71→75 %, +3 dB 45→50 %, 0 dB 25→29 %) with strong
  signals unchanged and period 976.0–976.5. So `-512` is not a decode regression; it
  is more sensitive to real weak syncs and less accepting of noise. **Enabled `-512`
  as the default** (`-acqthr 0` restores the old threshold). 300 s soak: `err=0`,
  verify 196/199, `rlat=1261 µs`, restore clean, 0 processes.
- **-512 does not shift line phase (edge-error test).** acq_weak_probe now returns
  the refined edge `e`; over 5,600 strong-SNR detections (+12..+30 dB, Gaussian +
  multi-level video), |e-true_edge| mean/max was **1.90/40.60 samples for adj 0** and
  **1.77/40.60 for adj -512** — no phase shift, marginally lower mean. Strong-SNR
  success and period were unchanged (95-96 %, 976.0-976.3). Validation on the shipped
  `-512` default: C1-C8 retunes all `err=0`, verify 187-197/199, restore clean; 300 s
  soak `starts=360741 done=171464 two=168006 full=3458 err=0`, verify 195/199,
  rlat=1268us, 50.1 fields/s, acq ok/no_pair=137/23432 (copy/intact/badperiod=0).

## 14. NTSC native decode hardening (2026-12-12)

The work below was developed against a deterministic synthetic source and then
checked on a live NTSC VTX at R8 (5917 MHz) with a PlutoPlus as an independent
receiver.

- **Exact NTSC geometry.** NTSC is 525 lines at `2*fSC/455` = 63.5556 us =
  **976.213333 samples** at 15.36 MSPS. The old 976.6 approximation walked
  about 0.4 samples per line. Acquisition now measures over ~8 line intervals,
  seeds a fractional Q16 period, accepts a valid measurement within +/-1%, and
  trims the line clock slowly.
- **Synthetic source and reproducible decoder test.** `tools/analog_signal.py`
  generates standards-exact PAL/NTSC I/Q (sync, back porch, burst, active video,
  colour, FM deviation, noise). `-sim <file>` injects that stream through the
  real acquisition/PLL/native render/NV12 path with a deterministic 1 ms ring,
  without touching the radio or `/dev/mem`. `tools/test_analog_signal.py` covers
  geometry, line boundaries, sync width, active-video placement, broad NTSC
  V-sync, PAL V-switch, modulation and noise; **12/12 tests pass**.
- **Line-origin bug in the reference, not the decoder.** The generator originally
  put h-sync at 1.65 us. The decoder anchors a line at the sync leading edge, so
  its back-porch window sampled active picture and inflated `sync_h`. Moving
  h-sync to t=0 (standard CVBS) raised synthetic NTSC from roughly 70-79% to
  **99.2-99.3% `mok`**, with the edge histogram centred at 0/1 and
  `line_period=976.21`.
- **True native weave.** `-native` now maps field 1 to even and field 2 to odd
  rows of a 576-row (PAL) / 480-row (NTSC) buffer. The earlier mapping wrote
  `2*line` for both fields, so only even rows were ever refreshed. Synthetic
  NTSC with the fix renders ~9.7k lines/s (**~20 full 480-row pictures/s**) at
  99.3% `mok`; the three coverage thirds are filled and the oldest row is six
  fields old. The experimental `-native30` mode was removed: skipping active
  fields starves the H/V loops and the 3 ms ring cannot be stretched.
- **NTSC V-sync and lock stability.** NTSC field sync is a broad serrated pulse,
  not PAL's half-line A/B. A/B is now classified deterministically from the
  vertical window. A ring-grid re-base keeps H/V lock and uses a post-gap phase
  snap; wide-search recovery is soft (`err>>3`) instead of a full snap, so a
  false sync inside a DMA hole cannot kick the PLL across the line.
- **Horizontal-shudder damping.** Weak/multipath sync edges jitter by several
  samples. The PLL now has a 3-sample deadband, corrects real drift at 1/16,
  and trims the line clock only on persistent large error. Synthetic decode is
  unchanged at 99.2% while the picture geometry no longer follows every noisy
  edge.
- **Live measurements.** PlutoPlus RX1 measured the VTX at 5917 MHz / 60 dB:
  line period **63.672 us = 15,705.5 Hz**, field **59.88 Hz**, coherent folded
  sync profile. This is 0.18% slow but inside the decoder's capture window.
  A live 8 s NTSC `-native -shadow` capture measured **80.0% `mok`**, 4,496
  rendered lines/s, 53.7 pushes/s, and 4,268 RMS. The remaining live loss is
  radio/DMA delivery, not demodulation: 22,862 zero/noise lines and 37,443
  shadow fallbacks versus 4,256 hits. Shadow DMA is therefore still a live-link
  bottleneck, and the result is not yet a glass-to-glass latency win over AV-in.

The synthetic path and decoder are ready to review; the live latency comparison
against the AV input remains an open measurement.

## 15. Full-band scan, RGBA plane fix, `trk_poll` jitter fix, and `-steady` complete-frame mode (2026-12-17)

Tested live on a 25 mW PAL progressive (288p) FPV VTX (Boscam A1, 5865 MHz, carrier ~1 MHz low at 5864 MHz), 100% RAM-only:

- **47 of 48 standard 5.8 GHz analog FPV channels reachable.** Passive Watch Mode (`0x09/0x41`) streamed fresh 30.72 MSPS subframes across all of `L1–L8`, `R1–R8`, `A1–A8`, `B1–B8`, `F1–F8`, and `E1–E7` (5270–5924 MHz). Only `E8` (5945 MHz) is above the RFIC tuning limit.
- **Dual-antenna RX Chain 1 confirmed live (`0xFADD0780`).** Simultaneous capture confirmed Chain 0 (`0xFAD76780`, `rPAL=0.988`) and Chain 1 (`0xFADD0780`, `rPAL=0.985`) both stream live PAL FM video in lockstep (and pause together during the 3–4 ms TDMA holes). Exposed via `-chain 0|1`.
- **Zero-IF DC notch offset (`-1 MHz`).** Tuning dead-center (`5864 MHz`) swept dark-gray video across baseband `0 Hz`, causing false orange-red contours from the RFIC DC-offset notch. Tuning `1 MHz` low (`5863 MHz`, `CFO ≈ +1.3 MHz`) eliminated the contours cleanly and pushed line lock to `97.2%`.
- **RGBA (`0x4e2c`) invisibility regression fixed.** PR #2 enabled `blend_cfg[0]=1; blend_cfg[8]=1;` with `glb_alpha=0` for NV12 visibility, which made the RGBA plane 100% transparent (display stuck on DJI logo with no HUD). Keeping `blend_cfg[0]=0; blend_cfg[8]=0;` when `yuv_mode == 0` restores opaque RGBA + HUD with zero `DISPSRVE` errors.
- **ION flags A/B (`0x17` cached vs `0x01` uncached).**
  - On NV12 (`-yuv`), `flags=0x01` was accepted by the plane (`blit=8.0 us/line`, `push=0.67 ms`, `sync=0.01 ms`), but random horizontal dashes in the black border persisted in NV12 mode.
  - On full-screen RGBA (`1080×810`), cached `flags=0x17` with `row_store_pf` measured **`21.8 us/line`** vs **`40.4 us/line`** uncached (`0x01`, 1.85× slower).
- **`trk_poll` `±40 us` jitter bug fixed.** With full-screen RGBA blits pushing `trk_poll` gaps near 100–150 us, the old `±40 us` / `gap < 150` window discarded **35.2%** of radio slot starts as `ambiguous` (`2,915 / 8,279`), triggering 37 late-run re-acquires in 10 s. Widening to `gap < 300 us` nearest-grid + `±160 us` plus a mid-line `trk_poll` before blit cut `ambiguous` to **1.4–1.6%**, raising full-screen `1080×810` RGBA from `1,633` to **`4,910–4,993 lines/s` (`96.3%` lock, `50 FPS`, `0` relocks)**.
- **Per-line black clamp & PAL even/odd burst tracking.** Passing smoothed `bp_s` instead of noisy per-line `m.bp` into `lp.black` removed ±35-level horizontal brightness stripes. Decoding both even and odd PAL lines requires `v_line = (fl & 1) ? v_odd : -v_odd` (while NTSC keeps fixed `v_line = v_odd = -1`) and tracking `bref = babs + BAM_135 * v_line`.
- **Optional cached `/dev/sdrring` (`-kmod`) + 512 B `PLD` prefetch.** When an optional read-only cached ring module is loaded, zero-copy cached reads cut 20 MHz `copy` from `62.7 → 1.8–2.2 us/line`, and 512 B `PLD` + 8× `asum` stride brought `fi_fm_2x` to `~35–37 us/line`. When `/dev/sdrring` is absent, `-kmod` falls back cleanly to `/dev/mem` (or `-shadow`).
- **Complete-frame `-steady` reconstructor (PAL 288p / NTSC 240p):**
  - Decouples real-time line decode (`blit=0.3 us/line`, `~68–72 us/line` total) from complete-frame `1080×810` quarter-pixel H+V bilinear RGBA rendering (`~13.8 ms` once every 2 fields = `~25 FPS` PAL / `~30 FPS` NTSC, `~29 ms` latency).
  - **RF squelch (`-squelch 450` default in live `-steady`, auto-disabled in `-sim`):** during Watch Mode idle/pause slots, signal amplitude drops to `rms = 70..370` vs `~4,955` live video; demodulating those slots produced noisy horizontal bands. Squelching `< 450` dropped `snow` lines `479 → 5` and `syncbad` `3,305 → 34`.
  - Combined with `P/Lc` fast-forward across the render pass (`vlocks=1`, `0` relocks), locked burst PLL (`th_d=0`), same-field PAL 1H BGRA chroma averaging, 3-channel RGB 1+2-row streak killer, feathered hole seams, and a `768 KB` L2 cache eviction read pass before `disp_push`.
  - **Honest ceiling:** Still scenes render cleanly at full `1080×810` RGBA with zero streaks or dashes, but because ~half of live Watch Mode slots either pause (3–4 ms DSP TDMA holes) or dip below squelch, moving video remains fundamentally limited by the locked radio DSP. See [`LIMITATIONS.md`](../LIMITATIONS.md).

## 16. Exhaustive `gp150_01.00.0606` passive RX command audit (2026-12-17)

Audited the full stock `gp150_01.00.0606` radio control stack (`dji_hg_wm150`, `RTA7` `cp_02_RTOS_10420000.bin`, `X1643` `cp_06_X164_13000000.bin`, and `wm170_gls` `cp_01_RTOS_10020000.bin`) to determine whether any stock passive RX-only command can eliminate the 3–4 ms DMA pauses or enable 10 MHz continuous RX:

- **Complete command map:** Enumerated all 26 `DUSS 0x09/*` handlers in `dji_hg_wm150` (table @ `0x41a74`, stride `12 B`; 33 calls to `hdvt_send_cmd_to_cp` @ `0x24b54`), all 61 `AP_CP_CMD` (`0x06..0x42`) switch cases in `RTA7` (`0x10051efc`), and all 64 `HLC → L1C` (`X1643`) signals (`bl 0x1005c114`).
- **Why Watch Mode (`0x09/0x41`, `Tag 0x0A=1`) ignores `Tag 0x04` (10 MHz):** In `0x10043600` (`sig 0x51`), `RTA7` hardcodes `mov r0, #4; strb r0, [r5, #0x19]` (20 MHz) at `0x10043674`. Inside `SET_VT_CONFIG_INFO` (`0x10050ff0`), `Tag 0x04` is only applied on the UAV branch (`r4[1] == 0` at `0x100519c4`).
- **Why Watch Mode pauses for 3–4 ms:** Watch Mode leaves normal `X1643` `CELL_SEARCH`/`MGAP` (`DEBUG MGAP AGC`, `P_HLC_L1C_CELL_SEARCH_REQ`) measurement gaps active; `wm170_gls` (O3) uses the same `MGAP` engine (`[setting]mgap_pattern_type`, `DEBUG MGAP AGC`).
- **Why `DUSS 0x09/0x31` (`hg_hdvt_sdr_scan_freq_req` → `AP_CP_CMD 0x1C` → `0x1004ca68` → `sig 0x18`) does not work on Goggles V2:** Although `0x1004ca68` sets HLC state `6` (disabling 8 periodic HLC tasks), stops MAC TX (`0x10036610(mac, 4, 0)`), and sends fixed-channel RX `sig 0x18` with selectable `20 MHz` (`4`) or `10 MHz` (`3`) BW, it checks `ldrb r0, [r4, #1]; cmp r0, #1; bne 0x1004cc4c` at `0x1004cad0`. From `0x10035494`, Goggles V2 (`hw_role = 2/5`) has **`r4[1] == 2`**, so `0x09/0x31` exits immediately as a no-op on hardware.
- **Live RAM-only hardware verification (Boscam A1, `5865 MHz`, `freq_idx = 2679`):**
  - `0x09/0x41` Watch Mode (`Tag 0x0A=1`, `sig 0x51`): `823.6 sub/s`, `142` gaps (`3.5–6 ms`) + `14` (`>6 ms`) in 2.5 s, `max_dt = 13.6 ms`, `66.6%` slots `< 450` RMS (dips to `5..370`).
  - `0x09/0x41` Rob Inform (`Tag 0x10=1`, `sig 0x57`, goggles-only): `838.8 sub/s`, `130` gaps (`3.5–6 ms`) in 2.5 s, `max_dt = 8.5 ms`, `85.5%` slots `< 450` RMS, hardcodes `20 MHz` (`0x100435bc`).
  - `0x09/0x41` Camp Freq (`Tag 0x11`, `sig 0x59`) & `0x09/0x47` Phy Check (`sig 0x53`): peak RMS `4,920` / `4,907` during scan windows, but remain in IDLE's alternating 1.5 s scan (`~30` gaps/0.5 s) + 1.5 s sleep (`sub=0` only every 3 ms).
  - `0x09/0x31` (`20 MHz` and `10 MHz`): confirmed no-op (ring remains in stock IDLE pattern).
- **Verdict:** Exhaustively confirms no stock, passive RX-only command on Goggles V2 can disable the locked `X1643` DSP's 3–4 ms RX pauses.
