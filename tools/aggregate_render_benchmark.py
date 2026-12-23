#!/usr/bin/env python3
"""Aggregate repeated renderer benchmark CSVs using per-voice medians.

The maximum and maximum budget percentage use the worst observed repeat.
PCM checksums must be identical across all repeats.
"""
from __future__ import annotations

import argparse
import csv
import statistics
from pathlib import Path

LEGACY_VOICES = {1, 16, 32, 48, 64}
POLYPHONY_128_VOICES = {1, 16, 32, 48, 64, 96, 128}
CONFIG_KEYS = ("sample_rate_hz", "frames_per_block", "measured_blocks")


def read_rows(path: Path) -> dict[int, dict[str, str]]:
    with path.open("r", newline="", encoding="utf-8-sig") as handle:
        rows = list(csv.DictReader(handle))
    mapped = {int(row["voices"]): row for row in rows}
    if len(mapped) != len(rows) or set(mapped) not in (LEGACY_VOICES, POLYPHONY_128_VOICES):
        raise ValueError(
            f"{path}: expected unique voice counts {sorted(LEGACY_VOICES)} or "
            f"{sorted(POLYPHONY_128_VOICES)}, "
            f"received {sorted(mapped)}"
        )
    return mapped


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("inputs", nargs="+", type=Path)
    args = parser.parse_args()
    if len(args.inputs) < 3:
        raise ValueError("At least three independent benchmark runs are required.")

    runs = [read_rows(path) for path in args.inputs]
    columns = [
        "voices", "sample_rate_hz", "frames_per_block", "measured_blocks",
        "buffer_budget_ms", "mean_ms", "p50_ms", "p95_ms", "p99_ms",
        "max_ms", "max_budget_percent", "peak_pcm16", "checksum",
    ]

    with args.output.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=columns)
        writer.writeheader()
        for voices in sorted(runs[0]):
            rows = [run[voices] for run in runs]
            for key in CONFIG_KEYS:
                values = {row[key] for row in rows}
                if len(values) != 1:
                    raise ValueError(f"{voices} voices: inconsistent {key}: {values}")
            budgets = [float(row["buffer_budget_ms"]) for row in rows]
            if max(budgets) - min(budgets) > 0.001:
                raise ValueError(f"{voices} voices: inconsistent buffer budgets")
            checksums = {row["checksum"] for row in rows}
            if len(checksums) != 1:
                raise ValueError(f"{voices} voices: PCM checksum changed between repeats")

            def median(field: str) -> float:
                return statistics.median(float(row[field]) for row in rows)

            worst_max = max(float(row["max_ms"]) for row in rows)
            writer.writerow({
                "voices": voices,
                "sample_rate_hz": int(rows[0]["sample_rate_hz"]),
                "frames_per_block": int(rows[0]["frames_per_block"]),
                "measured_blocks": int(rows[0]["measured_blocks"]),
                "buffer_budget_ms": statistics.median(budgets),
                "mean_ms": median("mean_ms"),
                "p50_ms": median("p50_ms"),
                "p95_ms": median("p95_ms"),
                "p99_ms": median("p99_ms"),
                "max_ms": worst_max,
                "max_budget_percent": max(
                    float(row["max_budget_percent"]) for row in rows
                ),
                "peak_pcm16": max(int(row["peak_pcm16"]) for row in rows),
                "checksum": next(iter(checksums)),
            })

    print(
        f"Aggregated {len(runs)} runs across {len(runs[0])} voice counts: "
        f"{args.output}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
