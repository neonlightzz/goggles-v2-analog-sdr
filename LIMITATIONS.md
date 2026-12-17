# Hardware & Architecture Limitations (DJI FPV Goggles V2)

This project proves that the stock DJI FPV Goggles V2 can receive and display live 5.8 GHz PAL/NTSC analog video **100% in software and RAM** with zero hardware modifications. However, several **hardware-level constraints** prevent this passive Linux-side SDR from matching a dedicated analog VRX module (or Goggles 3's Tinkerglass/Sparrow2 mod) for fast FPV flying.

This document summarizes every measured hardware bottleneck so testers know what to expect and contributors do not waste time on dead ends.

---

## 1. Radio TDMA RX Pauses (~3–4 ms holes every 15–25 ms) — Primary Visual Limit

The goggles' internal radio runs DJI's proprietary digital TDMA schedule inside the CEVA DSP even in passive Watch Mode (`0x09/0x41`):

- **Measured behavior:** The radio streams raw 30.72 MSPS I/Q for **~15 ms**, then pauses DMA completely for **~3–4 ms** (~4.0 ms median, 1.6–7.4 ms range), and resumes at slot 0.
- **Why digital Vista looks spotless while analog tears:** Digital Air Units/Vista are synchronized to this exact TDMA schedule — they burst compressed H.264 packets during the 15 ms RX window and stop during the 3–4 ms TX/turnaround slot, so the hardware video decoder outputs complete 60/120 FPS frames. An analog VTX broadcasts scanlines continuously with no packets or retries, so every 3–4 ms pause drops **~47–62 consecutive TV lines** (~130–170 LCD pixels tall on the 810p panel).
- **Idle-slot amplitude drops:** During pauses/idle windows, ring I/Q amplitude drops from `rms ~4,500–5,500` down to `rms ~70–370`. Without RF squelch (`-squelch 450` in `-steady`), the FM demodulator decodes that idle static straight onto the screen as noisy horizontal bands.
- **Dual-chain check:** Both RX antenna rings (`0xFAD76780` and `0xFADD0780`) pause in **exact lockstep**, so the second antenna cannot fill the 3–4 ms holes (though it can help with multipath/clipping diversity).

**Impact:** On still or slow-moving scenes, `-steady` hides holes cleanly. On fast FPV motion, missing ~47-line bands inevitably lag by 1–2 fields (20–40 ms) behind the rest of the frame, producing visible horizontal tearing/blocks.

---

## 2. Locked CEVA Radio DSP (TrustZone `TZASC` + Signed Secure Boot)

Why can't we replace the radio schedule directly on the DSP — the way **Tinkerglass / `AnalG3N`** does on the **DJI Goggles 3**?

| | DJI Goggles 3 (Tinkerglass) | DJI FPV Goggles V2 (this repo) |
|---|---|---|
| **Main SoC** | Unisoc multi-core | DJI `Pigeon` (`P1`), **1× Cortex-A7** visible to Linux |
| **Radio processor** | Separate **Sparrow2** companion chip (ARM Cortex-M7) | Integrated **CEVA DSP** on the same die |
| **DSP access from Linux** | Host can load custom analog firmware into Sparrow2 RAM (on fw `01.00.1600`) | Blocked in silicon by **ARM TrustZone (`TZASC`)** + signed Secure Boot |
| **Analog RX path** | Runs directly on radio chip (continuous 4-antenna MRC, 0 holes) | Linux CPU passively reads stock diagnostic I/Q ring (`0xFAD76780`) |

Root access via Butter/WTFOS unlocks **Android/Linux Non-Secure World only**. Writing to `TZASC`-protected DSP ranges (`0x10000000–0x101FFFFF`, `0x12300000–0x12FFFFFF`, `0x3F600000–0x3FBFFFFF`) causes an immediate hardware fault/panic, and tampering with Secure Boot / bootloader partitions carries a permanent hard-brick risk (no public EDL/unbrick tool exists for the `Pigeon` SoC).

---

## 3. Single-Core Menu CPU & Display Bus Limits

- **One Cortex-A7 core, no `cpufreq`:** `/sys/devices/system/cpu/present` is `0`. All ring tracking, FM demodulation, sync/burst PLL, color decoding, scaling, and framebuffer writes share one ~1.2 GHz in-order core against a `64.0 µs` (PAL) / `63.55 µs` (NTSC) line period.
- **Uncached `/dev/mem` reads:** Reading the RF ring via `/dev/mem` costs `~57–62 µs/line` at 20 MHz (`~28 µs` at 10 MHz) — nearly the entire line budget before demodulation even begins.
  - Workaround 1 (`-shadow`): DW AXI DMAC ch2 copies 10 MHz `0x66` scan slots into cached ION (`~1.7–4.7 µs/line` CPU), but cannot keep up with 20 MHz Watch Mode and suffers `0x66` scan restart stalls.
  - Workaround 2 (`-kmod /dev/sdrring`, optional RAM-only module): cached read-only ring mapping + `DCIMVAC` cuts 20 MHz copy to `~1.8 µs/line` (`~68–72 µs/line` without live blit), bringing decode right to the PAL/NTSC real-time edge — still leaving zero headroom for full-screen live blitting on every line.
- **Display plane (`1440×810` fixed, no HW scaler, broken `ion_custom_sync`):**
  - The VOP plane rejects smaller descriptors and has no working hardware scaler, so `540×288/240 → 1080×810` upscaling must run on the CPU.
  - Cached ION framebuffer writes saturate at `~334 MB/s` (~10–14 ms for a full `1080×810` RGBA frame).
  - `duss_hal_mem_sync` fails with `ion_custom_sync failed -1` on this firmware (`01.00.0606`), leaving dirty 64-byte Cortex-A7 cache lines visible as horizontal dashes (especially noticeable in NV12 `-yuv` mode). `-steady` mitigates this in RGBA via a `768 KB` L2 eviction read pass before `disp_push`, at the cost of `~0.4 ms/frame`.
  - Double-buffered `-async` pushes produced a visible ~5 Hz panel pulse and preempted the single-core line PLL.

---

## 4. RF Front-End Quirks (Modem RFIC, Not an Analog Tuner)

- **Tuning range:** Passive Watch Mode tunes **`5270–5924 MHz`**, covering **47 of 48** standard 5.8 GHz analog FPV channels (`L1–L8`, `R1–R8`, `A1–A8`, `B1–B8`, `F1–F8`, `E1–E7`). Only **`E8` (`5945 MHz`)** is outside the RFIC range.
- **Zero-IF DC notch (`0 Hz`):** Because the RF front end is a Zero-IF digital modem receiver with an analog DC-offset cancellation notch around baseband `0 Hz`, tuning dead-center on an analog VTX can sweep mid-gray video across `0 Hz` and produce false red/orange contours. Tuning **`-1 MHz` below** the VTX center (`-f <MHz-1>`) shifts active video clear of the DC notch.
- **Wideband OFDM AGC:** The stock AGC targets OFDM bursts rather than constant-envelope FM, so very close VTXs can clip one antenna chain while the other stays clean, and weak/fading signals can swing amplitude abruptly.

---

## 5. Practical Verdict

- **What works well:**
  - Bench/still viewing, VTX channel verification, camera focus checks, and proof-of-concept analog reception completely in RAM with zero external hardware.
  - `-steady` produces clean, smooth, readable full-screen `1080×810` color frames (~25 FPS PAL / ~30 FPS NTSC) on still or slow-moving scenes.
- **What does NOT replace hardware:**
  - Fast FPV freestyle/racing flying. Because of the locked DSP's ~3–4 ms RX pauses and single-core CPU ceiling, live motion will always lag behind a real analog receiver.
  - Unlike Goggles 3, the **Goggles V2 already has a native AV-IN jack** — for zero-latency, zero-tearing flight video, a compact external analog VRX into AV-IN remains the practical solution.

---

## 6. Where Contributors Can Still Push Further

If you want to experiment on top of this POC (keeping everything 100% RAM-only and receive-only):

1. **Automatic dual-antenna diversity:** Both RX chains (`0xFAD76780` and `0xFADD0780`) already stream live in lockstep. Switching per-line/per-field to whichever chain has stronger RMS or zero clipping (`-chain 0|1` is already plumbed) would improve weak-signal & close-range reliability.
2. **Live NTSC `-steady` & `-shadow` tuning:** `-steady` has been verified live on PAL (288p) and wired for full 240-row NTSC (`GEO_NTSC_NATIVE`, ~30 FPS); live NTSC VTX tuning (`-squelch`, `-budget`, `-shadow` combo) is open for testing.
3. **Faster display / lower-overhead scaling:** Finding a clean uncached/WC ION flag or display format that avoids both the `40 µs/line` uncached RGBA penalty and NV12's cache-line dashes.
4. **USB RNDIS offload to a phone or laptop:** The goggles can already stream 100% of radio slots over USB RNDIS UDP (`~2 ms` link latency, `~5.9 MB/s` half-rate), letting an external CPU perform full broadcast-grade decoding without the Cortex-A7 bottleneck.
