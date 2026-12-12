#!/usr/bin/env python3
"""Standards-accurate PAL/NTSC composite-video test signal generator.

This is the reference source for the Pluto transmitter and for offline tests.  It
builds each sample from continuous time (line = floor(t*fH)), so a frame has the
exact fractional samples-per-line of the standard instead of rounding every line
to an integer.  At 15.36 MSPS:

  PAL  625 lines * 64.00 us          = 614400 samples
  NTSC 525 lines * 63.555555... us   = 512512 samples

The NTSC line rate is 2*fSC/455 = 15734.265734... Hz, i.e. 976.21333 samples at
15.36 MSPS.  Treating it as 976.6 (or rounding to 976 *every line*) is a timing
error large enough to test the wrong thing when validating line acquisition.

Only the receiver is safety-critical; this module just creates baseband I/Q.
"""
from __future__ import annotations

from dataclasses import dataclass
from fractions import Fraction
import argparse
import sys

import numpy as np

NTSC_FSC = Fraction(315_000_000, 88)          # 3.579545454... MHz
PAL_FSC = Fraction(4_433_618_75, 100)         # 4.43361875 MHz


@dataclass(frozen=True)
class Standard:
    name: str
    lines: int
    fps: Fraction
    line_samples: Fraction
    burst_hz: Fraction
    # Inclusive line ranges with visible picture.  Line numbers are 1-based.
    active: tuple[tuple[int, int], ...]
    # Lines whose first/second half carry the field V-sync pattern expected by
    # the goggles' decoder.  NTSC uses a broad serrated pulse (level low), PAL
    # uses the half-line A/B pattern.
    v_a: int
    v_b: int
    broad_v: bool

    @property
    def line_rate(self) -> Fraction:
        return self.fps * self.lines

    @property
    def frame_samples(self) -> int:
        value = 15_360_000 / self.fps
        if value.denominator != 1:
            raise ValueError(f"{self.name}: non-integer frame at 15.36 MSPS: {value}")
        return int(value)

    def sample_of_line(self, line0: int) -> Fraction:
        """Absolute sample position of a 0-based frame line start."""
        return line0 * self.line_samples

    @property
    def hz(self) -> float:
        return float(self.line_rate)


def _std(name: str) -> Standard:
    if name.lower() == "ntsc":
        # 525/59.94 is exactly 30000/1001. The composite frame is exactly
        # 512512 samples at 15.36 MSPS.
        return Standard(
            name="NTSC",
            lines=525,
            fps=Fraction(30_000, 1001),
            line_samples=Fraction(512_512, 525),
            burst_hz=NTSC_FSC,
            active=((22, 261), (285, 524)),
            v_a=3,
            v_b=263,
            broad_v=True,
        )
    if name.lower() == "pal":
        return Standard(
            name="PAL",
            lines=625,
            fps=Fraction(25, 1),
            line_samples=Fraction(614_400, 625),
            burst_hz=PAL_FSC,
            active=((25, 311), (339, 625)),
            v_a=3,
            v_b=313,
            broad_v=False,
        )
    raise ValueError(f"unknown standard {name!r} (use PAL or NTSC)")


PAL = _std("pal")
NTSC = _std("ntsc")
STANDARDS = {s.name.lower(): s for s in (PAL, NTSC)}

# Eight descending luma steps make geometry/coverage measurable, with standard
# B-Y / R-Y colour components on the same bars.
BAR_Y = np.array([0.75, 0.65, 0.55, 0.45, 0.35, 0.25, 0.15, 0.05], np.float32)
BAR_U = np.array([0.0, -0.327, 0.110, -0.217, 0.217, -0.110, 0.327, 0.0], np.float32)
BAR_V = np.array([0.0, 0.075, -0.386, -0.386, 0.386, 0.461, -0.075, 0.0], np.float32)

# The decoder anchors a line at the h-sync leading edge. Put that edge at t=0
# of the line (standard CVBS timing), then 4.7 us sync, back porch/burst, and
# active video from ~10.5 us after the edge. Starting sync at 1.65 us made the
# decoder's back-porch window sample active picture and inflated sync_h.
H_SYNC_START_US = 0.0
H_SYNC_END_US = 4.7
ACTIVE_START_US = 10.5
ACTIVE_END_US = 62.5
BLANK = 0.30


def _bar_values(x: np.ndarray, active_lo: float, active_hi: float):
    """Return Y/U/V for a horizontal position in samples."""
    span = max(active_hi - active_lo, 1.0)
    pos = np.clip((x - active_lo) / span, 0.0, 0.999999)
    idx = np.minimum((pos * 8).astype(np.int32), 7)
    return BAR_Y[idx], BAR_U[idx], BAR_V[idx]


def build_frame(
    standard: str | Standard = "pal",
    fs: float = 15.36e6,
    pattern: str = "bars",
    frame_index: int = 0,
    chroma: bool = True,
) -> np.ndarray:
    """Build one composite-video frame as float32, levels in [0, 1].

    The returned length is ``standard.frame_samples`` when fs is 15.36 MSPS.
    Fractional line boundaries alternate 976/977 samples for NTSC; no line is
    forced to an integer length.
    """
    st = standard if isinstance(standard, Standard) else STANDARDS[standard.lower()]
    if fs != 15.36e6:
        # Keep the same time base; the caller must handle a different length.
        pass
    n_total = int(round(float(st.frame_samples) * fs / 15.36e6))
    out = np.full(n_total, BLANK, np.float32)
    line_samples = float(st.line_samples) * fs / 15.36e6
    line_pos = np.arange(n_total, dtype=np.float64) / line_samples
    line = np.minimum(np.floor(line_pos).astype(np.int64), st.lines - 1)
    line_phase = (line_pos - line) * line_samples  # samples into the line
    u = line_phase / fs * 1e6                     # us into the line

    # H sync on every line, including VBI.  The broad/serrated vertical pulse
    # replaces it on the field-sync lines below.
    out[(u >= H_SYNC_START_US) & (u < H_SYNC_END_US)] = 0.0

    # Burst follows the 4.7 us sync pulse and its back porch; it must not overlap
    # the sync tip. The decoder correlates burst samples 5.7-7.8 us after the edge.
    burst_lo = 5.7
    burst_hi = 7.8 if st.name == "NTSC" else 7.9
    bmask = (u >= burst_lo) & (u < burst_hi)
    if bmask.any():
        t = np.arange(n_total, dtype=np.float64) / fs
        bph = np.zeros(n_total, np.float64)
        if st.name == "PAL":
            # PAL swings +-45 degrees on alternate lines.
            bph = np.where(line & 1, np.pi / 4, -np.pi / 4)
        out[bmask] = BLANK + 0.15 * np.sin(2 * np.pi * float(st.burst_hz) * t[bmask] + bph[bmask])

    active_lo = ACTIVE_START_US * fs / 1e6
    active_hi = ACTIVE_END_US * fs / 1e6
    for first, last in st.active:
        m = ((line >= first - 1) & (line <= last - 1) &
             (u >= ACTIVE_START_US) & (u < ACTIVE_END_US))
        if not m.any():
            continue
        x = np.flatnonzero(m)
        xs = line_phase[x]
        y, uu, vv = _bar_values(xs, active_lo, active_hi)
        if pattern == "ramp":
            y = np.linspace(0.05, 0.95, x.size, dtype=np.float32)
            uu = np.zeros_like(y)
            vv = np.zeros_like(y)
        elif pattern == "gray":
            y = np.full(x.size, 0.55, np.float32)
            uu = np.zeros_like(y)
            vv = np.zeros_like(y)
        elif pattern not in ("bars", "motion"):
            raise ValueError(f"unknown pattern {pattern!r}")
        val = BLANK + 0.70 * y
        if chroma and pattern == "bars":
            t = x.astype(np.float64) / fs
            car = 2 * np.pi * float(st.burst_hz) * t
            # Keep composite within 0..1 while retaining recognizable bars.
            val = val + 0.50 * (uu * np.sin(car) + vv * np.cos(car))
        # A moving white block makes latency and field order visible.
        if pattern == "motion":
            y = np.full(x.size, 0.30, np.float32)
            uu = np.zeros_like(y)
            vv = np.zeros_like(y)
            pos = (frame_index * 0.07) % 1.0
            xlo = ACTIVE_START_US + (ACTIVE_END_US - ACTIVE_START_US) * pos
            xhi = xlo + 4.0
            xus = xs / fs * 1e6
            blk = (xus >= xlo) & (xus < xhi)
            y[blk] = 0.95
            val = BLANK + 0.70 * y
        out[x] = np.clip(val, 0.0, 1.0)

    # Vertical sync.  NTSC has three broad (mostly-low) serrated lines per
    # field; PAL uses A/B half-line patterns. Three lines matter for acquisition:
    # a decoder that alternates processed lines must still see at least one.
    vl = ((st.v_a, st.v_a + 1, st.v_a + 2, st.v_b, st.v_b + 1, st.v_b + 2)
          if st.broad_v else (st.v_a, st.v_b))
    for vline in vl:
        m = line == vline - 1
        if not m.any():
            continue
        if st.broad_v:
            out[m] = 0.0
            # Serration notches across the broad field-sync line.
            uu = u[m]
            for k in np.arange(4.7, 63.0, 4.7):
                notch = (uu >= k) & (uu < k + 1.0)
                out[np.flatnonzero(m)[notch]] = BLANK
        else:
            # Broad half-line: first half low for A, second half low for B.
            out[m & (u < 32.0)] = 0.0 if vline == st.v_a else BLANK
            out[m & (u >= 32.0)] = BLANK if vline == st.v_a else 0.0
    return out


def frame_to_iq(
    frame: np.ndarray,
    fs: float = 15.36e6,
    deviation_hz: float = 1.0e6,
    amplitude: int = 12000,
    invert: bool = False,
) -> np.ndarray:
    """FM-modulate composite video and return interleaved little-endian int16 I/Q."""
    if frame.dtype != np.float32:
        frame = frame.astype(np.float32)
    # Standard negative modulation: sync tip is the negative deviation.
    fm = -deviation_hz + 2.0 * deviation_hz * frame
    sign = -1.0 if invert else 1.0
    phase = np.cumsum(sign * 2 * np.pi * fm / fs)
    iq = amplitude * np.exp(1j * phase)
    raw = np.empty(2 * iq.size, dtype="<i2")
    raw[0::2] = np.clip(iq.real, -32767, 32767).astype("<i2")
    raw[1::2] = np.clip(iq.imag, -32767, 32767).astype("<i2")
    return raw


def add_noise(iq: np.ndarray, fs: float, carrier_snr_db: float | None, seed: int = 1) -> np.ndarray:
    """Add complex Gaussian noise at the requested in-band SNR, int16-safe."""
    if carrier_snr_db is None:
        return iq
    rng = np.random.default_rng(seed)
    z = iq[0::2].astype(np.float32) + 1j * iq[1::2].astype(np.float32)
    p = np.mean(np.abs(z) ** 2)
    sigma = np.sqrt(p / (2 * 10 ** (carrier_snr_db / 10.0)))
    z = z + sigma * (rng.standard_normal(z.size) + 1j * rng.standard_normal(z.size))
    out = np.empty(2 * z.size, dtype="<i2")
    out[0::2] = np.clip(z.real, -32767, 32767).astype("<i2")
    out[1::2] = np.clip(z.imag, -32767, 32767).astype("<i2")
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("standard", nargs="?", default="pal", choices=("pal", "ntsc"))
    ap.add_argument("--fs", type=float, default=15.36e6)
    ap.add_argument("--pattern", default="bars", choices=("bars", "gray", "ramp", "motion"))
    ap.add_argument("--frame", type=int, default=0)
    ap.add_argument("--no-chroma", action="store_true")
    ap.add_argument("--deviation", type=float, default=1e6)
    ap.add_argument("--amplitude", type=int, default=12000)
    ap.add_argument("--invert", action="store_true")
    ap.add_argument("--noise-db", type=float)
    ap.add_argument("-o", "--output", help="write raw interleaved int16 I/Q")
    a = ap.parse_args(argv)
    st = STANDARDS[a.standard]
    f = build_frame(st, a.fs, a.pattern, a.frame, not a.no_chroma)
    iq = frame_to_iq(f, a.fs, a.deviation, a.amplitude, a.invert)
    if a.noise_db is not None:
        iq = add_noise(iq, a.fs, a.noise_db)
    print(f"{st.name}: {st.lines} lines @ {float(st.line_rate):.6f} Hz, "
          f"{float(st.line_samples):.9f} samples/line, {f.size} samples/frame")
    print(f"root-mean-square={np.sqrt(np.mean(f.astype(np.float64) ** 2)):.4f} "
          f"min={f.min():.3f} max={f.max():.3f}")
    if a.output:
        iq.tofile(a.output)
        print(f"wrote {a.output}: {iq.nbytes} bytes")
    else:
        print("dry run (use -o FILE to write I/Q)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
