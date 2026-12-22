#!/usr/bin/env python3
"""Fit a parametric piano model to recordings and emit src/data/PianoData.h.

Input: Salamander Grand Piano v3 samples (Alexander Holm, CC BY 3.0). Only fitted
numbers are written out; no audio is copied into the plugin.
Usage: python3 -I tools/analyze_piano.py <Samples dir> src/data/PianoData.h
"""
import os, re, subprocess, sys
import numpy as np
from concurrent.futures import ProcessPoolExecutor
from scipy import signal, optimize

SR = 48000
NPART = 128
NOISE_EDGES = [40, 120, 300, 700, 1500, 3000, 6000, 12000]
NAMES = {'C': 0, 'D#': 3, 'F#': 6, 'A': 9}
LAYERS = [4, 8, 12, 16]

def load(path):
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-t', '12', '-f', 'f32le',
                          '-ac', '2', '-ar', str(SR), '-'], capture_output=True, check=True).stdout
    x = np.frombuffer(raw, np.float32).reshape(-1, 2).astype(float)
    env = np.abs(x).max(axis=1)
    onset = max(0, int(np.argmax(env > 0.05 * env[:SR].max())) - 96)
    return x[onset:]

def peak(spec, df, f, width):
    lo, hi = max(1, int((f - width) / df)), min(len(spec) - 2, int((f + width) / df) + 1)
    if hi <= lo: return None
    k = lo + int(np.argmax(spec[lo:hi]))
    a, b, c = np.log(spec[k-1:k+2] + 1e-20)
    d = 0.5 * (a - c) / (a - 2*b + c) if (a - 2*b + c) != 0 else 0
    return (k + d) * df, spec[k]

def partial_freqs(mono, f_nom):
    """Return f0 and inharmonicity B from f_n = n f0 sqrt(1 + B n^2)."""
    seg = mono[int(.05*SR):int(.05*SR) + (1 << 16)]
    spec = np.abs(np.fft.rfft(seg * np.hanning(len(seg)), 1 << 18))
    df = SR / (1 << 18)
    f0, B = f_nom, 0.0002 if f_nom < 200 else 0.0004 * (f_nom / 261.6) ** 1.6
    ns, fs, ws = [], [], []
    for n in range(1, NPART + 1):
        pred = n * f0 * np.sqrt(1 + B * n * n)
        if pred > 15000: break
        got = peak(spec, df, pred, min(0.3 * f0, 0.006 * pred + 2))
        if got is None: continue
        local = np.median(spec[int(max(1, (pred - f0/2)/df)):int((pred + f0/2)/df) + 1])
        if got[1] < 8 * local: continue
        ns.append(n); fs.append(got[0]); ws.append(np.sqrt(got[1]))
        if len(ns) >= 3:
            a = np.array(ns, float); y = (np.array(fs) / a) ** 2
            slope, icpt = np.polyfit(a*a, y, 1, w=np.array(ws))
            if icpt > 0:
                f0 = np.sqrt(icpt); B = float(np.clip(slope / icpt, 1e-5, 0.012))
    if abs(1200*np.log2(f0 / f_nom)) > 60: f0 = f_nom
    return f0, B, dict(zip(ns, fs))

def envelope(x, f, bw):
    """Complex demodulation of one partial; returns (times, amplitude)."""
    t = np.arange(len(x)) / SR
    z = x * np.exp(-2j*np.pi*f*t)
    win = int(np.clip(SR * 2.0 / bw, 256, 24000))
    w = np.hanning(win); w /= w.sum()
    y = signal.fftconvolve(z, w, mode='same')
    hop = 480
    idx = np.arange(int(.012*SR), len(x) - win//2, hop)
    return idx / SR, 2 * np.abs(y[idx])

def fit_decay(t, a, floor):
    """a(t) ~ a1 exp(-t/T1) + a2 exp(-t/T2), fitted on log amplitude."""
    good = a > floor * 2.5
    end = len(a) if good.all() else max(int(np.argmin(good)), 8)
    t, a = t[:end], a[:end]
    if len(a) < 8 or a.max() <= 0: return None
    peak_a = a[:20].max()
    def res(p):
        a1, a2, T1, T2 = np.exp(p)
        return (np.log(a1*np.exp(-t/T1) + a2*np.exp(-t/T2) + floor) - np.log(a + floor)) * np.sqrt(np.exp(-t/6) + .4)
    p0 = np.log([peak_a*.8, peak_a*.2, .6, 6.0])
    lo = np.log([peak_a*1e-3, peak_a*1e-3, .03, .25]); hi = np.log([peak_a*3, peak_a*2, 8, 60])
    sol = optimize.least_squares(res, np.clip(p0, lo, hi), bounds=(lo, hi), loss='soft_l1', max_nfev=60)
    a1, a2, T1, T2 = np.exp(sol.x)
    if T1 > T2: a1, a2, T1, T2 = a2, a1, T2, T1
    r = np.log(a + floor) - np.log(a1*np.exp(-t/T1) + a2*np.exp(-t/T2) + floor)
    beat = 0.0
    if len(r) > 64:
        r = r - np.polyval(np.polyfit(t, r, 2), t)
        S = np.abs(np.fft.rfft(r * np.hanning(len(r)), 4096)); fr = np.fft.rfftfreq(4096, .01)
        band = (fr > .25) & (fr < 8)
        beat = float(fr[band][np.argmax(S[band])])
    first = t < 1.0
    model = a1*np.exp(-t[first]/T1) + a2*np.exp(-t[first]/T2)
    k = float(np.clip(np.sqrt(np.mean(a[first]**2) / (np.mean(model**2) + 1e-20)), .3, 1.4))
    return a1*k, a2*k, T1, T2, beat

def analyze(path, midi):
    x = load(path); mono = x.mean(axis=1)
    f_nom = 440 * 2 ** ((midi - 69) / 12)
    f0, B, found = partial_freqs(mono, f_nom)
    rows = np.zeros((NPART, 6))
    for n in range(1, NPART + 1):
        f = found.get(n, n * f0 * np.sqrt(1 + B*n*n))
        if f > 16000: break
        bw = min(0.45 * f0, 40)
        t, al = envelope(x[:, 0], f, bw); _, ar = envelope(x[:, 1], f, bw)
        a = np.sqrt((al**2 + ar**2) / 2)
        _, side = envelope(mono, f + .5 * f0, bw)
        floor = max(np.percentile(side[len(side)//2:], 30), 2e-6)
        fit = fit_decay(t, a, floor)
        if fit is None or a[:30].max() < floor * 3: continue
        early = slice(0, 100)
        el, er = np.sqrt(np.mean(al[early]**2)), np.sqrt(np.mean(ar[early]**2))
        rows[n-1] = [*fit, (er - el) / (er + el + 1e-12)]
    seg = mono[:int(.12*SR)]
    N = 1 << 16
    S = np.fft.rfft(seg * signal.windows.tukey(len(seg), .1), N); fr = np.fft.rfftfreq(N, 1/SR)
    keep = np.ones(len(fr))
    for n in range(1, NPART + 1):
        f = found.get(n, n * f0 * np.sqrt(1 + B*n*n))
        keep[np.abs(fr - f) < min(max(18, .006*f), .35*f0)] = 0
    res = np.fft.irfft(S * keep)[:len(seg)]
    noise = []
    for lo, hi in zip(NOISE_EDGES[:-1], NOISE_EDGES[1:]):
        sos = signal.butter(2, [lo, hi], 'bandpass', fs=SR, output='sos')
        y = signal.sosfilt(sos, res)
        noise.append(float(np.sqrt(np.mean(y[:int(.03*SR)]**2))))
    return f0, B, rows, noise

def main(folder, out):
    notes = {}
    for name in os.listdir(folder):
        m = re.match(r'(C|D#|F#|A)(\d)v(\d+)\.flac$', name)
        if m and int(m[3]) in LAYERS:
            midi = 12 * (int(m[2]) + 1) + NAMES[m[1]]
            notes.setdefault(midi, {})[int(m[3])] = os.path.join(folder, name)
    keys = sorted(k for k in notes if len(notes[k]) == len(LAYERS))
    results = {}
    with ProcessPoolExecutor() as pool:
        jobs = {(k, v): pool.submit(analyze, notes[k][v], k) for k in keys for v in LAYERS}
    for k in keys:
        results[k] = [jobs[k, v].result() for v in LAYERS]
        f0, B, rows, _ = results[k][2]
        print(f'midi {k:3d} f0 {f0:8.2f} B {B:.5f} partials {int((rows[:,0] > 0).sum())}', flush=True)
    out_dir = os.path.dirname(os.path.abspath(out))
    chunk_size = 2
    chunks = [keys[i:i + chunk_size] for i in range(0, len(keys), chunk_size)]
    with open(out, 'w') as f:
        f.write('// GENERATED by tools/analyze_piano.py -- do not edit.\\n')
        f.write('// Parameters fitted to the Salamander Grand Piano v3 by Alexander Holm (CC BY 3.0).\\n')
        f.write('#pragma once\\n\\nnamespace fmvst::pianodata {\\n')
        f.write(f'constexpr int kKeys = {len(keys)}, kLayers = {len(LAYERS)}, kPartials = {NPART}, kNoiseBands = {len(NOISE_EDGES)-1};\\n')
        f.write('constexpr int kMidi[kKeys] = {' + ', '.join(map(str, keys)) + '};\\n')
        f.write('constexpr float kVelocity[kLayers] = {' + ', '.join(str(8*v - 2) for v in LAYERS) + '};\\n')
        f.write('constexpr float kNoiseHz[kNoiseBands + 1] = {' + ', '.join(map(str, NOISE_EDGES)) + '};\\n')
        f.write('struct Partial { float a1, a2, t1, t2, beat, balance; };\\n')
        f.write('struct Note { float cents, inharmonicity; float noise[kNoiseBands]; Partial partial[kPartials]; };\\n')
        f.write('inline constexpr Note kNotes[kKeys][kLayers] = {\\n')
        for idx in range(len(chunks)):
            f.write(f'#include "PianoData.part{idx:02d}.inc"\\n')
        f.write('};\\n} // namespace fmvst::pianodata\\n')

    for idx, chunk in enumerate(chunks):
        part_path = os.path.join(out_dir, f'PianoData.part{idx:02d}.inc')
        with open(part_path, 'w') as f:
            for k in chunk:
                f.write(' {\\n')
                for f0, B, rows, noise in results[k]:
                    cents = 1200 * np.log2(f0 / (440 * 2 ** ((k - 69) / 12)))
                    f.write(f'  {{{cents:.2f}f,{B:.6f}f,{{' + ','.join(f'{v:.3e}f' for v in noise) + '},{')
                    partials = []
                    for row in rows:
                        if not np.any(row):
                            partials.append('{}')
                        else:
                            partials.append('{%.3ef,%.3ef,%.3ff,%.3ff,%.2ff,%.2ff}' % tuple(row))
                    f.write(','.join(partials))
                    f.write('}},\\n')
                f.write(' },\\n')

if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit("usage: analyze_piano.py <samples-dir> <output-header>")
    main(sys.argv[1], sys.argv[2])