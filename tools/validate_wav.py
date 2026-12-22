#!/usr/bin/env python3
"""Validate the standalone piano demo WAV without third-party dependencies."""
from __future__ import annotations

import math
import struct
import sys
import wave
from pathlib import Path


def fail(message: str) -> None:
    raise SystemExit(f"WAV validation failed: {message}")


def main() -> None:
    if len(sys.argv) != 2:
        fail("usage: validate_wav.py <piano.wav>")

    path = Path(sys.argv[1])
    if not path.is_file():
        fail(f"file not found: {path}")

    try:
        with wave.open(str(path), "rb") as wav:
            channels = wav.getnchannels()
            sample_width = wav.getsampwidth()
            sample_rate = wav.getframerate()
            frames = wav.getnframes()
            compression = wav.getcomptype()
            payload = wav.readframes(frames)
    except (wave.Error, EOFError, OSError) as exc:
        fail(f"invalid or truncated WAV: {exc}")

    if compression != "NONE":
        fail(f"expected uncompressed PCM, got {compression}")
    if (channels, sample_width, sample_rate) != (2, 2, 48000):
        fail(
            "expected stereo 16-bit PCM at 48 kHz, got "
            f"{channels} channel(s), {sample_width * 8}-bit, {sample_rate} Hz"
        )
    expected_bytes = frames * channels * sample_width
    if len(payload) != expected_bytes:
        fail(f"data chunk length mismatch: {len(payload)} != {expected_bytes}")

    duration = frames / sample_rate
    if not 13.5 <= duration <= 14.5:
        fail(f"expected approximately 14 seconds, got {duration:.3f} seconds")
    if not payload or len(payload) % 2:
        fail("PCM payload is empty or has an incomplete sample")

    peak = 0
    sum_squares = 0
    sample_count = 0
    for (sample,) in struct.iter_unpack("<h", payload):
        magnitude = abs(sample)
        peak = max(peak, magnitude)
        sum_squares += sample * sample
        sample_count += 1

    rms = math.sqrt(sum_squares / max(1, sample_count))
    if peak < 512:
        fail(f"demo appears silent or too quiet (peak={peak})")
    if rms < 5.0:
        fail(f"demo average signal level is unexpectedly low (RMS={rms:.2f})")

    print(
        f"WAV OK: {channels}ch, {sample_rate} Hz, 16-bit, "
        f"{duration:.2f}s, peak={peak}, RMS={rms:.1f}"
    )


if __name__ == "__main__":
    main()
