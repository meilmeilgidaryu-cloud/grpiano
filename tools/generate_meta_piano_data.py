#!/usr/bin/env python3
"""Offline Meta Piano acoustic-parameter measurement generator.

Reads the complete 352-file 24-bit/48 kHz stereo release only during analysis.
The output contains scalar model parameters: per-partial amplitude/frequency/
phase trajectories, attack/envelope measurements, residual-noise band levels,
stereo balances, decay estimates and soundboard-mode excitation. It never emits
PCM audio, waveform tables, multisamples or playback assets.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
import re
import statistics
import urllib.request
import zipfile
from collections import Counter
from pathlib import Path

import numpy as np
import soundfile as sf

RELEASE_REPO = "facebookincubator/Meta-open-sound"
RELEASE_TAG = "meta-piano-v1.0.1"
ASSET_NAME = "meta-open-sound-meta-piano-wav.zip"
EXPECTED_KEYS = range(21, 109)
LAYERS = range(1, 5)
PARTIAL_COUNT = 128
NOISE_EDGES = (25.0, 60.0, 120.0, 240.0, 480.0, 960.0, 1920.0, 3840.0, 7680.0, 14000.0, 22000.0)
ENVELOPE_TIMES = (
    0.000, 0.005, 0.010, 0.015, 0.020, 0.030, 0.040, 0.055, 0.075,
    0.100, 0.140, 0.200, 0.280, 0.400, 0.560, 0.800, 1.200, 1.800,
    2.600, 3.800, 5.500, 8.000, 10.0, 12.0, 14.0, 16.0, 18.0,
)
PARTIAL_TIMES = (
    0.025, 0.045, 0.070, 0.100, 0.140, 0.200, 0.280, 0.380,
    0.520, 0.700, 0.920, 1.200, 1.550, 2.000, 2.600, 3.300,
    4.200, 5.300, 6.700, 8.400, 10.500, 13.000,
)
BODY_MEASURE_INDEX = 10
BODY_MEASURE_TIME = PARTIAL_TIMES[BODY_MEASURE_INDEX]
TRACK_WINDOW_SECONDS = 0.180
MIN_PARTIAL_WINDOW_SECONDS = 0.050
FFT_SIZE = 16384
BODY_MODE_COUNT = 24
BODY_FALLBACK = tuple(float(v) for v in np.linspace(45.0, 2200.0, BODY_MODE_COUNT))
NOTE_SEMITONES = {
    "C": 0, "Cs": 1, "D": 2, "Ds": 3, "E": 4, "F": 5,
    "Fs": 6, "G": 7, "Gs": 8, "A": 9, "As": 10, "B": 11,
}
NAME_RE = re.compile(
    r"INSPiano_Vel(?P<vel>[0-9]{2})_(?P<note>Cs|Ds|Fs|Gs|As|[A-G])(?P<oct>-?[0-9]+)_01\.wav$",
    re.IGNORECASE,
)


def parse_filename(name: str):
    match = NAME_RE.search(Path(name).name)
    if not match:
        raise ValueError(f"unrecognized sample name: {name}")
    token = match.group("note")
    token = token[0].upper() + token[1:].lower()
    midi = (int(match.group("oct")) + 1) * 12 + NOTE_SEMITONES[token]
    layer = int(match.group("vel"))
    if midi not in EXPECTED_KEYS or layer not in LAYERS:
        raise ValueError(f"key/layer outside Meta Piano map: {name}")
    return midi, layer


def partial_analysis_windows(fundamental_hz: float):
    """Choose short amplitude and longer frequency windows per piano register."""
    fundamental = max(float(fundamental_hz), 1.0)
    partial_window = float(np.clip(
        5.0 / fundamental, MIN_PARTIAL_WINDOW_SECONDS, TRACK_WINDOW_SECONDS))
    frequency_window = float(np.clip(
        12.0 / fundamental, partial_window, 0.55))
    return partial_window, frequency_window


def expected_frequency(midi: int) -> float:
    return 440.0 * 2.0 ** ((midi - 69) / 12.0)


def db(value: float, floor: float = 1e-15) -> float:
    return 20.0 * math.log10(max(float(value), floor))


def frame_rms(signal: np.ndarray, sr: int, frame_ms: float = 2.5):
    frame = max(1, int(round(sr * frame_ms / 1000.0)))
    count = int(math.ceil(len(signal) / frame))
    padded = np.zeros(count * frame, dtype=np.float64)
    padded[:len(signal)] = signal
    blocks = padded.reshape(count, frame)
    return np.sqrt(np.mean(blocks * blocks, axis=1) + 1e-30), frame / sr


def sample_curve(env: np.ndarray, step: float, onset_s: float, times):
    positions = (onset_s + np.asarray(times, dtype=np.float64)) / step - 0.5
    x = np.arange(len(env), dtype=np.float64)
    values = np.interp(positions, x, env, left=0.0, right=0.0)
    return np.maximum(values, 0.0)


def onset_from_envelope(env: np.ndarray, step: float):
    peak = float(np.max(env))
    if peak <= 1e-12:
        return 0.0
    active = np.flatnonzero(env >= max(peak * 10.0 ** (-55.0 / 20.0), 1e-8))
    return float(active[0] * step) if len(active) else 0.0


def fft_profile(x: np.ndarray, sr: int, centre_s: float, duration_s: float = TRACK_WINDOW_SECONDS):
    half = 0.5 * duration_s
    start_s = max(0.0, centre_s - half)
    stop_s = min(len(x) / float(sr), centre_s + half)
    if stop_s - start_s < 0.030:
        return None
    start = int(start_s * sr)
    stop = min(len(x), int(stop_s * sr))
    segment = np.array(x[start:stop], dtype=np.float64, copy=True)
    if len(segment) < int(0.030 * sr):
        return None
    segment -= float(np.mean(segment))
    window = np.hanning(len(segment))
    window_sum = float(np.sum(window))
    segment *= window
    nfft = max(FFT_SIZE, 1 << int(math.ceil(math.log2(len(segment)))))
    complex_spectrum = np.fft.rfft(segment, n=nfft)
    spectrum = np.abs(complex_spectrum)
    freqs = np.fft.rfftfreq(nfft, 1.0 / sr)
    amplitude = (2.0 * spectrum / max(window_sum, 1e-15)).astype(np.float64)
    phase = np.angle(complex_spectrum)
    return freqs, amplitude, spectrum, window_sum, phase, start_s


def peak_in_band(freqs: np.ndarray, amplitude: np.ndarray, centre: float, tolerance: float):
    lo = max(1, int(np.searchsorted(freqs, max(0.0, centre - tolerance), side="left")))
    hi = min(len(amplitude) - 1, int(np.searchsorted(freqs, centre + tolerance, side="right")))
    if hi <= lo:
        return None
    idx = lo + int(np.argmax(amplitude[lo:hi]))
    y0, y1, y2 = [math.log(max(float(amplitude[j]), 1e-30)) for j in (idx - 1, idx, idx + 1)]
    den = y0 - 2.0 * y1 + y2
    offset = 0.0 if abs(den) < 1e-15 else 0.5 * (y0 - y2) / den
    offset = float(np.clip(offset, -0.5, 0.5))
    resolution = float(freqs[1] - freqs[0])
    return (idx + offset) * resolution, float(amplitude[idx]), idx


def two_peak_spread(freqs, amplitude, centre, tolerance):
    """Return signed unison split (cents) and secondary/primary amplitude ratio."""
    peak = peak_in_band(freqs, amplitude, centre, tolerance)
    if peak is None:
        return 0.0, 0.0, None
    frequency, strength, index = peak
    lo = max(2, int(np.searchsorted(freqs, centre - tolerance, side="left")))
    hi = min(len(amplitude) - 2, int(np.searchsorted(freqs, centre + tolerance, side="right")))
    candidates = []
    for idx in range(lo + 1, hi):
        if abs(idx - index) < 2 or amplitude[idx] < strength * 0.08:
            continue
        if amplitude[idx] >= amplitude[idx - 1] and amplitude[idx] > amplitude[idx + 1]:
            candidates.append(idx)
    if not candidates:
        return 0.0, 0.0, None
    second = max(candidates, key=lambda idx: float(amplitude[idx]))
    ratio = float(amplitude[second] / max(strength, 1e-15))
    if ratio < 0.12:
        return 0.0, 0.0, None
    split = 1200.0 * math.log2(
        max(float(freqs[second]), 1e-6) / max(frequency, 1e-6))
    return float(np.clip(split, -12.0, 12.0)), float(np.clip(ratio, 0.0, 0.9)), int(second)


def partial_decay_fit_t20(times, relative_amplitude, note_envelope, fallback):
    """Estimate a partial's natural decay T20 from its measured absolute trajectory."""
    times = np.asarray(times, dtype=np.float64)
    amplitude = np.maximum(np.asarray(relative_amplitude, dtype=np.float64), 0.0)
    envelope = np.maximum(np.asarray(note_envelope, dtype=np.float64), 0.0)
    absolute = amplitude * envelope
    peak = float(np.max(absolute)) if len(absolute) else 0.0
    mask = ((times >= 0.20) & (times <= 10.5) &
            (absolute >= max(peak * 0.015, 1e-7)))
    if np.count_nonzero(mask) < 4:
        return float(fallback), int(np.count_nonzero(mask)), False
    levels = 20.0 * np.log10(np.maximum(absolute[mask], 1e-12))
    slope = float(np.polyfit(times[mask], levels, 1)[0])
    if not math.isfinite(slope) or slope >= -0.05:
        return float(fallback), int(np.count_nonzero(mask)), False
    value = float(np.clip(-20.0 / slope, 0.15, 18.0))
    return value, int(np.count_nonzero(mask)), True


def decay_fit_t20(env: np.ndarray, step: float, peak_idx: int):
    times = (np.arange(len(env)) + 0.5) * step
    levels = 20.0 * np.log10(np.maximum(env, 1e-12))
    peak_level = float(levels[peak_idx])
    mask = ((times >= peak_idx * step + 0.20) &
            (times <= min(times[-1], peak_idx * step + 3.0)) &
            (levels >= peak_level - 55.0))
    if int(np.count_nonzero(mask)) < 12:
        return 3.0
    slope = float(np.polyfit(times[mask], levels[mask], 1)[0])
    if not math.isfinite(slope) or slope >= -0.05:
        return 3.0
    return float(np.clip(-20.0 / slope, 0.15, 18.0))


def analyze_wav(name: str, payload: bytes):
    midi, layer = parse_filename(name)
    info = sf.info(io.BytesIO(payload))
    if info.samplerate != 48000 or info.subtype != "PCM_24" or info.channels != 2:
        raise ValueError(
            f"{name}: expected 48kHz PCM_24 stereo, got "
            f"{info.samplerate}Hz {info.subtype} {info.channels}ch"
        )
    audio, sr = sf.read(io.BytesIO(payload), dtype="float32", always_2d=True)
    audio = np.asarray(audio, dtype=np.float64)
    left, right = audio[:, 0], audio[:, 1]
    mono = 0.5 * (left + right)
    sample_rms = float(np.sqrt(np.mean(mono * mono) + 1e-30))
    if sample_rms <= 1e-7:
        raise ValueError(f"{name}: silent or near-silent source")

    env, env_step = frame_rms(mono, sr)
    onset_s = onset_from_envelope(env, env_step)
    peak_idx = int(np.argmax(env))
    peak_env = float(env[peak_idx])
    envelope = np.clip(sample_curve(env, env_step, onset_s, ENVELOPE_TIMES) / sample_rms, 0.0, 8.0)
    peak_time = peak_idx * env_step
    attack_end = min(len(env), int((onset_s + 0.25) / env_step))
    peak_attack = float(np.max(env[int(onset_s / env_step):max(int(onset_s / env_step) + 1, attack_end)]))
    onset_index = min(len(env) - 1, int(onset_s / env_step))
    threshold10 = peak_attack * 0.10
    threshold90 = peak_attack * 0.90
    indices10 = np.flatnonzero(env[onset_index:attack_end] >= threshold10)
    indices90 = np.flatnonzero(env[onset_index:attack_end] >= threshold90)
    attack = 0.028
    if len(indices10) and len(indices90):
        attack = float(np.clip((indices90[0] - indices10[0]) * env_step, 0.003, 0.18))
    decay_t20 = decay_fit_t20(env, env_step, peak_idx)

    f0_expected = expected_frequency(midi)
    # Longer analysis windows resolve low piano strings; high notes keep short windows.
    stable_window = float(np.clip(48.0 / f0_expected, 0.24, 1.50))
    # Partial magnitude and residual-noise windows need fewer periods than the
    # high-resolution tuning window. Keep five bass cycles but shorten treble
    # analysis to capture hammer-driven spectral evolution.
    partial_window, frequency_window = partial_analysis_windows(f0_expected)
    stable_centre = min(
        onset_s + max(0.34, stable_window * 0.70),
        max(onset_s + stable_window * 0.50, len(mono) / sr - stable_window * 0.50),
    )
    stable = fft_profile(mono, sr, stable_centre, stable_window)
    if stable is None:
        stable = fft_profile(mono, sr, max(onset_s + 0.06, len(mono) / sr - 0.20), 0.18)
    if stable is None:
        raise ValueError(f"{name}: insufficient audio for spectral analysis")
    freqs, amp, raw_spectrum, window_sum, stable_phase, stable_start_s = stable
    fundamental = peak_in_band(freqs, amp, f0_expected, max(4.0, f0_expected * 0.075))
    if fundamental is None or fundamental[1] < 1e-7:
        raise ValueError(f"{name}: fundamental not found")
    f0, _, _ = fundamental

    left_stable = fft_profile(left, sr, stable_centre, stable_window)
    right_stable = fft_profile(right, sr, stable_centre, stable_window)
    stable_partials = []
    b_values = []
    for h in range(1, PARTIAL_COUNT + 1):
        target = h * f0
        if target >= sr * 0.47:
            stable_partials.append(None)
            continue
        picked = peak_in_band(freqs, amp, target, max(4.0, target * 0.025))
        if picked is None or picked[1] < sample_rms * 0.00015:
            stable_partials.append(None)
            continue
        phz, pamp, _ = picked
        ratio = float(phz / target)
        if left_stable is not None and right_stable is not None:
            lpk = peak_in_band(left_stable[0], left_stable[1], phz, max(4.0, phz * 0.025))
            rpk = peak_in_band(right_stable[0], right_stable[1], phz, max(4.0, phz * 0.025))
            la = lpk[1] if lpk else 0.0
            ra = rpk[1] if rpk else 0.0
            stable_stereo = (ra - la) / max(ra + la, 1e-15)
        else:
            stable_stereo = 0.0
        stable_partials.append({
            "ratio": ratio, "amplitude": pamp / sample_rms,
            "stereo": float(np.clip(stable_stereo, -0.85, 0.85))
        })
        if h >= 2:
            ratio2 = ratio * ratio
            denominator = h * h - ratio2
            candidate = (ratio2 - 1.0) / denominator if abs(denominator) > 1e-9 else -1.0
            if 0.0 <= candidate <= 0.03:
                b_values.append(candidate)
    inharmonicity = float(statistics.median(b_values)) if b_values else 0.0002

    left_stable = fft_profile(left, sr, stable_centre, 0.24)
    right_stable = fft_profile(right, sr, stable_centre, 0.24)
    partials = []
    for h, stable_partial in enumerate(stable_partials, start=1):
        if stable_partial is None:
            partials.append(None)
            continue
        centre = h * f0 * stable_partial["ratio"]
        stable_peak = peak_in_band(freqs, amp, centre, max(4.0, centre * 0.025))
        beat_cents, unison_level, secondary_index = two_peak_spread(freqs, amp, centre, max(4.0, centre * 0.025))
        if left_stable is not None and right_stable is not None:
            lpk = peak_in_band(left_stable[0], left_stable[1], centre, max(4.0, centre * 0.025))
            rpk = peak_in_band(right_stable[0], right_stable[1], centre, max(4.0, centre * 0.025))
            la = lpk[1] if lpk else 0.0
            ra = rpk[1] if rpk else 0.0
            stereo = (ra - la) / max(ra + la, 1e-15)
        else:
            stereo = 0.0
        secondary_phase = 0.0
        if secondary_index is not None:
            secondary_hz = float(freqs[secondary_index])
            secondary_phase = float(np.angle(np.exp(1j * (
                stable_phase[secondary_index] -
                2.0 * math.pi * secondary_hz * (stable_start_s - onset_s)))))
        partials.append({
            "stable_ratio": stable_partial["ratio"],
            "stable_stereo": stable_partial["stereo"],
            "phase": 0.0,
            "secondary_phase": secondary_phase,
            "beat": beat_cents,
            "unison_level": unison_level,
            "amplitude": [],
            "ratio": [],
            "stereo": [],
        })

    partial_tracks = [[] for _ in range(PARTIAL_COUNT)]
    ratio_tracks = [[] for _ in range(PARTIAL_COUNT)]
    stereo_tracks = [[] for _ in range(PARTIAL_COUNT)]
    noise_tracks = [[] for _ in range(len(NOISE_EDGES) - 1)]
    noise_pan_tracks = [[] for _ in range(len(NOISE_EDGES) - 1)]
    residual_stable = None
    residual_stable_left = None
    residual_stable_right = None
    residual_freqs = None

    for time_index, relative_time in enumerate(PARTIAL_TIMES):
        partial_centre = max(relative_time, 0.5 * partial_window)
        profile = fft_profile(mono, sr, onset_s + partial_centre, partial_window)
        # At the beginning of the note, a centred window would extend
        # before the strike. Shift it forward so the first bass-frequency
        # estimate uses the onset-to-window interval rather than a late sustain
        # spectrum. Later points use a centred window around their own time.
        frequency_centre = max(relative_time, 0.5 * frequency_window)
        frequency_profile = fft_profile(
            mono, sr, onset_s + frequency_centre, frequency_window
        )
        if profile is None:
            for h in range(PARTIAL_COUNT):
                partial_tracks[h].append(0.0)
                ratio_tracks[h].append(
                    partials[h]["stable_ratio"] if partials[h] is not None else 1.0)
                stereo_tracks[h].append(
                    partials[h]["stable_stereo"] if partials[h] is not None else 0.0)
            for band in noise_tracks:
                band.append(0.0)
            for band in noise_pan_tracks:
                band.append(0.0)
            continue
        tf, ta, ts, tw, phase_spectrum, window_start_s = profile
        if frequency_profile is not None:
            ff, fa = frequency_profile[0], frequency_profile[1]
        else:
            ff, fa = freqs, amp
        left_profile = fft_profile(left, sr, onset_s + partial_centre, partial_window)
        right_profile = fft_profile(right, sr, onset_s + partial_centre, partial_window)
        residual = ta.copy()
        residual_left = left_profile[1].copy() if left_profile is not None else np.zeros_like(ta)
        residual_right = right_profile[1].copy() if right_profile is not None else np.zeros_like(ta)
        current_frequencies = []
        for h in range(1, PARTIAL_COUNT + 1):
            p = partials[h - 1]
            if p is None:
                partial_tracks[h - 1].append(0.0)
                ratio_tracks[h - 1].append(1.0)
                stereo_tracks[h - 1].append(0.0)
                current_frequencies.append(None)
                continue
            expected_hz = h * f0 * p["stable_ratio"]
            picked = peak_in_band(tf, ta, expected_hz, max(4.0, expected_hz * 0.025))
            if picked is None or picked[1] < sample_rms * 0.00004:
                partial_tracks[h - 1].append(0.0)
                ratio_tracks[h - 1].append(p["stable_ratio"])
                stereo_tracks[h - 1].append(p["stable_stereo"])
                current_frequencies.append(None)
                continue
            phz, amplitude, _ = picked
            envelope_at_time = float(np.interp(
                relative_time, ENVELOPE_TIMES, envelope, left=0.0, right=0.0))
            relative_amplitude = amplitude / max(sample_rms * envelope_at_time, 1e-12)
            partial_tracks[h - 1].append(float(relative_amplitude))
            frequency_peak = peak_in_band(
                ff, fa, expected_hz, max(4.0, expected_hz * 0.025))
            measured_hz = frequency_peak[0] if frequency_peak is not None else phz
            ratio_tracks[h - 1].append(float(measured_hz / (h * f0)))
            if time_index == 0:
                p["phase"] = float(np.angle(np.exp(1j * (
                    phase_spectrum[picked[2]] -
                    2.0 * math.pi * phz * (window_start_s - onset_s)))))
            if left_profile is not None and right_profile is not None:
                left_peak = peak_in_band(left_profile[0], left_profile[1], phz, max(4.0, phz * 0.025))
                right_peak = peak_in_band(right_profile[0], right_profile[1], phz, max(4.0, phz * 0.025))
                left_level = left_peak[1] if left_peak else 0.0
                right_level = right_peak[1] if right_peak else 0.0
                stereo_balance = (right_level - left_level) / max(right_level + left_level, 1e-15)
                if left_peak is not None:
                    radius_left = max(5.0, left_peak[0] * 0.007)
                    residual_left[np.abs(left_profile[0] - left_peak[0]) <= radius_left] = 0.0
                if right_peak is not None:
                    radius_right = max(5.0, right_peak[0] * 0.007)
                    residual_right[np.abs(right_profile[0] - right_peak[0]) <= radius_right] = 0.0
            else:
                stereo_balance = p["stable_stereo"]
            stereo_tracks[h - 1].append(float(np.clip(stereo_balance, -0.85, 0.85)))
            current_frequencies.append(phz)
            radius = max(5.0, phz * 0.007)
            residual[np.abs(tf - phz) <= radius] = 0.0

        residual_power = float(np.sum(residual * residual)) + 1e-30
        for band_index, (lo, hi) in enumerate(zip(NOISE_EDGES[:-1], NOISE_EDGES[1:])):
            mask = (tf >= lo) & (tf < min(hi, sr * 0.5))
            band_rms = math.sqrt(float(np.sum(residual[mask] ** 2)) * 2.0 /
                                 max(float(np.count_nonzero(mask)), 1))
            envelope_at_time = float(np.interp(
                relative_time, ENVELOPE_TIMES, envelope, left=0.0, right=0.0))
            noise_tracks[band_index].append(
                float(band_rms / max(sample_rms * envelope_at_time, 1e-12)))
            left_mask = ((left_profile[0] >= lo) &
                         (left_profile[0] < min(hi, sr * 0.5))) if left_profile is not None else mask
            right_mask = ((right_profile[0] >= lo) &
                          (right_profile[0] < min(hi, sr * 0.5))) if right_profile is not None else mask
            left_band_rms = math.sqrt(
                float(np.sum(residual_left[left_mask] ** 2)) * 2.0 /
                max(float(np.count_nonzero(left_mask)), 1))
            right_band_rms = math.sqrt(
                float(np.sum(residual_right[right_mask] ** 2)) * 2.0 /
                max(float(np.count_nonzero(right_mask)), 1))
            noise_pan = (right_band_rms - left_band_rms) / max(
                right_band_rms + left_band_rms, 1e-15)
            noise_pan_tracks[band_index].append(float(np.clip(noise_pan, -0.85, 0.85)))

        if time_index == BODY_MEASURE_INDEX:
            residual_stable = residual.astype(np.float32)
            residual_stable_left = residual_left.astype(np.float32)
            residual_stable_right = residual_right.astype(np.float32)
            residual_freqs = tf.astype(np.float32)

    # Fill any partial curves for missing partial slots and regularize frequency drift.
    for h, p in enumerate(partials):
        if p is None:
            continue
        ratios = np.asarray(ratio_tracks[h], dtype=np.float64)
        amplitudes = np.asarray(partial_tracks[h], dtype=np.float64)
        valid = amplitudes > 1e-6
        if np.any(valid):
            ratios[~valid] = np.interp(
                np.flatnonzero(~valid), np.flatnonzero(valid), ratios[valid],
                left=ratios[valid][0], right=ratios[valid][-1])
        ratios = np.clip(ratios, p["stable_ratio"] * 0.985, p["stable_ratio"] * 1.015)
        ratio_tracks[h] = ratios.tolist()
        partial_envelope = np.interp(
            PARTIAL_TIMES, ENVELOPE_TIMES, envelope, left=0.0, right=0.0)
        analysis_amplitudes = np.clip(amplitudes, 0.0, 64.0)
        p["decay_t20"], p["decay_fit_points"], p["decay_t20_fitted"] = partial_decay_fit_t20(
            PARTIAL_TIMES, analysis_amplitudes, partial_envelope, decay_t20)
        p["amplitude"] = np.clip(amplitudes, 0.0, 8.0).tolist()
        p["ratio"] = ratio_tracks[h]
        p["stereo"] = np.clip(np.asarray(stereo_tracks[h], dtype=np.float64), -0.85, 0.85).tolist()

    detected_partial_count = sum(1 for partial in partials if partial is not None)
    searchable_partial_count = sum(
        1 for harmonic in range(1, PARTIAL_COUNT + 1)
        if harmonic * f0 < sr * 0.47
    )
    partial_detection_ratio = (
        detected_partial_count / max(searchable_partial_count, 1)
    )

    # Calibrate the additive partial-bank level against the measured note RMS
    # at 330 ms, after the initial modeled attack has developed.
    calibration_time = 0.33
    partial_power = 0.0
    for partial in partials:
        if partial is not None:
            level = float(np.interp(
                calibration_time, PARTIAL_TIMES, partial["amplitude"],
                left=0.0, right=0.0))
            partial_power += level * level
    partial_rms_fraction = math.sqrt(max(0.5 * partial_power, 1e-12))
    sustain_gain = float(np.clip(1.0 / partial_rms_fraction, 0.5, 2.0))

    # Keep the spectral residual for shared modal-pole extraction.
    if residual_stable is None:
        residual_stable = np.zeros(FFT_SIZE // 2 + 1, dtype=np.float32)
        residual_stable_left = np.zeros_like(residual_stable)
        residual_stable_right = np.zeros_like(residual_stable)
        residual_freqs = np.fft.rfftfreq(FFT_SIZE, 1.0 / sr).astype(np.float32)
    stereo_corr = 0.0
    if np.std(left) > 1e-12 and np.std(right) > 1e-12:
        stereo_corr = float(np.corrcoef(left, right)[0, 1])
    mid = 0.5 * (left + right)
    side = 0.5 * (left - right)
    stereo_width_db = db(float(np.sqrt(np.mean(side * side) + 1e-30)) /
                         max(float(np.sqrt(np.mean(mid * mid) + 1e-30)), 1e-15))

    return {
        "file": Path(name).name,
        "midi": midi, "layer": layer, "sha256": hashlib.sha256(payload).hexdigest(),
        "sample_rate": sr, "subtype": info.subtype, "channels": info.channels,
        "stable_fft_window_seconds": stable_window,
        "partial_amplitude_window_seconds": partial_window,
        "frequency_tracking_window_seconds": frequency_window,
        "onset_seconds": onset_s,
        "onset_frame": int(round(onset_s * sr)),
        "duration": len(mono) / float(sr), "sample_rms": sample_rms,
        "peak_dbfs": db(float(np.max(np.abs(audio)))),
        "pitch_cents": 1200.0 * math.log2(f0 / f0_expected),
        "partial_detected_count": detected_partial_count,
        "partial_searchable_count": searchable_partial_count,
        "partial_detection_ratio": partial_detection_ratio,
        "sustain_gain": sustain_gain,
        "inharmonicity": inharmonicity, "attack": attack, "decay_t20": decay_t20,
        "envelope": envelope.tolist(), "partials": partials,
        "noise": [np.clip(np.asarray(track), 0.0, 8.0).tolist() for track in noise_tracks],
        "noise_stereo": [np.clip(np.asarray(track), -0.85, 0.85).tolist()
                         for track in noise_pan_tracks],
        "stereo_corr": stereo_corr, "stereo_width_db": stereo_width_db,
        "body_freqs": residual_freqs, "body_residual": residual_stable,
        "body_residual_left": residual_stable_left,
        "body_residual_right": residual_stable_right,
    }


def fmt(value: float) -> str:
    x = float(value)
    if not math.isfinite(x) or abs(x) < 1e-30:
        x = 0.0
    text = f"{x:.8g}"
    if "." not in text and "e" not in text.lower():
        text += ".0"
    return text + "f"


def percentile(values, q):
    clean = [float(v) for v in values if v is not None and math.isfinite(float(v))]
    return round(float(np.percentile(clean, q)), 5) if clean else None


def select_body_modes(measurements):
    profiles = [m for m in measurements
                if 48 <= m["midi"] <= 84 and m["layer"] in (2, 3, 4)]
    if not profiles:
        return list(BODY_FALLBACK)
    reference = np.asarray(profiles[0]["body_freqs"], dtype=np.float64)
    spectra = []
    for item in profiles:
        freq = np.asarray(item["body_freqs"], dtype=np.float64)
        spectrum = np.asarray(item["body_residual"], dtype=np.float64)
        if len(freq) == len(reference) and np.allclose(freq, reference):
            spectra.append(spectrum / max(float(np.max(spectrum)), 1e-12))
    if not spectra:
        return list(BODY_FALLBACK)
    aggregate = np.median(np.vstack(spectra), axis=0)
    lo = int(np.searchsorted(reference, 45.0))
    hi = int(np.searchsorted(reference, 2200.0))
    candidates = []
    for idx in range(max(2, lo + 1), min(hi - 1, len(aggregate) - 1)):
        if aggregate[idx] >= aggregate[idx - 1] and aggregate[idx] > aggregate[idx + 1]:
            candidates.append(idx)
    candidates.sort(key=lambda idx: float(aggregate[idx]), reverse=True)
    selected = []
    for idx in candidates:
        hz = float(reference[idx])
        if all(abs(hz - old) >= max(22.0, old * 0.035) for old in selected):
            selected.append(hz)
        if len(selected) == BODY_MODE_COUNT:
            break
    selected.sort()
    for hz in BODY_FALLBACK:
        if len(selected) >= BODY_MODE_COUNT:
            break
        if all(abs(hz - old) >= 22.0 for old in selected):
            selected.append(float(hz))
    return sorted(selected[:BODY_MODE_COUNT])


def create_header(measurements, output: Path, archive_name: str):
    if len(measurements) != 352:
        raise ValueError(f"expected 352 samples, got {len(measurements)}")
    keyed = {(m["midi"], m["layer"]): m for m in measurements}
    expected = {(n, layer) for n in EXPECTED_KEYS for layer in LAYERS}
    if set(keyed) != expected:
        raise ValueError(
            f"missing/extra key-layer pairs: missing={len(expected-set(keyed))}, "
            f"extra={len(set(keyed)-expected)}"
        )
    reference_rms = float(np.median([m["sample_rms"] for m in measurements]))
    body_freqs = select_body_modes(measurements)
    overall_decay = float(np.median([m["decay_t20"] for m in measurements]))
    body_tau = [float(np.clip(overall_decay * (0.16 - 0.0035 * i), 0.08, 0.65))
                for i in range(BODY_MODE_COUNT)]

    lines = [
        "#pragma once",
        "// Generated from all Meta Piano v1.0.1 stereo PCM_24 / 48 kHz source WAVs.",
        "// CC0-1.0 source; generated by tools/generate_meta_piano_data.py.",
        f"// Source archive: {archive_name}",
        "#include <cstddef>",
        "namespace fmvst { namespace pianodata {",
        "inline constexpr int kKeys = 88;",
        "inline constexpr int kLayers = 4;",
        f"inline constexpr int kPartials = {PARTIAL_COUNT};",
        f"inline constexpr int kEnvelopePoints = {len(ENVELOPE_TIMES)};",
        f"inline constexpr int kPartialPoints = {len(PARTIAL_TIMES)};",
        f"inline constexpr int kNoiseBands = {len(NOISE_EDGES) - 1};",
        f"inline constexpr int kBodyModes = {BODY_MODE_COUNT};",
        f"inline constexpr float kReferenceRms = {fmt(reference_rms)};",
        "inline constexpr int kMidi[kKeys] = { " + ", ".join(str(n) for n in EXPECTED_KEYS) + " };",
        "inline constexpr int kVelocity[kLayers] = { 16, 48, 80, 112 };",
        "inline constexpr float kEnvelopeTimes[kEnvelopePoints] = { " +
            ", ".join(fmt(v) for v in ENVELOPE_TIMES) + " };",
        "inline constexpr float kPartialTimes[kPartialPoints] = { " +
            ", ".join(fmt(v) for v in PARTIAL_TIMES) + " };",
        "inline constexpr float kNoiseHz[kNoiseBands + 1] = { " +
            ", ".join(fmt(v) for v in NOISE_EDGES) + " };",
        "inline constexpr float kBodyHz[kBodyModes] = { " +
            ", ".join(fmt(v) for v in body_freqs) + " };",
        "inline constexpr float kBodyTau[kBodyModes] = { " +
            ", ".join(fmt(v) for v in body_tau) + " };",
        "struct Partial { float phase, secondaryPhase, beatCents, unisonLevel, decayT20; float amplitude[kPartialPoints]; float ratio[kPartialPoints]; float stereo[kPartialPoints]; };",
        "struct Note { float cents, inharmonicity, attack, decayT20, rms, sustainGain, stereoCorr, stereoWidthDb; "
        "float envelope[kEnvelopePoints]; float noise[kNoiseBands][kPartialPoints]; "
        "float noisePan[kNoiseBands][kPartialPoints]; "
        "float bodyAmp[kBodyModes]; float bodyPan[kBodyModes]; Partial partial[kPartials]; };",
        "inline constexpr Note kNotes[kKeys][kLayers] = {",
    ]

    for midi in EXPECTED_KEYS:
        lines.append("  {")
        for layer in LAYERS:
            item = keyed[(midi, layer)]
            residual = np.asarray(item["body_residual"], dtype=np.float64)
            freqs = np.asarray(item["body_freqs"], dtype=np.float64)
            body_amp = []
            for mode in body_freqs:
                radius = max(8.0, mode * 0.025)
                mask = np.abs(freqs - mode) <= radius
                value = float(np.sqrt(np.sum(residual[mask] ** 2) /
                                      max(np.count_nonzero(mask), 1)))
                envelope_at_mode_time = float(np.interp(
                    BODY_MEASURE_TIME, ENVELOPE_TIMES, item["envelope"], left=0.0, right=0.0))
                normalized_mode = value / max(item["sample_rms"] * envelope_at_mode_time, 1e-12)
                body_amp.append(min(0.30, normalized_mode * 0.025))
            item["body_modes"] = body_amp
            body_pan = []
            residual_left = np.asarray(item["body_residual_left"], dtype=np.float64)
            residual_right = np.asarray(item["body_residual_right"], dtype=np.float64)
            for mode in body_freqs:
                radius = max(8.0, mode * 0.025)
                mask = np.abs(freqs - mode) <= radius
                left_level = float(np.sqrt(
                    np.sum(residual_left[mask] ** 2) / max(np.count_nonzero(mask), 1)))
                right_level = float(np.sqrt(
                    np.sum(residual_right[mask] ** 2) / max(np.count_nonzero(mask), 1)))
                body_pan.append(float(np.clip(
                    (right_level - left_level) / max(right_level + left_level, 1e-15),
                    -0.85, 0.85)))
            item["body_pan"] = body_pan
            lines.append("    {")
            scalar_fields = [
                item["pitch_cents"], item["inharmonicity"], item["attack"],
                item["decay_t20"], item["sample_rms"], item["sustain_gain"], item["stereo_corr"],
                item["stereo_width_db"],
            ]
            lines.append("      " + ", ".join(fmt(v) for v in scalar_fields) + ",")
            lines.append("      { " + ", ".join(fmt(v) for v in item["envelope"]) + " },")
            lines.append("      {")
            for band in item["noise"]:
                lines.append("        { " + ", ".join(fmt(min(0.18, v * 0.018)) for v in band) + " },")
            lines.append("      },")
            lines.append("      {")
            for band in item["noise_stereo"]:
                lines.append("        { " + ", ".join(fmt(v) for v in band) + " },")
            lines.append("      },")
            lines.append("      { " + ", ".join(fmt(v) for v in body_amp) + " },")
            lines.append("      { " + ", ".join(fmt(v) for v in body_pan) + " },")
            lines.append("      {")
            for partial in item["partials"]:
                if partial is None:
                    lines.append(
                        "        { 0.0f, 0.0f, 0.0f, 0.0f, 2.5f, { 0.0f }, { " +
                        ", ".join("1.0f" for _ in PARTIAL_TIMES) + " }, { 0.0f } },"
                    )
                else:
                    amps = [min(4.0, max(0.0, v)) for v in partial["amplitude"]]
                    ratios = [min(1.04, max(0.96, v)) for v in partial["ratio"]]
                    stereos = partial["stereo"]
                    lines.append(
                        "        { " + fmt(partial["phase"]) + ", " + fmt(partial["secondary_phase"]) + ", " + fmt(partial["beat"]) + ", " + fmt(partial["unison_level"]) + ", " + fmt(partial["decay_t20"]) +
                        ", { " + ", ".join(fmt(v) for v in amps) + " }, { " +
                        ", ".join(fmt(v) for v in ratios) + " }, { " +
                        ", ".join(fmt(v) for v in stereos) + " } },"
                    )
            lines.append("      }")
            lines.append("    },")
        lines.append("  },")
    lines += ["};", "} } // namespace fmvst::pianodata", ""]
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines), encoding="utf-8")
    return {
        "samples": len(measurements),
        "reference_rms": reference_rms,
        "body_modes_hz": body_freqs,
        "body_mode_tau_s": body_tau,
        "envelope_points": len(ENVELOPE_TIMES),
        "partial_time_points": len(PARTIAL_TIMES),
        "partial_slots_per_note": PARTIAL_COUNT,
        "noise_bands": len(NOISE_EDGES) - 1,
        "output_bytes": output.stat().st_size,
        "sha256": hashlib.sha256(output.read_bytes()).hexdigest(),
    }


def download_release(path: Path) -> Path:
    api = f"https://api.github.com/repos/{RELEASE_REPO}/releases/tags/{RELEASE_TAG}"
    req = urllib.request.Request(api, headers={
        "Accept": "application/vnd.github+json",
        "User-Agent": "op1-meta-piano-measurement",
        "X-GitHub-Api-Version": "2022-11-28",
    })
    with urllib.request.urlopen(req, timeout=60) as response:
        release = json.loads(response.read().decode("utf-8"))
    assets = [a for a in release.get("assets", []) if a.get("name") == ASSET_NAME]
    if not assets:
        raise RuntimeError(f"release asset {ASSET_NAME} not found")
    path.parent.mkdir(parents=True, exist_ok=True)
    req = urllib.request.Request(assets[0]["browser_download_url"],
                                 headers={"User-Agent": "op1-meta-piano-measurement"})
    with urllib.request.urlopen(req, timeout=180) as response, path.open("wb") as stream:
        while True:
            chunk = response.read(1024 * 1024)
            if not chunk:
                break
            stream.write(chunk)
    return path


def verify_checksums(zf: zipfile.ZipFile):
    try:
        manifest = zf.read("SHA256SUMS").decode("utf-8")
    except KeyError:
        return
    expected = {}
    for line in manifest.splitlines():
        parts = line.strip().split()
        if len(parts) == 2:
            expected[parts[1].lstrip("*")] = parts[0].lower()
    for name in zf.namelist():
        base = Path(name).name
        if base in expected and base.lower().endswith(".wav"):
            if hashlib.sha256(zf.read(name)).hexdigest().lower() != expected[base]:
                raise ValueError(f"source SHA-256 mismatch: {base}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", type=Path, help="full Meta Piano WAV release ZIP")
    parser.add_argument("--download", action="store_true")
    parser.add_argument("--cache", type=Path, default=Path(".cache/meta-piano-wav.zip"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--measurements", type=Path,
                        help="optional complete per-key/velocity measurement JSON dataset")
    args = parser.parse_args()

    archive = args.input
    if args.download:
        if not args.cache.exists() or args.cache.stat().st_size == 0:
            archive = download_release(args.cache)
        else:
            archive = args.cache
    if archive is None or not archive.is_file():
        raise SystemExit("provide --input <WAV ZIP> or use --download")

    measurements = []
    failures = []
    with zipfile.ZipFile(archive) as zf:
        verify_checksums(zf)
        wav_names = [name for name in zf.namelist() if name.lower().endswith(".wav")]
        for name in wav_names:
            try:
                measurements.append(analyze_wav(name, zf.read(name)))
            except Exception as exc:
                failures.append({"file": name, "error": str(exc)})
    measurements.sort(key=lambda m: (m["midi"], m["layer"]))
    if failures:
        raise RuntimeError(json.dumps(failures[:20], indent=2))
    result = create_header(measurements, args.output, archive.name)
    result["source_release"] = RELEASE_TAG
    result["source_archive"] = archive.name
    result["source_zip_sha256"] = hashlib.sha256(archive.read_bytes()).hexdigest()
    result["sample_sha256"] = {
        f"{m['midi']}-{m['layer']}": m["sha256"] for m in measurements
    }
    result["summary"] = {
        "duration_s": {
            "median": percentile([m["duration"] for m in measurements], 50),
            "p95": percentile([m["duration"] for m in measurements], 95),
        },
        "attack_ms": {
            "median": percentile([m["attack"] * 1000.0 for m in measurements], 50),
            "p10": percentile([m["attack"] * 1000.0 for m in measurements], 10),
            "p90": percentile([m["attack"] * 1000.0 for m in measurements], 90),
        },
        "pitch_cents": {
            "median": percentile([m["pitch_cents"] for m in measurements], 50),
            "p10": percentile([m["pitch_cents"] for m in measurements], 10),
            "p90": percentile([m["pitch_cents"] for m in measurements], 90),
        },
        "inharmonicity": {
            "median": percentile([m["inharmonicity"] for m in measurements], 50),
            "p10": percentile([m["inharmonicity"] for m in measurements], 10),
            "p90": percentile([m["inharmonicity"] for m in measurements], 90),
        },
        "partial_detection_ratio": {
            "median": percentile([m["partial_detection_ratio"] for m in measurements], 50),
            "p10": percentile([m["partial_detection_ratio"] for m in measurements], 10),
            "p90": percentile([m["partial_detection_ratio"] for m in measurements], 90),
        },
        "sustain_gain": {
            "median": percentile([m["sustain_gain"] for m in measurements], 50),
            "p10": percentile([m["sustain_gain"] for m in measurements], 10),
            "p90": percentile([m["sustain_gain"] for m in measurements], 90),
        },
        "partial_decay_t20_seconds": {
            "median": percentile([
                p["decay_t20"] for m in measurements for p in m["partials"] if p is not None
            ], 50),
            "p10": percentile([
                p["decay_t20"] for m in measurements for p in m["partials"] if p is not None
            ], 10),
            "p90": percentile([
                p["decay_t20"] for m in measurements for p in m["partials"] if p is not None
            ], 90),
        },
        "partial_decay_fit_points": {
            "median": percentile([
                p["decay_fit_points"] for m in measurements for p in m["partials"] if p is not None
            ], 50),
            "p10": percentile([
                p["decay_fit_points"] for m in measurements for p in m["partials"] if p is not None
            ], 10),
            "p90": percentile([
                p["decay_fit_points"] for m in measurements for p in m["partials"] if p is not None
            ], 90),
        },
        "partial_decay_t20_fit_success_ratio": percentile([
            1.0 if p["decay_t20_fitted"] else 0.0
            for m in measurements for p in m["partials"] if p is not None
        ], 50),
        "decay_t20_s": {
            "median": percentile([m["decay_t20"] for m in measurements], 50),
            "p10": percentile([m["decay_t20"] for m in measurements], 10),
            "p90": percentile([m["decay_t20"] for m in measurements], 90),
        },
        "layers": {
            str(layer): {
                "samples": sum(1 for m in measurements if m["layer"] == layer),
                "median_rms_dbfs": percentile(
                    [db(m["sample_rms"]) for m in measurements if m["layer"] == layer], 50),
            } for layer in LAYERS
        },
    }
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if args.measurements:
        args.measurements.parent.mkdir(parents=True, exist_ok=True)
        details = {
            "source_release": RELEASE_TAG,
            "source_archive": archive.name,
            "source_zip_sha256": result["source_zip_sha256"],
            "measurement_schema": {
                "partial_count": PARTIAL_COUNT,
                "sustain_gain_calibration_time_seconds": 0.33,
                "partial_decay_t20_fit": {
                    "start_seconds": 0.20,
                    "end_seconds": 10.5,
                    "minimum_peak_relative_level": 0.015,
                    "minimum_points": 4,
                    "fallback": "note_decay_t20",
                },
                "exponential_t20_to_t60_factor": 3.0,
                "partial_amplitude_window_range_seconds": [MIN_PARTIAL_WINDOW_SECONDS, TRACK_WINDOW_SECONDS],
                "partial_time_seconds": PARTIAL_TIMES,
                "envelope_time_seconds": ENVELOPE_TIMES,
                "noise_band_edges_hz": NOISE_EDGES,
                "body_mode_frequencies_hz": result["body_modes_hz"],
            },
            "samples": [],
        }
        for item in measurements:
            details["samples"].append({
                "file": item["file"],
                "midi": item["midi"],
                "velocity_layer": item["layer"],
                "sha256": item["sha256"],
                "sample_rate": item["sample_rate"],
                "subtype": item["subtype"],
                "channels": item["channels"],
                "stable_fft_window_seconds": item["stable_fft_window_seconds"],
                "partial_amplitude_window_seconds": item["partial_amplitude_window_seconds"],
                "frequency_tracking_window_seconds": item["frequency_tracking_window_seconds"],
                "onset_seconds": item["onset_seconds"],
                "onset_frame": item["onset_frame"],
                "duration_seconds": item["duration"],
                "peak_dbfs": item["peak_dbfs"],
                "sample_rms": item["sample_rms"],
                "pitch_cents": item["pitch_cents"],
                "partial_detected_count": item["partial_detected_count"],
                "partial_searchable_count": item["partial_searchable_count"],
                "partial_detection_ratio": item["partial_detection_ratio"],
                "sustain_gain": item["sustain_gain"],
                "inharmonicity": item["inharmonicity"],
                "attack_seconds": item["attack"],
                "decay_t20_seconds": item["decay_t20"],
                "stereo_correlation": item["stereo_corr"],
                "stereo_width_db": item["stereo_width_db"],
                "envelope_rms_relative_to_sample_rms": item["envelope"],
                "partials": item["partials"],
                "partial_decay_fit_points": [
                    p["decay_fit_points"] if p is not None else 0
                    for p in item["partials"]
                ],
                "partial_decay_t20_fitted": [
                    p["decay_t20_fitted"] if p is not None else False
                    for p in item["partials"]
                ],
                "noise_band_rms_relative_to_sample_rms": item["noise"],
                "noise_band_stereo_balance": item["noise_stereo"],
                "body_mode_excitation": item["body_modes"],
                "body_mode_stereo_balance": item["body_pan"],
            })
        payload = json.dumps(details, separators=(",", ":"), ensure_ascii=False, allow_nan=False)
        args.measurements.write_text(payload + "\n", encoding="utf-8")
        result["measurement_details_file"] = args.measurements.name
        result["measurement_details_bytes"] = args.measurements.stat().st_size
        result["measurement_details_sha256"] = hashlib.sha256(
            args.measurements.read_bytes()).hexdigest()
        if args.report:
            args.report.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({k: v for k, v in result.items() if k != "sample_sha256"}, indent=2))
    print(f"Generated {args.output} from {len(measurements)} measured WAV files")


if __name__ == "__main__":
    main()
