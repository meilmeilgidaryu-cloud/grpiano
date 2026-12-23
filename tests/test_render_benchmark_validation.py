"""Tests for the renderer deadline gate."""

from __future__ import annotations

import csv
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VALIDATOR = ROOT / "tools" / "validate_render_benchmark.py"
FIELDS = (
    "voices", "sample_rate_hz", "frames_per_block", "measured_blocks",
    "buffer_budget_ms", "mean_ms", "p50_ms", "p95_ms", "p99_ms",
    "max_ms", "max_budget_percent", "peak_pcm16", "checksum",
)


class RenderBenchmarkDeadlineTests(unittest.TestCase):
    def write_csv(self, directory: Path, p99_64: float) -> Path:
        path = directory / "benchmark.csv"
        rows = []
        for voices in (1, 16, 32, 48, 64):
            p99 = p99_64 if voices == 64 else 1.0
            rows.append({
                "voices": voices,
                "sample_rate_hz": 48000,
                "frames_per_block": 512,
                "measured_blocks": 256,
                "buffer_budget_ms": "10.666667",
                "mean_ms": 0.5,
                "p50_ms": 0.4,
                "p95_ms": min(0.8, p99),
                "p99_ms": p99,
                "max_ms": max(1.0, p99 + 1.0),
                "max_budget_percent": 100.0 * max(1.0, p99 + 1.0) / 10.666667,
                "peak_pcm16": 100,
                "checksum": 1234567 + voices,
            })
        with path.open("w", newline="", encoding="utf-8") as handle:
            writer = csv.DictWriter(handle, fieldnames=FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        return path

    def invoke(self, path: Path, require_gate: bool) -> subprocess.CompletedProcess[str]:
        command = [sys.executable, str(VALIDATOR), str(path)]
        if require_gate:
            command.append("--require-64-voice-p99")
        return subprocess.run(command, capture_output=True, text=True, check=False)

    def test_p99_gate_passes_within_budget_and_keeps_max_spike_visible(self):
        with tempfile.TemporaryDirectory() as temp:
            path = self.write_csv(Path(temp), 10.2)
            result = self.invoke(path, True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("observed max=11.2000 ms", result.stdout)
            self.assertIn("p99=10.2000 ms", result.stdout)

    def test_p99_gate_rejects_64_voice_deadline_miss(self):
        with tempfile.TemporaryDirectory() as temp:
            path = self.write_csv(Path(temp), 10.8)
            result = self.invoke(path, True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("p99 render time 10.8000 ms exceeds", result.stderr)

    def test_legacy_validation_remains_available_without_deadline_flag(self):
        with tempfile.TemporaryDirectory() as temp:
            path = self.write_csv(Path(temp), 10.8)
            result = self.invoke(path, False)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
