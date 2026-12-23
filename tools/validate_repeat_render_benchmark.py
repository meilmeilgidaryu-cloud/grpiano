#!/usr/bin/env python3
"""Require every independent 128-voice benchmark repeat to meet its p99 deadline."""

from __future__ import annotations

import argparse
import csv
import math
from pathlib import Path
from typing import Iterable

EXPECTED_SAMPLE_RATE = 48_000
EXPECTED_FRAMES = 512
EXPECTED_BUDGET_MS = EXPECTED_FRAMES * 1000.0 / EXPECTED_SAMPLE_RATE


def read_voice_row(path: Path, voice_count: int) -> dict[str, float]:
    if not path.is_file():
        raise ValueError(f"benchmark file not found: {path}")

    with path.open("r", newline="", encoding="utf-8-sig") as handle:
        rows = list(csv.DictReader(handle))

    matches = [row for row in rows if int(row["voices"]) == voice_count]
    if len(matches) != 1:
        raise ValueError(
            f"{path}: expected exactly one {voice_count}-voice row, found {len(matches)}"
        )

    row = matches[0]
    if int(row["sample_rate_hz"]) != EXPECTED_SAMPLE_RATE:
        raise ValueError(f"{path}: sample rate must be {EXPECTED_SAMPLE_RATE}")
    if int(row["frames_per_block"]) != EXPECTED_FRAMES:
        raise ValueError(f"{path}: block size must be {EXPECTED_FRAMES}")
    if int(row["measured_blocks"]) < 16:
        raise ValueError(f"{path}: insufficient measured blocks")
    budget = float(row["buffer_budget_ms"])
    p99 = float(row["p99_ms"])
    maximum = float(row["max_ms"])
    if not all(math.isfinite(value) and value > 0.0 for value in (budget, p99, maximum)):
        raise ValueError(f"{path}: non-finite or non-positive timing value")
    if abs(budget - EXPECTED_BUDGET_MS) > 0.001:
        raise ValueError(f"{path}: unexpected block budget {budget:.4f} ms")
    if p99 > maximum:
        raise ValueError(f"{path}: p99 exceeds observed maximum")
    return {"p99_ms": p99, "max_ms": maximum, "budget_ms": budget}


def validate_runs(paths: Iterable[Path], voice_count: int = 128) -> list[dict[str, float]]:
    runs = list(paths)
    if len(runs) < 3:
        raise ValueError("at least three independent benchmark repeats are required")

    results = []
    overruns = []
    for path in runs:
        metrics = read_voice_row(path, voice_count)
        results.append(metrics)
        status = "PASS" if metrics["p99_ms"] <= metrics["budget_ms"] else "FAIL"
        print(
            f"{path}: {status} {voice_count}-voice p99={metrics['p99_ms']:.4f} ms, "
            f"max={metrics['max_ms']:.4f} ms, budget={metrics['budget_ms']:.4f} ms"
        )
        if metrics["p99_ms"] > metrics["budget_ms"]:
            overruns.append((path, metrics))

    if overruns:
        details = "; ".join(
            f"{path.name}: p99={metrics['p99_ms']:.4f} ms"
            for path, metrics in overruns
        )
        raise ValueError(
            f"{len(overruns)}/{len(runs)} independent {voice_count}-voice runs "
            f"missed the p99 block deadline: {details}"
        )
    return results


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", nargs="+", type=Path, help="independent per-run benchmark CSVs")
    parser.add_argument("--voices", type=int, default=128)
    args = parser.parse_args()
    try:
        validate_runs(args.csv, voice_count=args.voices)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"repeat benchmark validation failed: {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
