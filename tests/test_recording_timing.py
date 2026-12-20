"""Run with python -m unittest discover -s tests -p test_recording_timing.py."""

import csv
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest

from tools import rdp_recording_timing as timing


class RecordingTiming(unittest.TestCase):
    def test_reference_clock_and_search_hints(self):
        args = SimpleNamespace(reference_time_scale=1.25, expect=[])
        self.assertEqual(timing.expected_time(args, 8), 10)
        args.expect = [(8, 3)]
        self.assertEqual(timing.expected_time(args, 12), 8)
        args.expect.append((16, 15))
        self.assertEqual(timing.expected_time(args, 12), 9)

    def test_real_drift_survives_calibration(self):
        times = list(range(10, 41))
        # Two percent capture speedup and a separate one percent guest error.
        hits = {t: {'guest_s': 4 + t * 1.02 * 1.01} for t in times}
        raw = timing.metrics(hits, times)
        self.assertAlmostEqual(raw['median_rate_error_percent'], 3.02)
        scaled = timing.metrics(hits, times, 1.02)
        self.assertAlmostEqual(scaled['median_rate_error_percent'], 1)
        self.assertAlmostEqual(scaled['endpoint_drift_s'], 0.306)
        hits[times[-1]]['guest_s'] += 0.2
        self.assertAlmostEqual(timing.metrics(hits, times, 1.02)['median_rate_error_percent'], 1)

    def test_intervals_keep_source_timestamps(self):
        hits = {10: {'guest_s': 4}, 14: {'guest_s': 9}}
        with TemporaryDirectory() as tmp:
            def interval(scale):
                timing.write_intervals(Path(tmp), {'test': hits}, [10, 14], scale)
                with (Path(tmp) / 'intervals.csv').open(newline='', encoding='utf-8') as stream:
                    return next(csv.DictReader(stream))
            raw = interval(1.0)
            adjusted = interval(1.25)
        self.assertEqual(len(raw), 6)
        self.assertEqual(raw, {k: adjusted[k] for k in raw})
        self.assertEqual(float(adjusted['guest_minus_reference_s']), 1)
        self.assertEqual(float(adjusted['guest_minus_scaled_reference_s']), 0)


if __name__ == '__main__':
    unittest.main()
