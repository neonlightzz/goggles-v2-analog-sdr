# All-internal analog path: latency and resolution analysis

Status: corrected 2026-12-11 after re-verifying the hardware. **The requirement is
all-internal, no extra hardware.** That rules out AV-IN: the V2 has **no internal
5.8 GHz analog receiver**; the AV jack is an input for an external receiver.

## 0. What the two “methods” actually are

- **A — SDR internal receiver + DW-DMAC + NV12 display.** The only all-internal
  path. RF ring (`/dev/mem`, app base `0xFAD76780`) -> DW AXI DMAC -> cacheable
  DDR shadow -> software FM -> software line-locked decode -> NV12 plane.
- **B — AV-IN + ADV7280.** Requires an **external 5.8 GHz receiver feeding the AV
  jack**. Therefore **rejected** for this requirement. The stock AV-IN liveview
  also adds encode -> DMI -> ap1 decode (55–105 ms). The earlier “12 ms” was an
  optimistic **glass-to-glass estimate for B with an external receiver**, not an
  all-internal number and not measured. It does not apply here.

## 1. Verified hardware facts (this session)

| Item | Value | Evidence |
|---|---|---|
| CPU | **1.196 GHz**, one Cortex-A7 (`present=0`, `online=0`) | `clk_summary`: `acpu_pll/acpu_clk 1196000000`; `/proc/cpuinfo` |
| DSP | 1.378 GHz, RTOS/SDR side, not Linux-accessible | `dsp_pll 1378000000` |
| DDR | 598 MHz; media PLL 1.497 GHz; MIPI 1.258 GHz | `clk_summary` |
| GPU | **not exposed**: no `/dev/mali*`, `kgsl`, `devfreq` | `/dev`, `/sys/class/misc` |
| cpufreq/devfreq | **absent**; `acpu_pll` debugfs is read-only | `/sys/kernel/debug/clk/acpu_pll` |
| DMAC | 8-channel DW AXI, channel 2 free | `dma_probe` |
| Internal analog RX | **none**; AV jack is external input | dmesg/board, no ADV7280/tvp |
| VDI | id 0 -> ENODEV; ids 1–7 -> EINVAL (word 0 is not the id) | `vdi_probe` |
| Kernel module build | no headers/`Module.symvers` on device | `/lib/modules` has only .ko |

The DSPs are the RF modem; there is no public Linux compute API. GPU/DSP offload
is not available without reverse-engineering the RTOS.

## 2. Measured SDR pipeline costs

| Item | Value | Source |
|---|---:|---|
| FM 1x (10 MHz) | **25.6 us/line** live | live `PROF` |
| Measure/PLL | 1.6 us/line | live `PROF` |
| Render (540 px) | **22.9 us/line** | live `PROF` |
| NV12 blit | **13.2 us/line** | live `PROF` |
| Ring copy, live | **57.5 us/line** | live `PROF` |
| Display push (`-nosync`) | 0.59 ms p50, max 8.2 ms | live `PROF` |
| Push rate | 57.6/s | live `FSEC` |
| NTSC field / rows | 16.683 ms, 220 app rows (240 active) | `GEO_NTSC` |
| DMA 4 KB, channel 2 | 30–100 us (41–136 MB/s), variable with live ring | `dma_probe` |
| DMA 10x subframe 15 x 4 KB | **744 us**, 10/10 OK, 82.5 MB/s | `dma_probe TEST7` |
| DMA 20x one 8 KB line | **100–551 us** (variable) > 63.5 us line | `dma_probe TEST9` |
| DMA 8 KB 64-bit variant | 333–732 us, **worse** | `dma_probe TEST10` |
| Invalidate 128 KB | 50–100 us | `dma_probe TEST6` |

**Consequence:** one DMAC channel can shadow the **10 MHz** ring (15 x 4 KB =
60 KB per 1 ms subframe, 744 us < 1 ms), but **cannot** sustain 20 MHz (one 8 KB
line already takes 100–551 us vs a 63.5 us line period). 64-bit width did not
help. For 20 MHz you would need two channels, which is not worth it: 10 MHz
already carries 976 samples/line, enough for 720 px.

## 3. Latency of the all-internal path

With DMAC removing the copy:

```
FM 25.6 + measure 1.6 + render 22.9 + blit 13.2 = 63.3 us/line
```

- 220 lines: **13.9 ms** of the 16.683 ms field (83%).
- 240 lines: **15.2 ms** (91%).
- Without DMAC, `57.5 + 63.3 = 120.8 us/line`; 220 lines = **26.6 ms**,
  240 = **29.0 ms** — 1.6–1.7x oversubscribed. DMAC is mandatory for full field
  coverage.

End-to-end (glass-to-glass, all internal):

| Stage | Typical | Worst |
|---|---:|---:|
| Sample -> complete ring subframe | 1–2 ms | 3 ms |
| DMA handoff | 0.06 ms | 0.12 ms |
| Decode wait to push (push once per field) | ~7 ms | ~14 ms |
| Push | 0.6 ms | 8.2 ms |
| Panel scanout | 8.3 ms | 16.7 ms |
| Panel response | 1–2 ms | 3 ms |
| **Total** | **~19 ms** | **25–35 ms** |

The panel is the common floor. **12 ms is not achievable for a full 60i field**
on this path: the field decode alone is 13.9–15.2 ms, and the average scanout is
8.3 ms. A ~12 ms number is only possible with per-subframe push and a partial
field, or with the external AV-IN hardware (rejected). For reference, digital
air units are ~28–40 ms (O3) or ~20–30 ms (HDZero); the all-internal SDR at
~19 ms is already competitive.

## 4. Resolution ceiling

Full NTSC is 720x480; full PAL is 720x576. The 10 MHz ring has
`15.36 MSPS x 63.555 us = 976 samples/line`, so 720 px uses 74% of the line and
960 px uses 98% (no blanking margin). 1280/1920 are not representable.

Per-line budget for 240 lines / 16.683 ms = **69.5 us**:

```
fixed: FM 25.6 + measure 1.6 + blit 13.2 = 40.4 us
render budget = 29.1 us
```

| Target | Render needed | Per line | 240 lines | Verdict |
|---|---:|---:|---:|---|
| 540x480 60i | 22.9 us (current) | 63.3 us | **15.2 ms** | **fits now** |
| 720x480 60i | ~24 us (5–20% opt) | 64.4 us | 15.5 ms | **fits with NEON** |
| 960x480 60i | ~20 us (40% opt) | 60.4 us | 14.5 ms | marginal; front end/samples |
| 1280+ | — | — | — | impossible |

So the practical all-internal ceiling is **720x480 60i / 720x576 50i**, with
**540x480 60i available today** after the DMAC. 20 MHz oversampling does not
raise the horizontal ceiling; it only doubles DMA cost.

## 5. Why “direct RAM” alone cannot do full resolution

- The bottleneck is not RAM/DMA; it is the **single 1.196 GHz A7** doing FM +
  decode + upscale. At 720 px the render alone grows from 22.9 to ~30.5 us,
  putting 240 lines at 17.0 ms (2% over) before jitter.
- The app geometry is **220 rows**, not 240; full 480i needs 240 and a clean
  signal (`mok` is 30–70% at close VTX range, with ~12.5k `synch` failures).
- The SDR front end is a **modem front end** (8-bit I/Q, OFDM AGC/filters), not a
  CVBS decoder; SNR/group delay can limit 720 px.
- The VOP has **no usable hardware scaler** (`plane_scale_set` unsupported), so
  the 540->1080 upscale is software.
- `cacheflush` is unavailable (ret -1); DMA destinations must be invalidated via
  the ION `mem_sync` object. A 60 KB subframe invalidate is ~10–25 us and must be
  amortized once per subframe.

## 6. Best improvements, ranked

1. **DMAC 10 MHz shadow ring** (proven): 15 x 4 KB subframe in 744 us; removes
   57.5 us/line from the CPU; enables 540x480 60i now and 720x480 with NEON.
   Do **not** use one channel for 20 MHz.
2. **NEON/fixed-point render and FM**: target 720 px render <=24 us and FM
   <=20 us; this is the main lever for full horizontal resolution.
3. **Per-subframe display push** instead of per-field: cuts the average decode
   wait by ~6 ms; improves latency, not resolution.
4. **RT/IRQ tuning**: pin the app with `taskset`, use `SCHED_FIFO`, stop
   background services; recover CPU jitter. No kernel changes.
5. **Full 240-line weave** (`-sharp`) with robust sync: fixes vertical detail.
6. **Chroma at half horizontal** (luma 720, chroma 360): NV12 is already 4:2:0;
   avoid computing full-res U/V.
7. **Overclock only as a last resort**: `acpu_pll` is read-only via debugfs and
   there is no cpufreq; raising 1.196 -> 1.378/1.497 GHz requires raw PLL
   register writes via `/dev/mem` (or a module). Risk of instability/heat; test
   with a watchdog and revert. Expected gain 15–25%, enough for 720x480 margin,
   not for 960/1280.
8. **Kernel DMA module**: no headers/source on device; userspace DMAC already
   works. A kernel driver would reduce MMIO/poll overhead but not change the
   resolution ceiling. Low priority.
9. **GPU/DSP**: not exposed; no public compute API. Not viable.
10. **AV-IN / VDI**: external receiver only; rejected by the all-internal rule.

## 7. Decision matrix

| Option | All-internal | Latency | Quality | Risk | Verdict |
|---|---|---|---|---|---|
| SDR + DMAC 10x + NEON | **yes** | ~19 ms | 540x480 now, 720x480 later | low | **do this** |
| SDR + 20x + one DMAC | yes | unstable | no gain over 10x | high | no |
| SDR + two DMAC channels | yes | ~19 ms | same | medium | only if 20x needed |
| CPU PLL overclock | yes | ~16 ms | 720x480 easier | high | last resort |
| Kernel DMA driver | yes | ~19 ms | same | high build cost | not now |
| GPU/DSP offload | no exposure | — | — | very high | no |
| AV-IN / VDI | **no (external RX)** | stock 55–105 ms | 720x480 | low | rejected |

## 8. Corrections to earlier assumptions

- The VDI probe is **not** simply “ENODEV for everything”: id 0 returns ENODEV,
  ids 1–7 return EINVAL because word 0 is a filter, not the source id. The
  userspace VDI control path remains unusable for raw frames, and the AV source
  is external anyway.
- “12 ms” was the optimistic **external AV-IN** glass-to-glass estimate
  (including receiver and panel), not an all-internal figure and not measured.
- The goggles have **no internal analog receiver**; the internal RF is the
  SDR/OcuSync chain. The only all-internal analog feed is the SDR ring.

## 9. Immediate next test

Integrate the proven 10 MHz shadow ring into `sdr_analog_live.c`:

- Allocate a 3-subframe (180 KB) ION shadow; DMA each completed 10 MHz subframe
  (15 x 4 KB) with a fresh LLI chain, 744 us per subframe.
- Point the tracker at the cacheable shadow; invalidate the subframe once after
  DMA; process subframe N-1 while DMA copies N.
- Log `t_snap` -> decode -> push and the copy time; target copy <10 us/line and
  220/240 lines per field.
- Keep the NV12 display path unchanged.

This is the only route to an all-internal, no-extra-hardware, 60i feed on this
hardware.
