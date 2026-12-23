#!/usr/bin/env python3
"""Validate the Windows standalone renderer benchmark CSV."""

from __future__ import annotations

import argparse
import csv
import math
from pathlib import Path

EXPECTED_VOICES = {1, 16, 32, 48, 64}
EXPECTED_SAMPLE_RATE = 48_000
EXPECTED_FRAMES = 512
EXPECTED_BUDGET_MS = EXPECTED_FRAMES * 1000.0 / EXPECTED_SAMPLE_RATE
FLOAT_FIELDS = (
    "buffer_budget_ms", "mean_ms", "p50_ms", "p95_ms",
    "p99_ms", "max_ms", "max_budget_percent",
)


def validate(path: Path, require_64_voice_p99: bool = False) -> None:
    if not path.is_file():
        raise ValueError(f"benchmark file not found: {path}")

    with path.open("r", newline="", encoding="utf-8-sig") as handle:
        rows = list(csv.DictReader(handle))

    if {int(row["voices"]) for row in rows} != EXPECTED_VOICES:
        raise ValueError(
            f"unexpected polyphony rows: {[row.get('voices') for row in rows]}"
        )

    by_voice: dict[int, dict[str, str]] = {}
    for row in rows:
        voices = int(row["voices"])
        by_voice[voices] = row
        if int(row["sample_rate_hz"]) != EXPECTED_SAMPLE_RATE:
            raise ValueError(f"{voices} voices: sample rate must be {EXPECTED_SAMPLE_RATE}")
        if int(row["frames_per_block"]) != EXPECTED_FRAMES:
            raise ValueError(f"{voices} voices: block size must be {EXPECTED_FRAMES}")
        if int(row["measured_blocks"]) < 16:
            raise ValueError(f"{voices} voices: insufficient measured blocks")

        values = {name: float(row[name]) for name in FLOAT_FIELDS}
        if not all(math.isfinite(value) and value > 0.0 for value in values.values()):
            raise ValueError(f"{voices} voices: invalid timing metric {values}")
        if abs(values["buffer_budget_ms"] - EXPECTED_BUDGET_MS) > 0.001:
            raise ValueError(f"{voices} voices: incorrect buffer budget")
        if values["mean_ms"] > values["max_ms"]:
            raise ValueError(f"{voices} voices: mean render time exceeds maximum")
        if not (
            values["p50_ms"] <= values["p95_ms"] <= values["p99_ms"]
            <= values["max_ms"]
        ):
            raise ValueError(f"{voices} voices: timing percentiles are not monotonic")
        if int(row["peak_pcm16"]) <= 10 or int(row["checksum"]) == 0:
            raise ValueError(f"{voices} voices: renderer produced no meaningful PCM output")

    if require_64_voice_p99:
        row = by_voice[64]
        p95 = float(row["p95_ms"])
        p99 = float(row["p99_ms"])
        maximum = float(row["max_ms"])
        budget = float(row["buffer_budget_ms"])
        if p99 > budget:
            raise ValueError(
                "64 voices: p99 render time "
                f"{p99:.4f} ms exceeds {budget:.4f} ms block budget "
                f"(p95={p95:.4f} ms, observed max={maximum:.4f} ms)"
            )
        print(
            "64-voice p99 deadline gate passed: "
            f"p95={p95:.4f} ms, p99={p99:.4f} ms, "
            f"observed max={maximum:.4f} ms, budget={budget:.4f} ms."
        )

    print(f"Validated {len(rows)} renderer benchmark rows; budget={EXPECTED_BUDGET_MS:.3f} ms.")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    parser.add_argument(
        "--require-64-voice-p99",
        action="store_true",
        help="fail unless the 64-voice p99 render time fits within one audio block",
    )
    args = parser.parse_args()
    try:
        validate(args.csv, require_64_voice_p99=args.require_64_voice_p99)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"benchmark validation failed: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
