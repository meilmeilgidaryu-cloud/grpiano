#!/usr/bin/env python3
"""Measure every Meta Piano source WAV and produce reproducible acoustic reports.

Input may be a directory containing release ZIPs or an extracted WAV directory.
The script analyzes original PCM files without resampling or down-conversion.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import io
import json
import math
import re
import statistics
import zipfile
from collections import Counter
from pathlib import Path

import numpy as np
import soundfile as sf

NOTE_SEMITONES = {
    "C": 0, "Cs": 1, "D": 2, "Ds": 3, "E": 4, "F": 5,
    "Fs": 6, "G": 7, "Gs": 8, "A": 9, "As": 10, "B": 11,
}
NAME_RE = re.compile(
    r"INSPiano_Vel(?P<vel>[0-9]{2})_(?P<note>Cs|Ds|Fs|Gs|As|[A-G])(?P<oct>-?[0-9]+)_01\.wav$",
    re.IGNORECASE,
)
BANDS = [(0, 100), (100, 250), (250, 500), (500, 1000),
         (1000, 2000), (2000, 4000), (4000, 8000), (8000, 16000)]


def db(value: float, floor: float = 1e-12) -> float:
    return 20.0 * math.log10(max(float(value), floor))


def parse_name(name: str):
    match = NAME_RE.search(Path(name).name)
    if not match:
        raise ValueError(f"unrecognized Meta Piano filename: {name}")
    note_name = match.group("note")
    note_name = note_name[0].upper() + note_name[1:].lower()
    octave = int(match.group("oct"))
    midi = (octave + 1) * 12 + NOTE_SEMITONES[note_name]
    layer = int(match.group("vel"))
    if layer not in (1, 2, 3, 4):
        raise ValueError(f"unexpected velocity layer in {name}")
    return midi, layer, note_name + str(octave)


def midi_frequency(note: int) -> float:
    return 440.0 * (2.0 ** ((note - 69) / 12.0))


def read_sources(input_path: Path):
    if input_path.is_file() and input_path.suffix.lower() == ".wav":
        yield input_path.name, input_path.name, input_path.read_bytes()
        return
    if input_path.is_dir():
        for wav in sorted(input_path.rglob("*.wav")):
            yield wav.parent.name, wav.name, wav.read_bytes()
        for archive in sorted(input_path.rglob("*.zip")):
            with zipfile.ZipFile(archive) as zf:
                for info in zf.infolist():
                    if not info.is_dir() and info.filename.lower().endswith(".wav"):
                        yield archive.name, info.filename, zf.read(info)
        return
    if input_path.is_file() and input_path.suffix.lower() == ".zip":
        with zipfile.ZipFile(input_path) as zf:
            for info in zf.infolist():
                if not info.is_dir() and info.filename.lower().endswith(".wav"):
                    yield input_path.name, info.filename, zf.read(info)
        return
    raise SystemExit(f"input must be a WAV, ZIP, or directory: {input_path}")


def frame_rms(signal: np.ndarray, frame: int):
    count = int(math.ceil(len(signal) / frame))
    if count <= 0:
        return np.zeros(0, dtype=np.float64)
    padded = np.zeros(count * frame, dtype=np.float64)
    padded[:len(signal)] = signal
    blocks = padded.reshape(count, frame)
    return np.sqrt(np.mean(blocks * blocks, axis=1) + 1e-30)


def crossing_time(envelope: np.ndarray, start: int, stop: int, level: float, hop_s: float):
    indices = np.flatnonzero(envelope[start:stop] >= level)
    if len(indices) == 0:
        return None
    index = start + int(indices[0])
    if index <= 0 or envelope[index] <= envelope[index - 1]:
        return index * hop_s
    fraction = (level - envelope[index - 1]) / (envelope[index] - envelope[index - 1])
    return (index - 1 + float(np.clip(fraction, 0.0, 1.0))) * hop_s


def peak_frequency(freqs: np.ndarray, magnitude: np.ndarray, low: float, high: float):
    start = max(1, int(np.searchsorted(freqs, max(0.0, low), side="left")))
    stop = min(len(magnitude) - 1, int(np.searchsorted(freqs, high, side="right")))
    if stop <= start:
        return None
    index = start + int(np.argmax(magnitude[start:stop]))
    y0, y1, y2 = [math.log(max(float(magnitude[j]), 1e-30))
                  for j in (index - 1, index, index + 1)]
    denominator = y0 - 2.0 * y1 + y2
    offset = 0.0 if abs(denominator) < 1e-15 else 0.5 * (y0 - y2) / denominator
    offset = float(np.clip(offset, -0.5, 0.5))
    resolution = float(freqs[1] - freqs[0])
    return (index + offset) * resolution, float(magnitude[index]), index


def spectral_measure(mono: np.ndarray, sr: int, midi: int, onset_s: float):
    expected = midi_frequency(midi)
    start = min(len(mono), max(0, int((onset_s + 0.12) * sr)))
    desired = min(int(2.0 * sr), len(mono) - start)
    if desired < int(0.25 * sr):
        start = max(0, len(mono) - desired)
        desired = len(mono) - start
    if desired < int(0.12 * sr):
        return {"f0_hz": None, "pitch_cents": None, "inharmonicity_B": None,
                "spectral_centroid_hz": None, "rolloff85_hz": None,
                "rolloff95_hz": None, "spectral_flatness": None,
                "harmonics": [], "bands_db": {}, "harmonic_to_residual_db": None}
    segment = np.asarray(mono[start:start + desired], dtype=np.float64)
    segment = segment - float(np.mean(segment))
    segment *= np.hanning(len(segment))
    nfft = 1 << int(math.ceil(math.log2(max(2, len(segment)))))
    spectrum = np.abs(np.fft.rfft(segment, n=nfft))
    freqs = np.fft.rfftfreq(nfft, 1.0 / sr)
    power = spectrum * spectrum
    total_power = float(np.sum(power[1:]) + 1e-30)
    centroid = float(np.sum(freqs[1:] * power[1:]) / total_power)
    cumulative = np.cumsum(power)
    roll85 = float(freqs[min(len(freqs) - 1, int(np.searchsorted(cumulative, 0.85 * cumulative[-1])))])
    roll95 = float(freqs[min(len(freqs) - 1, int(np.searchsorted(cumulative, 0.95 * cumulative[-1])))])
    positive = spectrum[1:]
    flatness = float(np.exp(np.mean(np.log(np.maximum(positive, 1e-30)))) /
                     max(float(np.mean(positive)), 1e-30))
    f1_peak = peak_frequency(freqs, spectrum, expected * 0.94, expected * 1.06)
    if f1_peak is None:
        f1, f1_amp = expected, 0.0
    else:
        f1, f1_amp, _ = f1_peak

    harmonics = []
    b_candidates = []
    harmonic_power = 0.0
    max_h = min(48, int((sr * 0.48) / max(f1, 1.0)))
    for h in range(1, max_h + 1):
        target = h * f1
        tolerance = max(5.0, target * 0.075)
        picked = peak_frequency(freqs, spectrum, target - tolerance, target + tolerance)
        if picked is None:
            continue
        phz, pamp, _ = picked
        if pamp <= 0:
            continue
        harmonic_power += pamp * pamp
        harmonics.append({
            "harmonic": h,
            "frequency_hz": round(float(phz), 4),
            "relative_db": round(db(pamp / max(f1_amp, 1e-30)), 3),
            "magnitude": round(float(pamp), 8),
        })
        if h >= 2 and f1 > 0:
            ratio2 = (phz / (h * f1)) ** 2
            denominator = h * h - ratio2
            if abs(denominator) > 1e-9:
                candidate = (ratio2 - 1.0) / denominator
                if 0.0 <= candidate <= 0.02:
                    b_candidates.append(candidate)

    inharmonicity = float(statistics.median(b_candidates)) if b_candidates else None
    bands_db = {}
    for low, high in BANDS:
        mask = (freqs >= low) & (freqs < min(high, sr * 0.5))
        value = float(np.sum(power[mask]))
        bands_db[f"{low}-{high}Hz"] = round(10.0 * math.log10(max(value, 1e-30) / total_power), 3)
    residual = max(total_power - harmonic_power, 1e-30)
    return {
        "f0_hz": round(float(f1), 5),
        "pitch_cents": round(1200.0 * math.log2(max(float(f1), 1e-9) / expected), 3),
        "inharmonicity_B": round(inharmonicity, 8) if inharmonicity is not None else None,
        "spectral_centroid_hz": round(centroid, 3),
        "rolloff85_hz": round(roll85, 3),
        "rolloff95_hz": round(roll95, 3),
        "spectral_flatness": round(flatness, 8),
        "harmonics": harmonics,
        "bands_db": bands_db,
        "harmonic_to_residual_db": round(10.0 * math.log10(max(harmonic_power, 1e-30) / residual), 3),
    }


def analyze_one(source: str, filename: str, payload: bytes):
    midi, layer, note_name = parse_name(filename)
    info = sf.info(io.BytesIO(payload))
    if info.frames <= 0 or info.samplerate <= 0:
        raise ValueError("empty or invalid audio stream")
    audio, sr = sf.read(io.BytesIO(payload), dtype="float32", always_2d=True)
    if sr != info.samplerate:
        raise ValueError("decoder sample-rate mismatch")
    audio = np.asarray(audio, dtype=np.float64)
    frames, channels = audio.shape
    if frames == 0:
        raise ValueError("no audio frames")
    duration = frames / float(sr)
    peak = float(np.max(np.abs(audio)))
    channel_rms = np.sqrt(np.mean(audio * audio, axis=0) + 1e-30)
    mono = np.mean(audio, axis=1)
    mono_rms = float(np.sqrt(np.mean(mono * mono) + 1e-30))
    dc = np.mean(audio, axis=0)
    crest = peak / max(float(np.sqrt(np.mean(audio * audio))), 1e-15)

    hop = max(1, int(round(sr * 0.005)))
    envelope = frame_rms(mono, hop)
    hop_s = hop / float(sr)
    env_peak = float(np.max(envelope)) if len(envelope) else 0.0
    active_threshold = max(env_peak * (10.0 ** (-55.0 / 20.0)), 1e-9)
    active = np.flatnonzero(envelope >= active_threshold)
    onset_index = int(active[0]) if len(active) else 0
    end_index = int(active[-1]) if len(active) else max(0, len(envelope) - 1)
    onset_s = onset_index * hop_s
    attack_stop = min(len(envelope), onset_index + int(math.ceil(0.25 / hop_s)))
    attack_peak = float(np.max(envelope[onset_index:attack_stop])) if attack_stop > onset_index else env_peak
    t10 = crossing_time(envelope, onset_index, attack_stop, attack_peak * 0.10, hop_s)
    t90 = crossing_time(envelope, onset_index, attack_stop, attack_peak * 0.90, hop_s)
    attack_10_90_ms = (t90 - t10) * 1000.0 if t10 is not None and t90 is not None else None
    peak_frame = int(np.argmax(envelope)) if len(envelope) else 0
    peak_time = peak_frame * hop_s

    def rms_at(seconds):
        index = min(len(envelope) - 1, max(0, int(seconds / hop_s))) if len(envelope) else 0
        return float(envelope[index]) if len(envelope) else 0.0

    decay_slope = decay_r2 = decay_t20 = decay_t60 = None
    if len(envelope) >= 8:
        times = (np.arange(len(envelope)) + 0.5) * hop_s
        levels = 20.0 * np.log10(np.maximum(envelope, 1e-12))
        fit_mask = ((times >= peak_time + 0.20) &
                    (times <= min(duration - 0.05, peak_time + 3.0)) &
                    (levels >= levels[peak_frame] - 55.0))
        if int(np.count_nonzero(fit_mask)) >= 12:
            x = times[fit_mask]
            y = levels[fit_mask]
            slope, intercept = np.polyfit(x, y, 1)
            predicted = slope * x + intercept
            ss_res = float(np.sum((y - predicted) ** 2))
            ss_tot = float(np.sum((y - np.mean(y)) ** 2)) + 1e-30
            decay_slope = float(slope)
            decay_r2 = max(0.0, 1.0 - ss_res / ss_tot)
            if slope < -0.05:
                decay_t20 = -20.0 / slope
                decay_t60 = -60.0 / slope

    analysis_channel = int(np.argmax(channel_rms))
    spectral = spectral_measure(audio[:, analysis_channel], sr, midi, onset_s)
    left_rms = float(channel_rms[0])
    right_rms = float(channel_rms[1]) if channels > 1 else left_rms
    corr = width_db = None
    if channels >= 2:
        left = audio[:, 0]
        right = audio[:, 1]
        if np.std(left) > 1e-12 and np.std(right) > 1e-12:
            corr = float(np.corrcoef(left, right)[0, 1])
        mid = 0.5 * (left + right)
        side = 0.5 * (left - right)
        width_db = db(float(np.sqrt(np.mean(side * side) + 1e-30)) /
                      max(float(np.sqrt(np.mean(mid * mid) + 1e-30)), 1e-15))

    return {
        "file": filename, "archive": source, "sha256": hashlib.sha256(payload).hexdigest(),
        "midi": midi, "note": note_name, "velocity_layer": layer,
        "sample_rate": int(sr), "bit_depth_subtype": info.subtype, "channels": int(channels),
        "frames": int(frames), "duration_s": round(duration, 6), "file_bytes": len(payload),
        "peak_dbfs": round(db(peak), 3), "rms_dbfs": round(db(mono_rms), 3),
        "crest_factor_db": round(db(crest), 3),
        "dc_offset": [round(float(x), 8) for x in dc],
        "leading_active_ms": round(onset_s * 1000.0, 3),
        "trailing_active_ms": round(max(0.0, (duration - (end_index + 1) * hop_s)) * 1000.0, 3),
        "attack_10_90_ms": round(attack_10_90_ms, 3) if attack_10_90_ms is not None else None,
        "envelope_rms_dbfs": {f"{ms}ms": round(db(rms_at(ms / 1000.0)), 3)
                              for ms in (25, 50, 100, 250, 500, 1000, 2000)},
        "decay_slope_db_per_s": round(decay_slope, 5) if decay_slope is not None else None,
        "decay_fit_r2": round(decay_r2, 5) if decay_r2 is not None else None,
        "decay_t20_s_extrapolated": round(decay_t20, 4) if decay_t20 is not None else None,
        "decay_t60_s_extrapolated": round(decay_t60, 4) if decay_t60 is not None else None,
        "left_rms_dbfs": round(db(left_rms), 3), "right_rms_dbfs": round(db(right_rms), 3),
        "stereo_correlation": round(corr, 5) if corr is not None else None,
        "stereo_side_mid_db": round(width_db, 3) if width_db is not None else None,
        **spectral,
    }


def percentile(values, q):
    clean = [float(x) for x in values if x is not None and math.isfinite(float(x))]
    return round(float(np.percentile(clean, q)), 4) if clean else None


def describe_samples(rows):
    out = {
        "count": len(rows),
        "sample_rate_counts": dict(Counter(str(r["sample_rate"]) for r in rows)),
        "bit_depth_subtype_counts": dict(Counter(str(r["bit_depth_subtype"]) for r in rows)),
        "channel_counts": dict(Counter(str(r["channels"]) for r in rows)),
        "duration_s": {
            "min": percentile([r["duration_s"] for r in rows], 0),
            "median": percentile([r["duration_s"] for r in rows], 50),
            "p95": percentile([r["duration_s"] for r in rows], 95),
            "max": percentile([r["duration_s"] for r in rows], 100),
        },
        "peak_dbfs": {
            "min": percentile([r["peak_dbfs"] for r in rows], 0),
            "median": percentile([r["peak_dbfs"] for r in rows], 50),
            "max": percentile([r["peak_dbfs"] for r in rows], 100),
        },
        "rms_dbfs": {
            "min": percentile([r["rms_dbfs"] for r in rows], 0),
            "median": percentile([r["rms_dbfs"] for r in rows], 50),
            "max": percentile([r["rms_dbfs"] for r in rows], 100),
        },
        "attack_10_90_ms": {
            "median": percentile([r["attack_10_90_ms"] for r in rows], 50),
            "p10": percentile([r["attack_10_90_ms"] for r in rows], 10),
            "p90": percentile([r["attack_10_90_ms"] for r in rows], 90),
        },
        "pitch_cents": {
            "median": percentile([r["pitch_cents"] for r in rows], 50),
            "p10": percentile([r["pitch_cents"] for r in rows], 10),
            "p90": percentile([r["pitch_cents"] for r in rows], 90),
        },
        "inharmonicity_B": {
            "median": percentile([r["inharmonicity_B"] for r in rows], 50),
            "p10": percentile([r["inharmonicity_B"] for r in rows], 10),
            "p90": percentile([r["inharmonicity_B"] for r in rows], 90),
        },
        "spectral_centroid_hz": {
            "median": percentile([r["spectral_centroid_hz"] for r in rows], 50),
            "p10": percentile([r["spectral_centroid_hz"] for r in rows], 10),
            "p90": percentile([r["spectral_centroid_hz"] for r in rows], 90),
        },
        "decay_t20_s_extrapolated": {
            "median": percentile([r["decay_t20_s_extrapolated"] for r in rows], 50),
            "p10": percentile([r["decay_t20_s_extrapolated"] for r in rows], 10),
            "p90": percentile([r["decay_t20_s_extrapolated"] for r in rows], 90),
        },
    }
    layers = {}
    for layer in range(1, 5):
        group = [r for r in rows if r["velocity_layer"] == layer]
        layers[str(layer)] = {
            "samples": len(group),
            "median_peak_dbfs": percentile([r["peak_dbfs"] for r in group], 50),
            "median_rms_dbfs": percentile([r["rms_dbfs"] for r in group], 50),
            "median_centroid_hz": percentile([r["spectral_centroid_hz"] for r in group], 50),
            "median_attack_ms": percentile([r["attack_10_90_ms"] for r in group], 50),
            "median_decay_t20_s": percentile([r["decay_t20_s_extrapolated"] for r in group], 50),
        }
    out["velocity_layers"] = layers
    regions = {
        "bass_21_39": (21, 39), "low_mid_40_59": (40, 59),
        "mid_60_79": (60, 79), "high_80_99": (80, 99),
        "top_100_108": (100, 108),
    }
    out["registers"] = {}
    for name, (lo, hi) in regions.items():
        group = [r for r in rows if lo <= r["midi"] <= hi]
        out["registers"][name] = {
            "samples": len(group),
            "median_f0_hz": percentile([r["f0_hz"] for r in group], 50),
            "median_inharmonicity_B": percentile([r["inharmonicity_B"] for r in group], 50),
            "median_centroid_hz": percentile([r["spectral_centroid_hz"] for r in group], 50),
            "median_decay_t20_s": percentile([r["decay_t20_s_extrapolated"] for r in group], 50),
        }
    return out


def make_report(rows, summary, missing, duplicates, bad_formats, out_dir, source_archives):
    lines = [
        "# Meta Piano — complete source WAV measurement report", "",
        "- Source release: meta-piano-v1.0.1",
        f"- WAV samples analyzed: **{len(rows)}** (expected 352)",
        f"- Unique keys/layers: **{len({(r['midi'], r['velocity_layer']) for r in rows})}**",
        f"- Release archive(s): {', '.join(source_archives) or 'not recorded'}", "",
        "## Source format and coverage", "",
        f"- Sample rates: {summary['sample_rate_counts']}",
        f"- WAV subtypes: {summary['bit_depth_subtype_counts']}",
        f"- Channel counts: {summary['channel_counts']}",
        f"- Duration (min / median / p95 / max): {summary['duration_s']} seconds",
        f"- Peak level (min / median / max): {summary['peak_dbfs']} dBFS",
        f"- RMS level (min / median / max): {summary['rms_dbfs']} dBFS",
        f"- Missing key/layer combinations: **{len(missing)}**",
        f"- Duplicate key/layer combinations: **{len(duplicates)}**",
        f"- Format mismatches (not 48 kHz PCM_24): **{len(bad_formats)}**", "",
        "## Velocity layer medians", "",
        "| Layer | Samples | RMS dBFS | Peak dBFS | Centroid Hz | Attack 10–90 ms | Extrapolated T20 s |",
        "|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for layer, values in summary["velocity_layers"].items():
        lines.append(
            f"| {layer} | {values['samples']} | {values['median_rms_dbfs']} | "
            f"{values['median_peak_dbfs']} | {values['median_centroid_hz']} | "
            f"{values['median_attack_ms']} | {values['median_decay_t20_s']} |"
        )
    lines += [
        "", "## Register medians", "",
        "| Register | Samples | Fundamental Hz | Inharmonicity B | Centroid Hz | Extrapolated T20 s |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for register, values in summary["registers"].items():
        lines.append(
            f"| {register} | {values['samples']} | {values['median_f0_hz']} | "
            f"{values['median_inharmonicity_B']} | {values['median_centroid_hz']} | "
            f"{values['median_decay_t20_s']} |"
        )
    lines += [
        "", "## Global acoustic medians", "",
        f"- Attack 10–90%: {summary['attack_10_90_ms']} ms",
        f"- Fundamental pitch offset: {summary['pitch_cents']} cents",
        f"- Inharmonicity coefficient: {summary['inharmonicity_B']}",
        f"- Spectral centroid: {summary['spectral_centroid_hz']} Hz",
        f"- Extrapolated T20 from fitted decay slope: {summary['decay_t20_s_extrapolated']} s",
        "", "## Measurement interpretation and limits", "",
        "- WAVs are decoded at their native sample rate and bit-depth subtype; no resampling or down-conversion is applied.",
        "- The partial table is an FFT-based estimate from a post-attack window. It is a measured profile, not yet a validated replacement for the engine two-stage partial-envelope model.",
        "- Decay T20/T60 values are linear extrapolations from a measured log-envelope fit. Treat them as model seeds, not proof that the entire tail follows one exponential.",
        "- The public mapping defines four velocity layers, 88 chromatic keys, an 800 ms note-off fade below MIDI 90, and one-shot undamped samples from MIDI 90 upward.",
        "- The release design does not describe dedicated key-up/release recordings, separate hammer-noise recordings, or pedal-up/down recordings. Those features must not be fabricated from sustained-note samples.",
        "- Existing polyphony, MIDI/event timing, sympathetic-resonance processing, stereo output, and reverb may be retained, but old per-note tables and grand-piano-specific constants must be replaced or revalidated for this felt-damped upright instrument.",
        "", "## Detailed files", "",
        "- per_sample.csv: one row per WAV with format, pitch, envelope, stereo, and spectral measurements.",
        "- per_sample.json: all measured values, SHA-256 checksums, and harmonic frequency/amplitude profiles.",
        "- harmonic_profiles.csv: per-file harmonic partial frequency and relative level.",
        "- summary.json: machine-readable overall, velocity-layer, and register statistics.",
        "", "## Validation anomalies", "",
    ]
    if missing:
        lines.append(f"- Missing: {missing}")
    if duplicates:
        lines.append(f"- Duplicates: {duplicates}")
    if bad_formats:
        lines.append(f"- Format mismatches: {bad_formats[:20]}")
    if not missing and not duplicates and not bad_formats:
        lines.append("- No key/layer coverage or declared-format anomalies found.")
    (out_dir / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", required=True, type=Path, help="release ZIP(s), a directory, or one WAV")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    rows = []
    failures = []
    source_archives = set()
    for source, filename, payload in read_sources(args.input):
        try:
            row = analyze_one(source, filename, payload)
            rows.append(row)
            source_archives.add(source)
        except Exception as exc:
            failures.append({"file": filename, "source": source, "error": str(exc)})

    rows.sort(key=lambda row: (row["midi"], row["velocity_layer"]))
    expected = {(midi, layer) for midi in range(21, 109) for layer in range(1, 5)}
    found = [(row["midi"], row["velocity_layer"]) for row in rows]
    counts = Counter(found)
    missing = sorted(expected - set(found))
    duplicates = sorted([key for key, count in counts.items() if count > 1])
    bad_formats = [
        {"file": row["file"], "sample_rate": row["sample_rate"], "subtype": row["bit_depth_subtype"]}
        for row in rows if row["sample_rate"] != 48000 or row["bit_depth_subtype"] != "PCM_24"
    ]
    summary = describe_samples(rows)
    summary.update({
        "expected_samples": 352,
        "missing_combinations": len(missing),
        "duplicate_combinations": len(duplicates),
        "format_mismatches": len(bad_formats),
        "analysis_failures": len(failures),
        "source_archives": sorted(source_archives),
    })

    (args.output / "per_sample.json").write_text(
        json.dumps(rows, indent=2, ensure_ascii=False, allow_nan=False) + "\n", encoding="utf-8")
    (args.output / "summary.json").write_text(
        json.dumps(summary, indent=2, ensure_ascii=False, allow_nan=False) + "\n", encoding="utf-8")
    (args.output / "failures.json").write_text(
        json.dumps(failures, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    scalar_fields = [key for key, value in rows[0].items()
                     if not isinstance(value, (dict, list))] if rows else []
    with (args.output / "per_sample.csv").open("w", newline="", encoding="utf-8-sig") as stream:
        writer = csv.DictWriter(stream, fieldnames=scalar_fields)
        writer.writeheader()
        for row in rows:
            writer.writerow({key: row.get(key) for key in scalar_fields})

    with (args.output / "harmonic_profiles.csv").open("w", newline="", encoding="utf-8-sig") as stream:
        fields = ["file", "midi", "velocity_layer", "harmonic", "frequency_hz", "relative_db", "magnitude"]
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        for row in rows:
            for harmonic in row["harmonics"]:
                writer.writerow({
                    "file": row["file"], "midi": row["midi"],
                    "velocity_layer": row["velocity_layer"], **harmonic
                })

    make_report(rows, summary, missing, duplicates, bad_formats, args.output, sorted(source_archives))
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    print(f"Analyzed {len(rows)} of 352 expected WAV files; failures={len(failures)}")
    if len(rows) != 352 or missing or duplicates or bad_formats or failures:
        raise SystemExit(2)


if __name__ == "__main__":
    main()
