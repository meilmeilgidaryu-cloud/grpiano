#!/usr/bin/env python3
"""Validate the Windows standalone renderer benchmark CSV."""

from __future__ import annotations

import csv
import math
import sys
from pathlib import Path


EXPECTED_VOICES = {1, 16, 32, 48, 64}
EXPECTED_SAMPLE_RATE = 48_000
EXPECTED_FRAMES = 512
EXPECTED_BUDGET_MS = EXPECTED_FRAMES * 1000.0 / EXPECTED_SAMPLE_RATE
FLOAT_FIELDS = (
    "buffer_budget_ms",
    "mean_ms",
    "p50_ms",
    "p95_ms",
    "p99_ms",
    "max_ms",
    "max_budget_percent",
)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: validate_render_benchmark.py <csv>", file=sys.stderr)
        return 2

    path = Path(sys.argv[1])
    if not path.is_file():
        print(f"benchmark file not found: {path}", file=sys.stderr)
        return 2

    with path.open("r", newline="", encoding="utf-8-sig") as handle:
        rows = list(csv.DictReader(handle))

    if {int(row["voices"]) for row in rows} != EXPECTED_VOICES:
        raise SystemExit(f"unexpected polyphony rows: {[row.get('voices') for row in rows]}")

    for row in rows:
        voices = int(row["voices"])
        if int(row["sample_rate_hz"]) != EXPECTED_SAMPLE_RATE:
            raise SystemExit(f"{voices} voices: sample rate must be {EXPECTED_SAMPLE_RATE}")
        if int(row["frames_per_block"]) != EXPECTED_FRAMES:
            raise SystemExit(f"{voices} voices: block size must be {EXPECTED_FRAMES}")
        if int(row["measured_blocks"]) < 16:
            raise SystemExit(f"{voices} voices: insufficient measured blocks")

        values = {name: float(row[name]) for name in FLOAT_FIELDS}
        if not all(math.isfinite(value) and value > 0.0 for value in values.values()):
            raise SystemExit(f"{voices} voices: invalid timing metric {values}")
        if abs(values["buffer_budget_ms"] - EXPECTED_BUDGET_MS) > 0.001:
            raise SystemExit(f"{voices} voices: incorrect buffer budget")
        if values["mean_ms"] > values["max_ms"]:
            raise SystemExit(f"{voices} voices: mean render time exceeds maximum")
        if not (
            values["p50_ms"] <= values["p95_ms"] <= values["p99_ms"]
            <= values["max_ms"]
        ):
            raise SystemExit(f"{voices} voices: timing percentiles are not monotonic")
        if int(row["peak_pcm16"]) <= 10 or int(row["checksum"]) == 0:
            raise SystemExit(f"{voices} voices: renderer produced no meaningful PCM output")

    print(f"Validated {len(rows)} renderer benchmark rows; budget={EXPECTED_BUDGET_MS:.3f} ms.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
