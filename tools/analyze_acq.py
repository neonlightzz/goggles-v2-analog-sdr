#!/usr/bin/env python3
"""Analyse a -dumpacq capture from the goggles and report the real signal.

    python tools/analyze_acq.py acq.bin [--slots 4]

The file is raw little-endian int16 FM-demodulated video: 15344 samples per 1 ms
slot. It tells you, without trusting the decoder:

  * whether anything is actually transmitting (white noise => corr ~0, std ~18k)
  * the true line period, from the sync-pulse spacing and the autocorrelation peak
  * whether that period is PAL (983.04) or NTSC (976.213) samples at 15.36 MSPS
"""
import sys
import numpy as np

SLOT = 15344
FS = 15.36e6  # decimated sample rate the decoder assumes


def report(path, slot_no=1):
    a = np.fromfile(path, dtype=np.int16).astype(np.float64)
    n = len(a) // SLOT
    if n == 0:
        print(f"{path}: too short ({len(a)} samples)")
        return
    s = a[slot_no * SLOT:(slot_no + 1) * SLOT]
    corr = np.corrcoef(s[:-1], s[1:])[0, 1]
    print(f"{path}: {n} slots, std={s.std():.0f}, lag1_corr={corr:+.3f}")
    if abs(corr) < 0.3:
        print("  -> NO SIGNAL (white noise). Correlate against a real VTX first.")
        return

    # sync pulses are the deepest minima; use the 2nd percentile as the tip
    sm = np.convolve(s, np.ones(4) / 4, mode="same")
    tip = np.percentile(sm, 2)
    black = np.median(sm)
    thr = (tip + black) / 2
    below = sm < thr
    edges = np.where((~below[:-1]) & below[1:])[0]
    d = np.diff(edges)
    d = d[(d > 0.9 * 900) & (d < 1.1 * 1100)]
    if len(d) >= 2:
        print(f"  sync spacing: median {np.median(d):.1f} samples, std {d.std():.2f}, n={len(d)}")
    else:
        print(f"  sync spacing: not found ({len(edges)} edges, {len(d)} plausible gaps)")

    x = s - s.mean()
    ac = np.correlate(x, x, mode="full")[len(x) - 1:]
    lo, hi = 940, 1020
    seg = ac[lo:hi]
    pk = lo + int(np.argmax(seg))
    y0, y1, y2 = ac[pk - 1], ac[pk], ac[pk + 1]
    delta = 0.5 * (y0 - y2) / (y0 - 2 * y1 + y2) if (y0 - 2 * y1 + y2) != 0 else 0.0
    period = pk + delta
    print(f"  autocorr period: {period:.2f} samples = {period / FS * 1e6:.3f} us = {FS / period:.1f} Hz line rate")
    for name, ref in (("PAL", 983.04), ("NTSC", 976.213333333333)):
        print(f"    vs {name:4s} ({ref:.2f}): {(period - ref) / ref * 100:+.2f}%")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    slots = 1
    if "--slots" in sys.argv:
        slots = int(sys.argv[sys.argv.index("--slots") + 1])
    for k in range(slots):
        report(sys.argv[1], k)
