# DMA shadow ring — removing the uncached-copy bottleneck

Status: implemented as an opt-in mode (`-shadow`), measured on the goggles with the
VTX off (so per-line CPU costs are valid; decode-quality numbers need a live VTX).
See also `LATENCY_ANALYSIS.md` and `FINDINGS.md`.

## The problem

The RF ring lives in uncached device memory at `0xFAD76780`. Reading one line out of
it dominates the per-line budget:

| Capture | Bytes / line window | CPU copy |
|---|---|---|
| 20 MHz watch (`-W`) | ~8.5 KB | **57.5 µs** |
| 10 MHz scan | ~4.2 KB | **28.0 µs** |

Against a 63.5 µs NTSC line that alone is most of the budget, so only ~half of the
lines can be decoded. Prefetch hints and zero-copy (reading the ring inside the NEON
loop) were already measured as dead ends.

## What the hardware actually supports (measured this session)

- **DW AXI DMAC channel 2 is idle** (`/sys/class/dma/dma0chan*/in_use = 0`). A chain of
  15 × 4 KB (one 10 MHz 1 ms subframe, 60 KB) runs in **687–841 µs** (73–89 MB/s),
  which fits inside the 1 ms slot.
- **At 20 MHz it does not fit**: 240 KB/ms needs ~3 ms with one channel. Two channels
  still fall short; only a selective-line copy would work at 20 MHz.
- **A HAL ION allocation with flags `0x17` is CPU-cacheable.** Reading 60 KB takes
  **~10 µs** (raw fd map) / ~23 µs (HAL map) instead of ~290 µs when the buffer is
  mapped non-cacheable. Earlier shadow experiments used flags `0x1`, which the HAL
  maps uncached — that is why the idea previously looked weak.
- **Coherency**: `mem_sync` direction is non-obvious — **`dir=1` cleans *and*
  invalidates; `dir=2` does not invalidate.** The cheap correct scheme is two
  *pre-DMA* **range** syncs with
  `duss_hal_mem_sync_ext(mem, 1, offset, size)`: the LLI range (~1 KB) and the
  destination slot (60 KB, ~8 µs). No post-DMA sync is needed. Syncing the whole
  250 KB shadow instead evicts the other slots and raises the copy from 1.8 to
  7.0 µs/line. The raw `__ARM_NR_cacheflush` was not reliable for this VMA.
- `duss_hal_mem_get_phys_addr` gives the physical address the DMAC needs.

## Design

```
 RF ring (uncached, 3 x 60 KB slots)
        │  DMAC ch2, 15 x 4 KB chain, ~0.7–0.85 ms per completed subframe
        ▼
 4-slot shadow in cacheable ION (240 KB) + LLI scratch   ← CPU reads at cache speed
        │  trk_copy: ~4.7 us/line (was 28–57 us)
        ▼
 FM (NEON) → measure/PLL → render → NV12 blit → plane
```

- A subframe is copied when the tracker sees its slot complete. With four slots the
  decoder may run up to ~4 ms behind; the source ring slot is still valid for ~2 ms
  after the copy starts, so the race is safe.
- **Two-half copy (lower latency):** the `0x6000` marker is written 400 µs into a
  slot, so the first 24 KB are guaranteed written then. The engine issues those at the
  marker and the remaining 36 KB at completion, on the same channel (full-copy
  fallback for the ~1 % missed startups). Measured ready latency **1520 → 1234 µs**
  (~286 µs lower) with equal/better byte checks; `-shfull` forces the old path.
- `sh_start`/`sh_program` invalidate the destination slot before filling it, so a
  lagging reader can never see a torn frame.
- **Fallback:** if a requested subframe is not yet in a shadow slot, `trk_copy` reads
  the live ring instead of failing. A DMA hiccup therefore degrades bandwidth, never
  the picture. The existing `trk_intact` check rejects an overwritten ring slot.
- **Direct decode:** when the whole line window lies inside one shadow slot (the
  common case; ~93 % of lines), the FM kernel reads the cached slot directly, saving
  the last copy. Only windows that cross a slot boundary are copied. A start-up
  self-test compares FM from the direct pointer against a copied buffer and must
  report `fm direct=OK`; the guard also keeps the kernel's ~48–96 byte over-read
  inside the slot.
- The DMA is only programmed after a self-test (pattern copy between two shadow slots)
  passes; if `/dev/mem` or the DMAC cannot be mapped the mode silently falls back to
  the normal path.

## Measured (VTX off, 10 MHz scan, NTSC, 8 s runs)

A/B on the same idle ring, same binary:

| per line | direct ring | `-shadow` |
|---|---:|---:|
| copy | 28.0 µs | **1.5–4.7 µs** |
| FM | 24–31 µs | 24–29 µs |
| measure / PLL | 1.2 µs | 1.2–1.5 µs |
| render | 22–23 µs | 22–24 µs |
| NV12 blit | 12–15 µs | 12–13 µs |
| **total** | **~99 µs** | **~65 µs** |

DMA health over 8–30 s: `starts≈done`, `err=0`, spot-check `193–196/199` copies byte
identical to the ring. The shadow self-test reports `dma=OK verify=OK fm direct=OK`.

The remaining ~65 µs is essentially the 63.5 µs NTSC line. On the idle ring ~30 % of
lines "lock" (noise), which inflates re-acquire/fallback; with a live VTX holding lock
the fallback rate should be much lower. The next step is a live-VTX run to confirm
full-field coverage, then micro-tune render/FM if needed.

## Usage

`-shadow` implies 10 MHz scan mode (`0x66`), because watch mode is fixed at 20 MHz:

```sh
/tmp/run_analog.sh -F -shadow -yuv -nosync -ntsc -c 8
```

It is opt-in: the default `-F -W` watch path is unchanged, and the mode needs about
0.5 MB of RAM for the shadow + LLI.

## Safety

RAM only, receive only. The DMAC is programmed on its idle channel to read the RF ring
and write **only our own ION buffer**; nothing is flashed. The channel is disabled on
exit, and the normal restore path is untouched.
