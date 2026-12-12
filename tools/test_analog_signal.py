#!/usr/bin/env python3
"""Offline regression tests for the synthetic PAL/NTSC reference source.

Run from the repository root:

    python -m unittest tools.test_analog_signal -v
    python -m unittest discover -s tools -p 'test_*.py' -v
"""
import unittest

import numpy as np

from tools.analog_signal import (
    BLANK,
    H_SYNC_END_US,
    H_SYNC_START_US,
    NTSC,
    PAL,
    add_noise,
    build_frame,
    frame_to_iq,
)


class StandardTimingTests(unittest.TestCase):
    def test_ntsc_exact_sample_geometry(self):
        self.assertEqual(NTSC.frame_samples, 512512)
        self.assertAlmostEqual(float(NTSC.line_samples), 976.2133333333333, places=9)
        self.assertAlmostEqual(float(NTSC.line_rate), 15734.265734265735, places=6)
        frame = build_frame("ntsc")
        self.assertEqual(frame.size, 512512)

    def test_pal_exact_sample_geometry(self):
        self.assertEqual(PAL.frame_samples, 614400)
        self.assertEqual(float(PAL.line_samples), 983.04)
        self.assertEqual(float(PAL.line_rate), 15625.0)
        frame = build_frame("pal")
        self.assertEqual(frame.size, 614400)

    def test_ntsc_line_boundaries_alternate_not_constant_976(self):
        # With the old per-line round() every line was 976 samples.  The correct
        # stream alternates 976/977 and averages 976.2133.
        starts = np.round(np.arange(525) * float(NTSC.line_samples)).astype(np.int64)
        lengths = np.diff(np.append(starts, NTSC.frame_samples))
        self.assertEqual(lengths.dtype, np.int64)
        self.assertEqual(int(lengths.min()), 976)
        self.assertEqual(int(lengths.max()), 977)
        self.assertEqual(lengths[0], 976)
        self.assertEqual(lengths[2], 977)
        self.assertAlmostEqual(lengths.mean(), 976.2133333333333, places=9)

    def test_pal_line_boundaries_are_integer_983_or_984(self):
        starts = np.round(np.arange(625) * float(PAL.line_samples)).astype(np.int64)
        lengths = np.diff(np.append(starts, PAL.frame_samples))
        self.assertEqual(int(lengths.min()), 983)
        self.assertEqual(int(lengths.max()), 984)
        self.assertEqual(lengths.sum(), PAL.frame_samples)


class WaveformTests(unittest.TestCase):
    def test_hsync_width_and_spacing(self):
        for std in (NTSC, PAL):
            frame = build_frame(std, pattern="gray", chroma=False)
            lo = np.flatnonzero(frame < 1e-6)
            self.assertGreater(lo.size, 0)
            # Collapse runs; every h-sync line contributes one low run.
            breaks = np.flatnonzero(np.diff(lo) > 1)
            starts = np.r_[lo[0], lo[breaks + 1]]
            ends = np.r_[lo[breaks], lo[-1]]
            # Ignore the V-sync lines, whose low run is intentionally long.
            widths = ends - starts + 1
            normal = (widths > 60) & (widths < 85)
            self.assertGreater(normal.sum(), std.lines - 20)
            self.assertAlmostEqual(float(np.median(widths[normal])),
                                   (H_SYNC_END_US - H_SYNC_START_US) * 15.36, delta=1.0)
            diffs = np.diff(starts[normal])
            self.assertAlmostEqual(float(np.median(diffs)), float(std.line_samples), delta=1.0)

    def test_active_video_starts_after_sync_edge(self):
        # The decoder's back-porch window is 8-10.5 us after the h-sync edge;
        # it must be blank, not active picture.
        for std in (NTSC, PAL):
            frame = build_frame(std, pattern="bars", chroma=False)
            first, _ = std.active[0]
            base = int((first - 1) * float(std.line_samples))
            x = np.arange(int(8.0 * 15.36), int(10.4 * 15.36))
            self.assertLess(float(np.max(frame[base + x])), 0.31)
            active = frame[base + int(11 * 15.36):base + int(60 * 15.36)]
            self.assertGreater(float(active.mean()), 0.3)

    def test_ntsc_broad_field_sync_is_low(self):
        frame = build_frame("ntsc", pattern="gray", chroma=False)
        line = 3 - 1
        a = int(line * float(NTSC.line_samples)) + 30
        b = int((line + 1) * float(NTSC.line_samples)) - 30
        self.assertLess(float(frame[a:b].mean()), 0.12)

    def test_pal_half_line_field_sync_alternates(self):
        frame = build_frame("pal", pattern="gray", chroma=False)
        L = int(PAL.line_samples)
        a = int(3 - 1) * L
        b = int(313 - 1) * L
        self.assertLess(float(frame[a:a + L // 2].mean()), 0.12)
        self.assertGreater(float(frame[a + L // 2:a + L].mean()), 0.22)
        self.assertGreater(float(frame[b:b + L // 2].mean()), 0.22)
        self.assertLess(float(frame[b + L // 2:b + L].mean()), 0.12)

    def test_active_window_is_modulated(self):
        for std in (NTSC, PAL):
            frame = build_frame(std, pattern="gray", chroma=False)
            for first, _last in std.active:
                base = int((first - 1) * float(std.line_samples))
                line = frame[base:base + int(float(std.line_samples))]
                active = line[int(10.5 * 15.36):int(62.5 * 15.36)]
                sync = line[int(0.5 * 15.36):int(4.2 * 15.36)]
                self.assertGreater(float(active.mean()), 0.6)
                self.assertLess(float(sync.mean()), 0.05)

    def test_motion_pattern_changes_between_frames(self):
        a = build_frame("ntsc", pattern="motion")
        b = build_frame("ntsc", pattern="motion", frame_index=1)
        self.assertFalse(np.array_equal(a, b))


class IQTests(unittest.TestCase):
    def test_iq_is_interleaved_int16_and_constant_envelope(self):
        raw = frame_to_iq(build_frame("ntsc", pattern="gray", chroma=False), amplitude=12000)
        self.assertEqual(raw.dtype, np.dtype("<i2"))
        self.assertEqual(raw.size, 2 * NTSC.frame_samples)
        z = raw[0::2].astype(np.float32) + 1j * raw[1::2].astype(np.float32)
        amp = np.abs(z)
        self.assertLess(float(np.percentile(amp, 99)), 12100)
        self.assertGreater(float(np.percentile(amp, 1)), 11900)

    def test_noise_reproducible_and_lowers_snr(self):
        raw = frame_to_iq(build_frame("pal", pattern="gray", chroma=False))
        n1 = add_noise(raw, 15.36e6, 10.0, seed=7)
        n2 = add_noise(raw, 15.36e6, 10.0, seed=7)
        self.assertTrue(np.array_equal(n1, n2))
        z0 = raw[0::2].astype(float) + 1j * raw[1::2].astype(float)
        z1 = n1[0::2].astype(float) + 1j * n1[1::2].astype(float)
        err = z1 - z0
        snr = 10 * np.log10(np.mean(np.abs(z0) ** 2) / np.mean(np.abs(err) ** 2))
        self.assertAlmostEqual(float(snr), 10.0, delta=0.5)


if __name__ == "__main__":
    unittest.main()
