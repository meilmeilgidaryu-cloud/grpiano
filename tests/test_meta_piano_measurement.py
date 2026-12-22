import importlib.util
import unittest
from pathlib import Path

import numpy as np


SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "generate_meta_piano_data.py"
SPEC = importlib.util.spec_from_file_location("meta_piano_measurement", SCRIPT)
MEASUREMENT = importlib.util.module_from_spec(SPEC)
assert SPEC is not None and SPEC.loader is not None
SPEC.loader.exec_module(MEASUREMENT)


class AdaptiveFftWindowTests(unittest.TestCase):
    def test_bass_uses_longer_amplitude_window_than_treble(self):
        bass_amplitude, bass_frequency = MEASUREMENT.partial_analysis_windows(27.5)
        treble_amplitude, treble_frequency = MEASUREMENT.partial_analysis_windows(4186.0)
        self.assertAlmostEqual(bass_amplitude, MEASUREMENT.TRACK_WINDOW_SECONDS)
        self.assertAlmostEqual(treble_amplitude, MEASUREMENT.MIN_PARTIAL_WINDOW_SECONDS)
        self.assertGreater(bass_frequency, treble_frequency)
        self.assertLessEqual(treble_frequency, 0.55)

    def test_short_treble_window_retains_a_valid_fft_profile(self):
        sample_rate = 48000
        duration = MEASUREMENT.MIN_PARTIAL_WINDOW_SECONDS
        time = np.arange(int(sample_rate * duration)) / sample_rate
        signal = np.sin(2.0 * np.pi * 2000.0 * time)
        profile = MEASUREMENT.fft_profile(
            signal, sample_rate, 0.5 * duration, duration)
        self.assertIsNotNone(profile)
        freqs, amplitude = profile[0], profile[1]
        measured_peak = freqs[int(np.argmax(amplitude))]
        self.assertAlmostEqual(measured_peak, 2000.0, delta=25.0)


class PartialDecayFitTests(unittest.TestCase):
    def setUp(self):
        self.times = np.asarray(MEASUREMENT.PARTIAL_TIMES, dtype=np.float64)
        self.flat_envelope = np.ones_like(self.times)

    def test_recovers_exponential_t20(self):
        expected_t20 = 1.2
        amplitude = np.power(10.0, -self.times / expected_t20)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.5
        )
        self.assertTrue(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertAlmostEqual(measured, expected_t20, delta=1e-6)

    def test_non_decaying_curve_uses_fallback(self):
        amplitude = np.linspace(0.8, 1.0, len(self.times))
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.75
        )
        self.assertFalse(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertEqual(measured, 2.75)

    def test_insufficient_points_uses_fallback(self):
        amplitude = np.zeros_like(self.times)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=3.1
        )
        self.assertFalse(fitted)
        self.assertLess(points, 4)
        self.assertEqual(measured, 3.1)

    def test_decay_fit_is_clamped(self):
        expected_t20 = 40.0
        amplitude = np.power(10.0, -self.times / expected_t20)
        measured, points, fitted = MEASUREMENT.partial_decay_fit_t20(
            self.times, amplitude, self.flat_envelope, fallback=2.5
        )
        self.assertTrue(fitted)
        self.assertGreaterEqual(points, 4)
        self.assertEqual(measured, 18.0)


    def test_soundboard_fallback_returns_24_valid_modes(self):
        modes = MEASUREMENT.select_body_modes([])
        self.assertEqual(len(modes), MEASUREMENT.BODY_MODE_COUNT)
        self.assertEqual(modes, sorted(modes))
        self.assertTrue(all(np.isfinite(mode) and mode > 0.0 for mode in modes))
        self.assertTrue(all(
            (modes[i + 1] - modes[i]) >= 22.0
            for i in range(len(modes) - 1)
        ))


if __name__ == "__main__":
    unittest.main(verbosity=2)
