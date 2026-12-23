// Time-varying Meta Piano additive voice.
// Each partial follows measured amplitude/frequency trajectories, while
// measured transient envelope, noise bands, stereo balance and body-mode
// excitation are rendered continuously at the host sample rate.
#pragma once
#include "DataInterface.h"
#include "PianoTone.h"
#include "../dsp/Simd.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace fmvst {

class PianoVoice {
public:
    static constexpr int kOsc = PianoModel::partials() * 2;
    static constexpr int kBody = PianoModel::bodyModes();
    static constexpr int kPartialStride = (PianoModel::partials() + 7) & ~7;

    bool active = false, held = false, sustained = false, dying = false;
    int channel = 0, note = 0;
    uint64_t age = 0;
    float level = 0.f;

    double glide = 1.0, glideTime = 0.0, glideAge = 0.0;
    double detune = 1.0;

    void prepare(double rate) {
        PianoModel::preload();
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0)
            ? rate : 48000.0;
        active = held = sustained = dying = damping = false;
        age = 0;
        level = 0.f;
        t = 0;
        count = used = blocks = 0;
        frequencyPartialSegment = 0;
        fade = 1.f;
        fadeStep = 0.f;
        masterGain = 0.f;
        softAmt = 0.f;
        sustainAmount = 0.f;
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
        for (auto& z : band)
            z = {};
    }

    int oscillators() const { return used; }

    void start(int ch, int n, int velocity, const PianoTone& tone,
               uint64_t stamp, float softPedal = 0.f) {
        n = std::clamp(n, 21, 108);
        velocity = std::clamp(velocity, 1, 127);
        channel = ch;
        note = n;
        age = stamp;
        active = held = true;
        sustained = dying = damping = false;
        sustainAmount = 0.f;
        t = 0;
        frequencyPartialSegment = 0;
        count = 0;
        activePartialMask.fill(0);
        activePartialCount = 0;
        blocks = 0;
        fade = 1.f;
        rng = (uint32_t(stamp) * 2654435761u) | 1u;
        softAmt = std::clamp(softPedal, 0.f, 1.f);

        // The measured velocity split remains the principal source of dynamics.
        // The felt soft pedal makes a small layer shift and trims the excitation.
        const int effectiveVelocity = std::clamp(
            velocity - int(std::lround(8.f * softAmt)), 1, 127);

        measured = PianoModel::lookup(n, effectiveVelocity);
        f0 = 440.0 * std::pow(
            2.0, (n - 69) / 12.0 + measured.cents / 1200.0);
        // Restore the measured absolute note RMS to the normalized synthesis
        // partials, noise bands and resonant-body model.
        masterGain = measured.rms * measured.sustainGain * (1.f - 0.18f * softAmt);
        {
            double totalWidthEnergy = 0.0;
            double sideWidthEnergy = 0.0;
            constexpr float calibrationTime = 0.33f;
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const double amplitude = PianoModel::partialAmplitude(
                    measured, h, calibrationTime);
                const double pan = PianoModel::partialStereo(
                    measured, h, calibrationTime);
                const double energy = amplitude * amplitude;
                totalWidthEnergy += energy;
                sideWidthEnergy += energy * pan * pan;
            }
            for (int bandIndex = 0; bandIndex < PianoModel::noiseBands(); ++bandIndex) {
                const double amplitude = PianoModel::noiseAmplitude(
                    measured, bandIndex, calibrationTime);
                const double pan = PianoModel::noiseStereo(
                    measured, bandIndex, calibrationTime);
                const double energy = amplitude * amplitude;
                totalWidthEnergy += energy;
                sideWidthEnergy += energy * pan * pan;
            }
            for (int mode = 0; mode < PianoModel::bodyModes(); ++mode) {
                const double energy = measured.bodyAmp[mode] * measured.bodyAmp[mode];
                const double pan = measured.bodyPan[mode];
                totalWidthEnergy += energy;
                sideWidthEnergy += energy * pan * pan;
            }
            const float estimatedWidth = totalWidthEnergy > 1e-12
                ? float(std::sqrt(sideWidthEnergy / totalWidthEnergy)) : 0.15f;
            const float targetWidth = std::pow(10.f, measured.stereoWidthDb / 20.f);
            stereoWidthCorrection = std::clamp(
                targetWidth / std::max(estimatedWidth, 0.04f), 0.5f, 1.8f);
        }
        partialDamperState.fill(1.f);
        bodyDamperState = 1.f;
        prepareDamperSteps();
        updateDamperSteps(0.f);

        for (int h = 0; h < PianoModel::partials(); ++h) {
            const auto& p = measured.partial[h];
            float maxAmplitude = 0.f;
            for (int point = 0; point < PianoModel::partialPoints(); ++point)
                maxAmplitude = std::max(maxAmplitude, p.amplitude[point]);
            if (maxAmplitude < 1e-5f)
                continue;

            const float ratio = PianoModel::partialRatio(measured, h, 0.16f);
            const float frequency = float((h + 1) * f0 * ratio);
            if (frequency >= std::min(19000.0, sr * 0.46))
                continue;

            float splitCents = std::clamp(p.beatCents, -12.f, 12.f);
            float splitSign = splitCents < 0.f ? -1.f : 1.f;
            if (std::fabs(splitCents) < 0.05f)
                splitSign = (h & 1) ? 1.f : -1.f;
            splitCents += splitSign * 0.70f * softAmt;

            // The stable spectrum reveals the second unison-string peak.
            // Normalize the measured pair by power so adding the companion
            // preserves the note's local partial energy instead of doubling it.
            const float naturalUnison = std::clamp(p.unisonLevel, 0.f, 0.90f);
            const float unisonLevel = std::clamp(naturalUnison + 0.16f * softAmt, 0.f, 0.95f);
            const float normalizer = 1.f / std::sqrt(1.f + unisonLevel * unisonLevel);
            const float timbreGain = partialGain(frequency, tone);
            add(frequency, normalizer * timbreGain, h, 0.f, 1.0f, p.phase);
            const double companionHz = frequency * std::exp2(double(splitCents) / 1200.0);
            if (unisonLevel > 0.015f && companionHz < std::min(19000.0, sr * 0.46)) {
                add(float(companionHz), unisonLevel * normalizer * timbreGain,
                    h, splitCents, -0.65f, p.secondaryPhase);
            }
        }

        used = align8(count);
        for (int i = count; i < used; ++i) {
            clearOscillator(i);
        }
        for (int i = used; i < kOsc; ++i)
            clearOscillator(i);
        rebuildActivePartialEnvelopeCache();

        for (int b = 0; b < PianoModel::noiseBands(); ++b)
            configureNoiseBand(b);

        const float registerPan = std::clamp((n - 64) / 44.f, -1.f, 1.f);
        for (int m = 0; m < kBody; ++m) {
            const double modeHz = PianoModel::bodyModeHz(m);
            const double tau = std::clamp<double>(PianoModel::bodyModeTau(m), 0.06, 1.2);
            const double om = 6.283185307179586 * modeHz / sr;
            const double radius = std::exp(-1.0 / (tau * sr));
            const float amplitude = measured.bodyAmp[m] * masterGain
                                  * (0.82f + 0.34f * tone.warmth)
                                  * (1.f - 0.12f * softAmt);
            bre[m] = amplitude * std::cos(float(0.3 * random()));
            bim[m] = amplitude * std::sin(float(0.3 * random()));
            bcr[m] = float(radius * std::cos(om));
            bci[m] = float(radius * std::sin(om));
            const float modePan = std::clamp(
                measured.bodyPan[m] + 0.10f * registerPan, -0.80f, 0.80f);
            const float modePanNorm = 1.f / std::sqrt(1.f + modePan * modePan);
            bodyLeft[m] = (1.f - modePan) * modePanNorm;
            bodyRight[m] = (1.f + modePan) * modePanNorm;
        }
        // Zero SIMD padding lanes beyond kBody so 8-wide loads are clean
        for (int m = kBody; m < int((kBody + 7) & ~7); ++m) {
            bre[m] = bim[m] = bcr[m] = bci[m] = bodyLeft[m] = bodyRight[m] = 0.f;
        }

        fade = 1.f;
        fadeStep = 0.f;
        damping = false;
        glide = glideCurrent = glideStart = glideTarget = 1.0;
        glideTime = glideAge = 0.0;
        detune = 1.0;
        updateOscillatorFrequencies(0.f);
    }

    void release() {
        held = false;
        sustained = note < 90 && sustainAmount > 0.005f;
        if (note < 90)
            beginDamper();
        // The upper register is mapped as undamped one-shot material.
    }

    void setSustain(bool on) {
        setSustainAmount(on ? 1.f : 0.f);
    }

    void setSustainAmount(float amount) {
        sustainAmount = std::isfinite(amount) ? std::clamp(amount, 0.f, 1.f) : 0.f;
        sustained = note < 90 && !held && sustainAmount > 0.005f;
        if (!held && note < 90) {
            if (!damping)
                beginDamper();
            else
                updateDamperSteps(sustainAmount);
        }
    }

    float sustainPedalAmount() const { return sustainAmount; }
    float measuredStereoWidthCorrection() const { return stereoWidthCorrection; }

    void kill() {
        if (!dying) {
            dying = true;
            fadeStep = float(1.0 / (0.006 * sr));
        }
    }

    void setGlide(double ratio, double seconds) {
        const double target = (std::isfinite(ratio) && ratio > 0.0)
            ? std::clamp(ratio, 0.25, 4.0) : 1.0;
        const double duration = (std::isfinite(seconds) && seconds > 0.0)
            ? std::clamp(seconds, 0.001, 10.0) : 0.0;
        glideStart = glideCurrent;
        glideTarget = target;
        glide = target;
        glideTime = duration;
        glideAge = 0.0;
        if (duration <= 0.0) {
            glideCurrent = target;
            updateOscillatorFrequencies(float(double(t) / sr));
        }
    }

    void render(float* left, float* right, int n, float mixGain = 1.f) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr)
            return;
        if (!held && !sustained && !damping && note < 90)
            beginDamper();

        updateGlide(n);
        const float startSeconds = float(double(t) / sr);
        updateOscillatorFrequencies(startSeconds);

        // ---- Envelope precomputation (segment is nearly constant inside a chunk) ----
        // The k < n loop below writes every element consumed by this render
        // call. Do not clear these stack buffers before filling them.
        float partialEnvelope[kChunk][PianoModel::partials()];
        float noiseEnvelope[PianoModel::noiseBands()][kChunk];
        float noisePanEnvelope[PianoModel::noiseBands()][kChunk];
        float noteEnvelope[kChunk];
        // Only active partial damper lanes are copied. Partial amplitude curves
        // are cached in compact slot order and interpolated eight at a time.
        alignas(32) std::array<float, kPartialStride> partialDamper {};
        alignas(32) std::array<float, kPartialStride> partialDamperStepActive {};
        float bodyDamper = 1.f;
        if (damping) {
            for (int slot = 0; slot < activePartialCount; ++slot) {
                const int harmonic = activePartialIndex[slot];
                partialDamper[slot] = partialDamperState[harmonic];
                partialDamperStepActive[slot] = partialDamperStep[harmonic];
            }
            bodyDamper = bodyDamperState;
        }

        // Locate segments once at block start; advance only when needed.
        int envelopeSegment = 0;
        int partialSegment = 0;
        {
            const float startSec = float(double(t) / sr);
            float ef = 0.f, pf = 0.f;
            locateCurve(pianodata::kEnvelopeTimes, PianoModel::envelopePoints(),
                        startSec, envelopeSegment, ef);
            locateCurve(pianodata::kPartialTimes, PianoModel::partialPoints(),
                        startSec, partialSegment, pf);
        }

        const int partialPaddedCount = (activePartialCount + 7) & ~7;
        for (int k = 0; k < n; ++k) {
            const float seconds = float(double(t + k) / sr);
            float envelopeFraction = 0.f;
            float partialFraction = 0.f;
            locateCurve(pianodata::kEnvelopeTimes, PianoModel::envelopePoints(),
                        seconds, envelopeSegment, envelopeFraction);
            locateCurve(pianodata::kPartialTimes, PianoModel::partialPoints(),
                        seconds, partialSegment, partialFraction);
            const float commonEnvelope = interpolateCurve(
                measured.envelope, envelopeSegment, envelopeFraction);
            const float killGain = dying ? std::max(0.f, fade - fadeStep * float(k)) : 1.f;
            const float damperGain = damping ? bodyDamper : 1.f;
            noteEnvelope[k] = commonEnvelope * killGain * damperGain;

            // Each sample uses the same measured time segment for every partial.
            // Transposed curves make the active partial interpolation a compact
            // SIMD load/store instead of scalar AoS reads and sparse envelope writes.
            const float* amplitude0 = partialAmplitudeByPoint.data()
                + static_cast<std::size_t>(partialSegment) * kPartialStride;
            const float* amplitude1 = partialAmplitudeByPoint.data()
                + static_cast<std::size_t>(partialSegment + 1) * kPartialStride;
            for (int slot = 0; slot < partialPaddedCount; slot += 8) {
                const F8 a0 = F8::load(amplitude0 + slot);
                const F8 a1 = F8::load(amplitude1 + slot);
                const F8 partial = a0 + (a1 - a0) * F8::set(partialFraction);

                F8 envelope = F8::set(commonEnvelope) * partial;
                envelope = envelope * F8::set(masterGain);
                if (damping)
                    envelope = envelope * F8::load(partialDamper.data() + slot);
                envelope = envelope * F8::set(killGain);
                envelope.store(&partialEnvelope[k][slot]);

                if (damping) {
                    const F8 currentDamper = F8::load(partialDamper.data() + slot);
                    const F8 damperStep = F8::load(partialDamperStepActive.data() + slot);
                    (currentDamper * damperStep).store(partialDamper.data() + slot);
                }
            }
            for (int b = 0; b < PianoModel::noiseBands(); ++b) {
                const float residual = interpolateCurve(
                    measured.noise[b], partialSegment, partialFraction);
                noiseEnvelope[b][k] = commonEnvelope * residual * masterGain
                                    * noiseTrim(b) * killGain * damperGain;
                noisePanEnvelope[b][k] = std::clamp(
                    interpolateCurve(measured.noisePan[b], partialSegment, partialFraction),
                    -0.85f, 0.85f);
            }
            if (damping)
                bodyDamper *= bodyDamperStep;
        }
        if (damping) {
            for (int slot = 0; slot < activePartialCount; ++slot) {
                const int harmonic = activePartialIndex[slot];
                partialDamperState[harmonic] = partialDamper[slot];
            }
            bodyDamperState = bodyDamper;
        }

        // ---- Additive oscillators (AVX2 8-wide with FMA complex multiply) ----
        // The first oscillator group initializes every active sample/lane. Later
        // groups accumulate into it, avoiding a per-voice 2 KiB scratch clear.
        alignas(32) float accum[2][kChunk][8];
        if (used > 0) {
            renderOscillatorGroup<true>(0, n, partialEnvelope, accum);
            for (int i = 8; i < used; i += 8)
                renderOscillatorGroup<false>(i, n, partialEnvelope, accum);
        }

        // ---- Body modes + noise + stereo width (per sample) ----
        float peak = 0.f;
        for (int k = 0; k < n; ++k) {
            // Horizontal sum of 8 oscillator lanes. No accumulator data
            // is read when the note has no active additive partials.
            float l = 0.f, r = 0.f;
            if (used > 0) {
                for (int lane = 0; lane < 8; ++lane) {
                    l += accum[0][k][lane];
                    r += accum[1][k][lane];
                }
            }

            // Body modes – process 8 at a time when possible
            const float envK = noteEnvelope[k];
#if defined(FMVST_SIMD_AVX2)
            {
                // Broadcast the per-sample envelope once, then reuse it
                // across all three 8-mode groups for this sample.
                const F8 bodyEnvelope = F8::set(envK);
                // Pad body arrays are multiples of 8
                for (int m = 0; m < kBody; m += 8) {
                    F8 br = F8::load(&bre[m]);
                    F8 bi = F8::load(&bim[m]);
                    const F8 bc = F8::load(&bcr[m]);
                    const F8 bs = F8::load(&bci[m]);
                    const F8 bl = F8::load(&bodyLeft[m]);
                    const F8 brt = F8::load(&bodyRight[m]);
                    const F8 mode = bi * bodyEnvelope;
                    l += (mode * bl).hadd();
                    r += (mode * brt).hadd();
                    F8::cplxMul(br, bi, bc, bs);
                    br.store(&bre[m]);
                    bi.store(&bim[m]);
                }
            }
#else
            for (int m = 0; m < kBody; ++m) {
                const float mode = bim[m] * envK;
                l += mode * bodyLeft[m];
                r += mode * bodyRight[m];
                const float nx = bre[m] * bcr[m] - bim[m] * bci[m];
                bim[m] = bre[m] * bci[m] + bim[m] * bcr[m];
                bre[m] = nx;
            }
#endif

            // Noise residual bands (IIR is sequential – keep scalar but tight)
            for (int b = 0; b < PianoModel::noiseBands(); ++b) {
                Band& z = band[static_cast<size_t>(b)];
                if (z.b0 == 0.f)
                    continue;
                const float input = random(z.rng);
                const float y = z.b0 * (input - z.x2) - z.a1 * z.y1 - z.a2 * z.y2;
                z.x2 = z.x1;
                z.x1 = input;
                z.y2 = z.y1;
                z.y1 = y;
                const float noise = y * noiseEnvelope[b][k];
                const float pan = noisePanEnvelope[b][k];
                const float panNorm = 1.f / std::sqrt(1.f + pan * pan);
                l += noise * (1.f - pan) * panNorm;
                r += noise * (1.f + pan) * panNorm;
            }

            // Measured stereo-width correction
            const float additiveMid  = 0.5f * (l + r);
            const float additiveSide = 0.5f * (l - r) * stereoWidthCorrection;
            l = additiveMid + additiveSide;
            r = additiveMid - additiveSide;

            if (dying)
                fade = std::max(0.f, fade - fadeStep);
            l *= fade;
            r *= fade;
            left[k]  += l * mixGain;
            right[k] += r * mixGain;
            peak = std::max(peak, std::fabs(l) + std::fabs(r));
        }

        t += n;
        level = std::max(peak, level * 0.90f);
        if (dying && fade <= 0.f) {
            active = false;
        } else if (t > static_cast<long>(sr * 18.5) && level < 3e-5f) {
            active = false;
        } else if (++blocks >= 24) {
            blocks = 0;
            compact();
        }
    }

private:
    struct Band {
        float b0 = 0.f, a1 = 0.f, a2 = 0.f;
        float x1 = 0.f, x2 = 0.f, y1 = 0.f, y2 = 0.f;
        uint32_t rng = 1;
    };

    template <bool InitializeAccum, bool FullGroup>
    inline void renderOscillatorGroupImpl(
        int i, int n,
        const float (&partialEnvelope)[kChunk][PianoModel::partials()],
        float (&accum)[2][kChunk][8]) {
        F8 x = F8::load(&re[i]);
        F8 y = F8::load(&im[i]);
        const F8 c = F8::load(&cr[i]);
        const F8 s = F8::load(&ci[i]);
        const F8 glv = F8::load(&gl[i]);
        const F8 grv = F8::load(&gr[i]);
        const F8 bg  = F8::load(&baseGain[i]);

        // Oscillator-to-partial mapping is stable for the entire audio chunk.
        int pidx[8];
        for (int lane = 0; lane < 8; ++lane)
            pidx[lane] = partialSlot[i + lane];

        for (int k = 0; k < n; ++k) {
            // The eight lanes are independent gathers from one sample-major
            // envelope row. Preserve the same float multiply and subsequent
            // accumulation order while eliminating the scalar lane staging.
            const F8 env = FullGroup
                ? F8::gather(&partialEnvelope[k][0], pidx)
                : F8::gatherMasked(&partialEnvelope[k][0], pidx);
            const F8 gain = env * bg;

            // Resonator step with FMA: nx = x*c - y*s; y = x*s + y*c.
            F8::cplxMul(x, y, c, s);

            // First group stores; following groups add to the same sample lanes.
            const F8 leftAdd  = y * glv * gain;
            const F8 rightAdd = y * grv * gain;
            if constexpr (InitializeAccum) {
                leftAdd.store(accum[0][k]);
                rightAdd.store(accum[1][k]);
            } else {
                (F8::load(accum[0][k]) + leftAdd).store(accum[0][k]);
                (F8::load(accum[1][k]) + rightAdd).store(accum[1][k]);
            }
        }
        x.store(&re[i]);
        y.store(&im[i]);
    }

    template <bool InitializeAccum>
    inline void renderOscillatorGroup(
        int i, int n,
        const float (&partialEnvelope)[kChunk][PianoModel::partials()],
        float (&accum)[2][kChunk][8]) {
        if (i + 8 <= count)
            renderOscillatorGroupImpl<InitializeAccum, true>(i, n, partialEnvelope, accum);
        else
            renderOscillatorGroupImpl<InitializeAccum, false>(i, n, partialEnvelope, accum);
    }

    PianoModel::Interp measured {};
    // 32-byte aligned oscillator state for AVX2 loads/stores
    alignas(32) std::array<float, kOsc> re {}, im {}, cr {}, ci {}, omega {}, radius {};
    alignas(32) std::array<float, kOsc> baseGain {}, gl {}, gr {}, panScale {};
    alignas(32) std::array<double, kOsc> splitRatio {};
    alignas(32) std::array<float, PianoModel::partials()> partialDamperState {};
    alignas(32) std::array<float, PianoModel::partials()> partialDamperStep {};
    alignas(32) std::array<float, PianoModel::partials()> partialDamperClosedStep {};
    alignas(32) std::array<float, PianoModel::partials()> partialDamperOpenStep {};
    float bodyDamperState = 1.f;
    float bodyDamperStep = 1.f;
    float bodyDamperClosedStep = 1.f;
    float bodyDamperOpenStep = 1.f;
    float sustainAmount = 0.f;
    float stereoWidthCorrection = 1.f;
    alignas(32) std::array<int, kOsc> partialIndex {};
    alignas(32) std::array<int, kOsc> partialSlot {};
    alignas(32) std::array<int, PianoModel::partials()> activePartialIndex {};
    alignas(32) std::array<int, PianoModel::partials()> activePartialSlotForHarmonic {};
    alignas(32) std::array<float, PianoModel::partialPoints() * kPartialStride>
        partialAmplitudeByPoint {};
    std::array<uint8_t, PianoModel::partials()> activePartialMask {};
    int activePartialCount = 0;
    // Body modes padded to multiple of 8 for SIMD (kBody==24)
    alignas(32) std::array<float, (kBody + 7) & ~7> bre {}, bim {}, bcr {}, bci {}, bodyLeft {}, bodyRight {};
    std::array<Band, PianoModel::noiseBands()> band {};
    double sr = 48000.0;
    double f0 = 440.0;
    long t = 0;
    int count = 0, used = 0, blocks = 0, frequencyPartialSegment = 0;
    uint32_t rng = 1;
    float fade = 1.f, fadeStep = 0.f, masterGain = 0.f, softAmt = 0.f;
    bool damping = false;
    double glideCurrent = 1.0, glideStart = 1.0, glideTarget = 1.0;

    static void locateCurve(const float* times, int count, float seconds,
                            int& segment, float& fraction) {
        if (count <= 1 || seconds <= times[0]) {
            segment = 0;
            fraction = 0.f;
            return;
        }
        while (segment < count - 2 && seconds > times[segment + 1])
            ++segment;
        if (seconds >= times[count - 1]) {
            segment = count - 2;
            fraction = 1.f;
            return;
        }
        const float span = std::max(1e-6f, times[segment + 1] - times[segment]);
        fraction = std::clamp((seconds - times[segment]) / span, 0.f, 1.f);
    }

    static float interpolateCurve(const float* values, int segment, float fraction) {
        return values[segment] + (values[segment + 1] - values[segment]) * fraction;
    }

    void clearOscillator(int i) {
        re[i] = im[i] = cr[i] = ci[i] = omega[i] = radius[i] = baseGain[i] = 0.f;
        gl[i] = gr[i] = panScale[i] = 0.f;
        splitRatio[i] = 1.0;
        partialIndex[i] = -1;
        partialSlot[i] = -1;
    }

    void rebuildActivePartialEnvelopeCache() {
        activePartialSlotForHarmonic.fill(-1);
        partialSlot.fill(-1);
        for (int slot = 0; slot < activePartialCount; ++slot) {
            const int harmonic = activePartialIndex[slot];
            if (harmonic >= 0 && harmonic < PianoModel::partials())
                activePartialSlotForHarmonic[static_cast<size_t>(harmonic)] = slot;
        }

        for (int i = 0; i < count; ++i) {
            const int harmonic = partialIndex[i];
            if (harmonic >= 0 && harmonic < PianoModel::partials())
                partialSlot[i] =
                    activePartialSlotForHarmonic[static_cast<size_t>(harmonic)];
        }

        partialAmplitudeByPoint.fill(0.f);
        for (int point = 0; point < PianoModel::partialPoints(); ++point) {
            float* row = partialAmplitudeByPoint.data()
                + static_cast<std::size_t>(point) * kPartialStride;
            for (int slot = 0; slot < activePartialCount; ++slot) {
                const int harmonic = activePartialIndex[slot];
                row[slot] = measured.partial[harmonic].amplitude[point];
            }
        }
    }

    void add(float hz, float gain, int harmonic, float split, float panMultiplier, float phase) {
        if (count >= kOsc || !std::isfinite(hz) || hz <= 0.f || gain <= 0.f)
            return;
        const int i = count++;
        const double om = 6.283185307179586 * hz / sr;
        omega[i] = float(om);
        radius[i] = 1.f;
        cr[i] = float(std::cos(om));
        ci[i] = float(std::sin(om));
        re[i] = std::cos(phase);
        im[i] = std::sin(phase);
        baseGain[i] = gain;
        partialIndex[i] = harmonic;
        if (harmonic >= 0 && harmonic < PianoModel::partials()) {
            const size_t partial = static_cast<size_t>(harmonic);
            if (activePartialMask[partial] == 0) {
                activePartialMask[partial] = 1;
                activePartialIndex[activePartialCount++] = harmonic;
            }
        }
        splitRatio[i] = std::exp2(double(split) / 1200.0);
        panScale[i] = std::clamp(panMultiplier, -1.f, 1.f);
        const float balance = std::clamp(
            PianoModel::partialStereo(measured, harmonic, 0.16f) * panScale[i], -0.8f, 0.8f);
        gl[i] = 1.f - balance;
        gr[i] = 1.f + balance;
    }

    // Degree-23/22 Taylor sin/cos on a reduced [0, pi/2] interval.
    // This avoids a libm call pair for every active partial at each 32-frame
    // update. Frequencies outside [0, pi) retain the reference libm path.
    static void fastSinCos(double angle, double& sine, double& cosine) {
        constexpr double pi = 3.14159265358979323846264338327950288;
        constexpr double halfPi = 1.57079632679489661923132169163975144;
        if (!(angle >= 0.0 && angle < pi)) {
            sine = std::sin(angle);
            cosine = std::cos(angle);
            return;
        }

        double x = angle;
        double cosineSign = 1.0;
        if (x > halfPi) {
            x = pi - x;
            cosineSign = -1.0;
        }
        const double x2 = x * x;

        double sinPolynomial = -1.0 / 25852016738884976640000.0;
        sinPolynomial = sinPolynomial * x2 + 1.0 / 51090942171709440000.0;
        sinPolynomial = sinPolynomial * x2 - 1.0 / 121645100408832000.0;
        sinPolynomial = sinPolynomial * x2 + 1.0 / 355687428096000.0;
        sinPolynomial = sinPolynomial * x2 - 1.0 / 1307674368000.0;
        sinPolynomial = sinPolynomial * x2 + 1.0 / 6227020800.0;
        sinPolynomial = sinPolynomial * x2 - 1.0 / 39916800.0;
        sinPolynomial = sinPolynomial * x2 + 1.0 / 362880.0;
        sinPolynomial = sinPolynomial * x2 - 1.0 / 5040.0;
        sinPolynomial = sinPolynomial * x2 + 1.0 / 120.0;
        sinPolynomial = sinPolynomial * x2 - 1.0 / 6.0;
        sinPolynomial = sinPolynomial * x2 + 1.0;

        double cosPolynomial = -1.0 / 1124000727777607680000.0;
        cosPolynomial = cosPolynomial * x2 + 1.0 / 2432902008176640000.0;
        cosPolynomial = cosPolynomial * x2 - 1.0 / 6402373705728000.0;
        cosPolynomial = cosPolynomial * x2 + 1.0 / 20922789888000.0;
        cosPolynomial = cosPolynomial * x2 - 1.0 / 87178291200.0;
        cosPolynomial = cosPolynomial * x2 + 1.0 / 479001600.0;
        cosPolynomial = cosPolynomial * x2 - 1.0 / 3628800.0;
        cosPolynomial = cosPolynomial * x2 + 1.0 / 40320.0;
        cosPolynomial = cosPolynomial * x2 - 1.0 / 720.0;
        cosPolynomial = cosPolynomial * x2 + 1.0 / 24.0;
        cosPolynomial = cosPolynomial * x2 - 1.0 / 2.0;
        cosPolynomial = cosPolynomial * x2 + 1.0;

        sine = x * sinPolynomial;
        cosine = cosineSign * cosPolynomial;
    }

    void updateOscillatorFrequencies(float seconds) {
        const double glideRatio = std::clamp(glideCurrent, 0.25, 4.0);
        // Only harmonics referenced by live oscillator lanes are consumed
        // below. Their unique index list is maintained at note-on/compaction.
        float measuredRatio[PianoModel::partials()];
        float measuredStereo[PianoModel::partials()];

        // Ratio and stereo share the same time axis. Find the segment once,
        // then interpolate both curves for every partial without repeated
        // upper_bound searches (2 * 128 searches per voice per render chunk).
        const float* partialTimes = pianodata::kPartialTimes;
        const int partialPointCount = PianoModel::partialPoints();
        int partialSegment = frequencyPartialSegment;
        float partialFraction = 0.f;
        const bool beforeFirstPoint = seconds <= partialTimes[0];
        const bool afterLastPoint = seconds >= partialTimes[partialPointCount - 1];
        if (beforeFirstPoint) {
            partialSegment = 0;
            frequencyPartialSegment = 0;
        } else if (afterLastPoint) {
            partialSegment = partialPointCount - 2;
            frequencyPartialSegment = partialSegment;
        } else {
            // Note time is monotonic between note starts. Advance this voice's
            // cursor instead of binary-searching the same measured time axis
            // on every render chunk. >= preserves upper_bound's right-hand
            // segment choice when seconds lands exactly on an interior knot.
            while (partialSegment < partialPointCount - 2
                   && seconds >= partialTimes[partialSegment + 1]) {
                ++partialSegment;
            }
            frequencyPartialSegment = partialSegment;
            const int hi = partialSegment + 1;
            const float span = std::max(
                1e-6f, partialTimes[hi] - partialTimes[partialSegment]);
            partialFraction = std::clamp(
                (seconds - partialTimes[partialSegment]) / span, 0.f, 1.f);
        }

        for (int active = 0; active < activePartialCount; ++active) {
            const int h = activePartialIndex[active];
            const auto& partial = measured.partial[h];
            if (beforeFirstPoint) {
                measuredRatio[h] = partial.ratio[0];
                measuredStereo[h] = partial.stereo[0];
            } else if (afterLastPoint) {
                measuredRatio[h] = partial.ratio[partialPointCount - 1];
                measuredStereo[h] = partial.stereo[partialPointCount - 1];
            } else {
                measuredRatio[h] = interpolateCurve(
                    partial.ratio, partialSegment, partialFraction);
                measuredStereo[h] = interpolateCurve(
                    partial.stereo, partialSegment, partialFraction);
            }
        }
        for (int i = 0; i < count; ++i) {
            const int harmonic = partialIndex[i];
            const double hz = (harmonic + 1) * f0 * measuredRatio[harmonic]
                            * splitRatio[i]
                            * glideRatio;
            const double om = 6.283185307179586 * hz / sr;
            omega[i] = float(om);
            double sine = 0.0;
            double cosine = 1.0;
            fastSinCos(om, sine, cosine);
            cr[i] = float(radius[i] * cosine);
            ci[i] = float(radius[i] * sine);
            const float pan = std::clamp(
                measuredStereo[harmonic] * panScale[i], -0.8f, 0.8f);
            gl[i] = 1.f - pan;
            gr[i] = 1.f + pan;
        }
    }

    void updateGlide(int samples) {
        if (glideTime <= 0.0 || glideAge >= glideTime)
            return;
        glideAge = std::min(glideTime, glideAge + samples / sr);
        const double x = std::clamp(glideAge / glideTime, 0.0, 1.0);
        const double eased = x * x * (3.0 - 2.0 * x);
        glideCurrent = glideStart + (glideTarget - glideStart) * eased;
        if (glideAge >= glideTime)
            glideCurrent = glideTarget;
    }

    void beginDamper() {
        if (damping)
            return;
        damping = true;
        partialDamperState.fill(1.f);
        bodyDamperState = 1.f;
        updateDamperSteps(sustainAmount);
    }

    void prepareDamperSteps() {
        const float openT60 = std::clamp(
            PianoModel::sympatheticT60(note), 0.80f, 7.f);
        bodyDamperClosedStep = float(std::exp(-6.90775527898 / (0.80 * sr)));
        bodyDamperOpenStep = float(
            std::exp(-6.90775527898 / (double(openT60) * sr)));
        for (int h = 0; h < PianoModel::partials(); ++h) {
            const float ratio = PianoModel::partialRatio(measured, h, 0.16f);
            const float frequency = float((h + 1) * f0 * ratio);
            const float closedT60 = damperT60(frequency);
            const float partialOpenT60 = std::clamp(
                measured.partial[h].decayT20 * 3.0f, closedT60, 7.f);
            partialDamperClosedStep[h] = float(
                std::exp(-6.90775527898 / (double(closedT60) * sr)));
            partialDamperOpenStep[h] = float(
                std::exp(-6.90775527898 / (double(partialOpenT60) * sr)));
        }
    }

    void updateDamperSteps(float pedalAmount) {
        const float lift = std::clamp(pedalAmount, 0.f, 1.f);
        bodyDamperStep = bodyDamperClosedStep +
                         lift * (bodyDamperOpenStep - bodyDamperClosedStep);
        for (int h = 0; h < PianoModel::partials(); ++h) {
            partialDamperStep[h] = partialDamperClosedStep[h] +
                lift * (partialDamperOpenStep[h] - partialDamperClosedStep[h]);
        }
    }

    static void selectVelocityLayers(int velocity, int& lower, int& upper, float& blend) {
        const int value = std::clamp(velocity, 1, 127);
        blend = 0.f;
        if (value < 24) {
            lower = upper = 0;
        } else if (value < 40) {
            lower = 0; upper = 1; blend = (value - 24) / 16.f;
        } else if (value < 56) {
            lower = upper = 1;
        } else if (value < 72) {
            lower = 1; upper = 2; blend = (value - 56) / 16.f;
        } else if (value < 88) {
            lower = upper = 2;
        } else if (value < 104) {
            lower = 2; upper = 3; blend = (value - 88) / 16.f;
        } else {
            lower = upper = 3;
        }
    }

    static float damperT60(float frequency) {
        if (frequency < 420.f)
            return 0.80f;
        if (frequency < 1800.f)
            return 0.63f;
        return 0.46f;
    }

    static float partialGain(float frequency, const PianoTone& tone) {
        const float hz = std::max(frequency, 20.f);
        const float brightnessWeight = std::clamp(
            std::log2(hz / 500.f) / 3.5f, 0.f, 1.f);
        const float warmCentre = std::log2(hz / 180.f);
        const float warmthWeight = std::exp(-0.5f * warmCentre * warmCentre / (1.25f * 1.25f));
        const float db = (tone.brightness - 0.5f) * 7.0f * brightnessWeight
                       + (tone.warmth - 0.5f) * 3.0f * warmthWeight;
        return std::pow(10.f, db / 20.f);
    }

    static float noiseTrim(int bandIndex) {
        static constexpr float trims[PianoModel::noiseBands()] = {
            0.26f, 0.30f, 0.34f, 0.40f, 0.46f, 0.44f, 0.37f, 0.29f, 0.20f, 0.12f
        };
        return trims[bandIndex];
    }

    void configureNoiseBand(int index) {
        Band& z = band[static_cast<size_t>(index)];
        z = {};
        const double lo = PianoModel::noiseHz(index);
        const double hi = std::min<double>(PianoModel::noiseHz(index + 1), sr * 0.45);
        if (!std::isfinite(lo) || !std::isfinite(hi) || hi <= lo)
            return;
        const double centre = std::sqrt(lo * hi);
        const double q = centre / (hi - lo);
        const double om = 6.283185307179586 * centre / sr;
        const double alpha = std::sin(om) / (2.0 * q);
        const double a0 = 1.0 + alpha;
        z.b0 = float(alpha / a0);
        z.a1 = float(-2.0 * std::cos(om) / a0);
        z.a2 = float((1.0 - alpha) / a0);
        z.rng = (rng ^ (0x9e3779b9u * uint32_t(index + 1))) | 1u;
    }

    float random() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return float(rng / 2147483648.0 - 1.0);
    }

    static float random(uint32_t& state) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return float(state / 2147483648.0 - 1.0);
    }

    void compact() {
        const float seconds = float(double(t) / sr);
        const float common = PianoModel::envelope(measured, seconds);

        // All oscillator pairs share one measured amplitude curve per harmonic.
        // Resolve its time segment once, then reuse the exact interpolation result
        // for the fundamental and any unison companion in this compaction pass.
        std::array<float, PianoModel::partials()> partialAmplitudeAtTime;
        const float* partialTimes = pianodata::kPartialTimes;
        const int partialPointCount = PianoModel::partialPoints();
        const bool beforeFirstPoint = seconds <= partialTimes[0];
        const bool afterLastPoint = seconds >= partialTimes[partialPointCount - 1];
        int partialLo = 0;
        int partialHi = partialPointCount - 1;
        float partialFraction = 0.f;
        if (!beforeFirstPoint && !afterLastPoint) {
            // Match PianoModel::curve(): upper_bound selects the right-hand
            // segment at an exact interior knot, preserving bit-exact output.
            const float* upper = std::upper_bound(
                partialTimes, partialTimes + partialPointCount, seconds);
            partialHi = std::clamp(
                static_cast<int>(upper - partialTimes), 1, partialPointCount - 1);
            partialLo = partialHi - 1;
            const float span = std::max(
                1e-6f, partialTimes[partialHi] - partialTimes[partialLo]);
            partialFraction = std::clamp(
                (seconds - partialTimes[partialLo]) / span, 0.f, 1.f);
        }

        for (int active = 0; active < activePartialCount; ++active) {
            const int h = activePartialIndex[active];
            const auto& curve = measured.partial[h].amplitude;
            partialAmplitudeAtTime[h] = beforeFirstPoint ? curve[0]
                : afterLastPoint ? curve[partialPointCount - 1]
                : curve[partialLo] +
                    (curve[partialHi] - curve[partialLo]) * partialFraction;
        }

        int write = 0;
        for (int i = 0; i < count; ++i) {
            const int h = partialIndex[i];
            const float amplitude = (h >= 0)
                ? partialAmplitudeAtTime[h] * common * masterGain * baseGain[i]
                : 0.f;
            if (amplitude < 2e-7f)
                continue;
            if (write != i) {
                re[write] = re[i];
                im[write] = im[i];
                cr[write] = cr[i];
                ci[write] = ci[i];
                omega[write] = omega[i];
                radius[write] = radius[i];
                baseGain[write] = baseGain[i];
                gl[write] = gl[i];
                gr[write] = gr[i];
                splitRatio[write] = splitRatio[i];
                panScale[write] = panScale[i];
                partialIndex[write] = partialIndex[i];
            }
            ++write;
        }
        count = write;
        activePartialMask.fill(0);
        activePartialCount = 0;
        for (int i = 0; i < count; ++i) {
            const int harmonic = partialIndex[i];
            if (harmonic >= 0 && harmonic < PianoModel::partials()) {
                const size_t partial = static_cast<size_t>(harmonic);
                if (activePartialMask[partial] == 0) {
                    activePartialMask[partial] = 1;
                    activePartialIndex[activePartialCount++] = harmonic;
                }
            }
        }
        rebuildActivePartialEnvelopeCache();
        for (int i = count; i < used; ++i)
            clearOscillator(i);
        used = align8(count);
    }
};

} // namespace fmvst
