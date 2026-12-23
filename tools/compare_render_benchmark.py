#!/usr/bin/env python3
"""Compare baseline and optimized renderer benchmark CSVs with exact PCM parity."""

from __future__ import annotations

import argparse
import csv
import json
import math
from pathlib import Path

LEGACY_VOICES = {1, 16, 32, 48, 64}
POLYPHONY_128_VOICES = {1, 16, 32, 48, 64, 96, 128}


def read_rows(path: Path) -> dict[int, dict[str, str]]:
    with path.open("r", newline="", encoding="utf-8-sig") as handle:
        rows = list(csv.DictReader(handle))
    mapped = {int(row["voices"]): row for row in rows}
    if set(mapped) not in (LEGACY_VOICES, POLYPHONY_128_VOICES):
        raise ValueError(
            f"{path}: expected voice counts {sorted(LEGACY_VOICES)} or "
            f"{sorted(POLYPHONY_128_VOICES)}, received {sorted(mapped)}"
        )
    return mapped


def percent_change(before: float, after: float) -> float:
    if before == 0.0:
        return 0.0
    return (after - before) * 100.0 / before


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("baseline", type=Path)
    parser.add_argument("optimized", type=Path)
    parser.add_argument("--output", type=Path, default=Path("RendererPerformanceComparison.csv"))
    parser.add_argument("--summary", type=Path, default=Path("RendererPerformanceSummary.json"))
    args = parser.parse_args()

    baseline = read_rows(args.baseline)
    optimized = read_rows(args.optimized)
    compared_voices = set(baseline).intersection(optimized)
    if not LEGACY_VOICES.issubset(compared_voices):
        raise ValueError(
            "baseline and optimized benchmark must share all legacy rows "
            f"{sorted(LEGACY_VOICES)}; shared={sorted(compared_voices)}"
        )

    columns = [
        "voices", "sample_rate_hz", "frames_per_block", "measured_blocks",
        "buffer_budget_ms", "baseline_mean_ms", "optimized_mean_ms", "mean_change_pct",
        "baseline_p50_ms", "optimized_p50_ms", "p50_change_pct",
        "baseline_p95_ms", "optimized_p95_ms", "p95_change_pct",
        "baseline_p99_ms", "optimized_p99_ms", "p99_change_pct",
        "baseline_max_ms", "optimized_max_ms", "max_change_pct",
        "baseline_max_budget_pct", "optimized_max_budget_pct",
        "baseline_pcm_fnv64", "optimized_pcm_fnv64", "pcm_hash_match",
    ]

    output_rows: list[dict[str, object]] = []
    mismatches: list[int] = []
    mean_changes: list[float] = []

    for voices in sorted(compared_voices):
        b = baseline[voices]
        o = optimized[voices]

        for key in ("sample_rate_hz", "frames_per_block", "measured_blocks"):
            if b[key] != o[key]:
                raise ValueError(
                    f"{voices} voices: incompatible {key}: {b[key]} != {o[key]}"
                )

        budget_b = float(b["buffer_budget_ms"])
        budget_o = float(o["buffer_budget_ms"])
        if not math.isclose(budget_b, budget_o, rel_tol=0.0, abs_tol=0.001):
            raise ValueError(f"{voices} voices: buffer budgets differ")

        before_hash = b["checksum"]
        after_hash = o["checksum"]
        hash_match = before_hash == after_hash
        if not hash_match:
            mismatches.append(voices)

        before_mean = float(b["mean_ms"])
        after_mean = float(o["mean_ms"])
        before_p50, after_p50 = float(b["p50_ms"]), float(o["p50_ms"])
        before_p95, after_p95 = float(b["p95_ms"]), float(o["p95_ms"])
        before_p99, after_p99 = float(b["p99_ms"]), float(o["p99_ms"])
        before_max, after_max = float(b["max_ms"]), float(o["max_ms"])
        mean_change = percent_change(before_mean, after_mean)
        mean_changes.append(mean_change)

        output_rows.append({
            "voices": voices,
            "sample_rate_hz": int(b["sample_rate_hz"]),
            "frames_per_block": int(b["frames_per_block"]),
            "measured_blocks": int(b["measured_blocks"]),
            "buffer_budget_ms": budget_b,
            "baseline_mean_ms": before_mean,
            "optimized_mean_ms": after_mean,
            "mean_change_pct": mean_change,
            "baseline_p50_ms": before_p50,
            "optimized_p50_ms": after_p50,
            "p50_change_pct": percent_change(before_p50, after_p50),
            "baseline_p95_ms": before_p95,
            "optimized_p95_ms": after_p95,
            "p95_change_pct": percent_change(before_p95, after_p95),
            "baseline_p99_ms": before_p99,
            "optimized_p99_ms": after_p99,
            "p99_change_pct": percent_change(before_p99, after_p99),
            "baseline_max_ms": before_max,
            "optimized_max_ms": after_max,
            "max_change_pct": percent_change(before_max, after_max),
            "baseline_max_budget_pct": float(b["max_budget_percent"]),
            "optimized_max_budget_pct": float(o["max_budget_percent"]),
            "baseline_pcm_fnv64": before_hash,
            "optimized_pcm_fnv64": after_hash,
            "pcm_hash_match": str(hash_match).lower(),
        })

    with args.output.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=columns)
        writer.writeheader()
        writer.writerows(output_rows)

    summary = {
        "baseline_csv": str(args.baseline),
        "optimized_csv": str(args.optimized),
        "voice_counts": sorted(compared_voices),
        "baseline_voice_counts": sorted(baseline),
        "optimized_voice_counts": sorted(optimized),
        "sample_rate_hz": int(baseline[1]["sample_rate_hz"]),
        "frames_per_block": int(baseline[1]["frames_per_block"]),
        "measured_blocks_per_voice_count": int(baseline[1]["measured_blocks"]),
        "pcm_hash_exact_parity": not mismatches,
        "pcm_hash_mismatches_voice_counts": mismatches,
        "mean_render_time_change_pct_by_voice_count": {
            str(row["voices"]): round(float(row["mean_change_pct"]), 3)
            for row in output_rows
        },
        "p95_render_time_change_pct_by_voice_count": {
            str(row["voices"]): round(float(row["p95_change_pct"]), 3)
            for row in output_rows
        },
        "p99_render_time_change_pct_by_voice_count": {
            str(row["voices"]): round(float(row["p99_change_pct"]), 3)
            for row in output_rows
        },
        "max_render_time_change_pct_by_voice_count": {
            str(row["voices"]): round(float(row["max_change_pct"]), 3)
            for row in output_rows
        },
        "mean_render_time_change_pct_overall": round(
            sum(mean_changes) / len(mean_changes), 3
        ),
        "p95_render_time_change_pct_overall": round(
            sum(float(row["p95_change_pct"]) for row in output_rows) / len(output_rows), 3
        ),
        "p99_render_time_change_pct_overall": round(
            sum(float(row["p99_change_pct"]) for row in output_rows) / len(output_rows), 3
        ),
        "interpretation": (
            "Negative percentage means the optimized renderer is faster. "
            "Measurements cover renderer execution only, not WinMM callback scheduling "
            "or device-driver latency."
        ),
    }
    args.summary.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(summary, indent=2))

    if mismatches:
        print(f"PCM parity mismatch for voice counts: {mismatches}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
