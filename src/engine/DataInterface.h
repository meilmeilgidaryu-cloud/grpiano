// High-resolution Meta Piano data adapter.
// All note/velocity-dependent measurements are kept behind PianoModel.
#pragma once
#include "MetaPianoData.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>

namespace fmvst {

struct PianoModel {
    static constexpr int keys() { return pianodata::kKeys; }
    static constexpr int layers() { return pianodata::kLayers; }
    static constexpr int partials() { return pianodata::kPartials; }
    static constexpr int noiseBands() { return pianodata::kNoiseBands; }
    static constexpr int bodyModes() { return pianodata::kBodyModes; }
    static constexpr int envelopePoints() { return pianodata::kEnvelopePoints; }
    static constexpr int partialPoints() { return pianodata::kPartialPoints; }

    // Touch every measured parameter page once during engine preparation.
    // The binary contains no PCM/waveform material; this only makes the scalar
    // synthesis model resident before the first note is played.
    static void preload() {
        static std::once_flag once;
        std::call_once(once, [] {
            double checksum = 0.0;
            const auto touch = [&checksum](const float& value) {
                const volatile float* resident = &value;
                checksum += *resident;
            };
            for (int key = 0; key < keys(); ++key) {
                for (int layer = 0; layer < layers(); ++layer) {
                    const auto& note = pianodata::kNotes[key][layer];
                    touch(note.cents);
                    touch(note.inharmonicity);
                    touch(note.attack);
                    touch(note.decayT20);
                    touch(note.rms);
                    touch(note.sustainGain);
                    touch(note.stereoCorr);
                    touch(note.stereoWidthDb);
                    for (float value : note.envelope)
                        touch(value);
                    for (const auto& band : note.noise)
                        for (float value : band)
                            touch(value);
                    for (const auto& band : note.noisePan)
                        for (float value : band)
                            touch(value);
                    for (float value : note.bodyAmp)
                        touch(value);
                    for (float value : note.bodyPan)
                        touch(value);
                    for (const auto& partial : note.partial) {
                        touch(partial.phase);
                        touch(partial.secondaryPhase);
                        touch(partial.beatCents);
                        touch(partial.unisonLevel);
                        touch(partial.decayT20);
                        for (float value : partial.amplitude)
                            touch(value);
                        for (float value : partial.ratio)
                            touch(value);
                        for (float value : partial.stereo)
                            touch(value);
                    }
                }
            }
            static volatile double residentParameterFingerprint = 0.0;
            residentParameterFingerprint = checksum;
        });
    }

    static int midi(int i) { return pianodata::kMidi[i]; }
    static int velocity(int i) { return pianodata::kVelocity[i]; }
    static float noiseHz(int i) { return pianodata::kNoiseHz[i]; }
    static float bodyModeHz(int i) { return pianodata::kBodyHz[i]; }
    static float bodyModeTau(int i) { return pianodata::kBodyTau[i]; }
    static float referenceRms() { return pianodata::kReferenceRms; }

    struct Partial {
        float phase = 0.f;
        float secondaryPhase = 0.f;
        float beatCents = 0.f;
        float unisonLevel = 0.f;
        float decayT20 = 0.f;
        float amplitude[pianodata::kPartialPoints] {};
        float ratio[pianodata::kPartialPoints] {};
        float stereo[pianodata::kPartialPoints] {};
    };

    struct Interp {
        float cents = 0.f;
        float inharmonicity = 0.0002f;
        float attack = 0.028f;
        float decayT20 = 2.5f;
        float rms = 0.f;
        float sustainGain = 1.f;
        float stereoCorr = 0.f;
        float stereoWidthDb = 0.f;
        float envelope[pianodata::kEnvelopePoints] {};
        float noise[pianodata::kNoiseBands][pianodata::kPartialPoints] {};
        float noisePan[pianodata::kNoiseBands][pianodata::kPartialPoints] {};
        float bodyAmp[pianodata::kBodyModes] {};
        float bodyPan[pianodata::kBodyModes] {};
        Partial partial[pianodata::kPartials] {};
    };

    static Interp lookup(int note, int velocityValue) {
        Interp out {};
        out.cents = out.attack = out.decayT20 = out.rms = out.sustainGain = 0.f;
        out.stereoCorr = out.stereoWidthDb = 0.f;
        const int key = std::clamp(note, midi(0), midi(keys() - 1));
        int k0 = 0;
        while (k0 < keys() - 2 && key >= midi(k0 + 1))
            ++k0;
        const int k1 = k0 + 1;
        const float kx = std::clamp(
            (key - midi(k0)) / float(midi(k1) - midi(k0)), 0.f, 1.f);

        const int v = std::clamp(velocityValue, 1, 127);
        int v0 = 0, v1 = 0;
        float vx = 0.f;
        if (v < 24) {
            v0 = v1 = 0;
        } else if (v < 40) {
            v0 = 0; v1 = 1; vx = (v - 24) / 16.f;
        } else if (v < 56) {
            v0 = v1 = 1;
        } else if (v < 72) {
            v0 = 1; v1 = 2; vx = (v - 56) / 16.f;
        } else if (v < 88) {
            v0 = v1 = 2;
        } else if (v < 104) {
            v0 = 2; v1 = 3; vx = (v - 88) / 16.f;
        } else {
            v0 = v1 = 3;
        }

        const float vLower = std::cos(vx * 1.57079632679f);
        const float vUpper = std::sin(vx * 1.57079632679f);
        const float w[4] = {
            (1.f - kx) * vLower,
            kx * vLower,
            (1.f - kx) * vUpper,
            kx * vUpper
        };
        const pianodata::Note* src[4] = {
            &pianodata::kNotes[k0][v0],
            &pianodata::kNotes[k1][v0],
            &pianodata::kNotes[k0][v1],
            &pianodata::kNotes[k1][v1]
        };

        float weightSum = 0.f;
        float weightPowerSum = 0.f;
        for (int i = 0; i < 4; ++i) {
            weightSum += w[i];
            weightPowerSum += w[i] * w[i];
        }
        const float invWeightSum = 1.f / std::max(weightSum, 1e-6f);
        const float invWeightPower = 1.f / std::max(weightPowerSum, 1e-6f);
        float logB = 0.f;
        float rmsPower = 0.f;
        for (int i = 0; i < 4; ++i) {
            const float wn = w[i] * invWeightSum;
            out.cents += wn * src[i]->cents;
            logB += wn * std::log(std::max(src[i]->inharmonicity, 1e-7f));
            out.attack += wn * src[i]->attack;
            out.decayT20 += wn * src[i]->decayT20;
            rmsPower += w[i] * w[i] * src[i]->rms * src[i]->rms;
            out.sustainGain += wn * src[i]->sustainGain;
            out.stereoCorr += wn * src[i]->stereoCorr;
            out.stereoWidthDb += wn * src[i]->stereoWidthDb;
        }
        out.rms = std::sqrt(std::max(0.f, rmsPower * invWeightPower));
        out.inharmonicity = std::exp(logB);
        out.sustainGain = std::clamp(out.sustainGain, 0.5f, 2.0f);

        for (int point = 0; point < envelopePoints(); ++point) {
            float energy = 0.f;
            for (int i = 0; i < 4; ++i) {
                const float value = src[i]->envelope[point];
                energy += w[i] * w[i] * value * value;
            }
            out.envelope[point] = std::sqrt(std::max(0.f, energy * invWeightPower));
        }
        for (int band = 0; band < noiseBands(); ++band) {
            for (int point = 0; point < partialPoints(); ++point) {
                float energy = 0.f;
                float pan = 0.f;
                for (int i = 0; i < 4; ++i) {
                    const float value = src[i]->noise[band][point];
                    energy += w[i] * w[i] * value * value;
                    pan += w[i] * invWeightSum * src[i]->noisePan[band][point];
                }
                out.noise[band][point] = std::sqrt(std::max(0.f, energy * invWeightPower));
                out.noisePan[band][point] = std::clamp(pan, -0.85f, 0.85f);
            }
        }
        for (int mode = 0; mode < bodyModes(); ++mode) {
            float energy = 0.f;
            float pan = 0.f;
            for (int i = 0; i < 4; ++i) {
                const float value = src[i]->bodyAmp[mode];
                energy += w[i] * w[i] * value * value;
                pan += w[i] * invWeightSum * src[i]->bodyPan[mode];
            }
            out.bodyAmp[mode] = std::sqrt(std::max(0.f, energy * invWeightPower));
            out.bodyPan[mode] = std::clamp(pan, -0.85f, 0.85f);
        }

        for (int h = 0; h < partials(); ++h) {
            Partial& dst = out.partial[h];
            float validWeight = 0.f;
            float phaseSin = 0.f;
            float phaseCos = 0.f;
            float secondaryPhaseSin = 0.f;
            float secondaryPhaseCos = 0.f;
            for (int i = 0; i < 4; ++i) {
                const auto& source = src[i]->partial[h];
                float curveEnergy = 0.f;
                for (int point = 0; point < partialPoints(); ++point)
                    curveEnergy += source.amplitude[point] * source.amplitude[point];
                if (curveEnergy <= 1e-10f)
                    continue;
                validWeight += w[i];
                dst.beatCents += w[i] * source.beatCents;
                dst.unisonLevel += w[i] * source.unisonLevel;
                dst.decayT20 += w[i] * source.decayT20;
                phaseSin += w[i] * std::sin(source.phase);
                phaseCos += w[i] * std::cos(source.phase);
                secondaryPhaseSin += w[i] * std::sin(source.secondaryPhase);
                secondaryPhaseCos += w[i] * std::cos(source.secondaryPhase);
                for (int point = 0; point < partialPoints(); ++point) {
                    dst.amplitude[point] += w[i] * w[i] *
                        source.amplitude[point] * source.amplitude[point];
                    dst.ratio[point] += w[i] * source.ratio[point];
                    dst.stereo[point] += w[i] * source.stereo[point];
                }
            }
            if (validWeight > 1e-5f) {
                const float inv = 1.f / validWeight;
                dst.beatCents *= inv;
                dst.unisonLevel = std::clamp(dst.unisonLevel * inv, 0.f, 0.9f);
                dst.decayT20 = std::clamp(dst.decayT20 * inv, 0.15f, 18.f);
                dst.phase = std::atan2(phaseSin, phaseCos);
                dst.secondaryPhase = std::atan2(secondaryPhaseSin, secondaryPhaseCos);
                for (int point = 0; point < partialPoints(); ++point) {
                    dst.amplitude[point] = std::sqrt(
                        std::max(0.f, dst.amplitude[point] * invWeightPower));
                    dst.ratio[point] = std::clamp(dst.ratio[point] * inv, 0.90f, 1.10f);
                    dst.stereo[point] = std::clamp(dst.stereo[point] * inv, -0.85f, 0.85f);
                }
            } else {
                dst.decayT20 = 2.5f;
                for (int point = 0; point < partialPoints(); ++point)
                    dst.ratio[point] = 1.f;
            }
        }

        out.attack = std::clamp(out.attack, 0.003f, 0.18f);
        out.decayT20 = std::clamp(out.decayT20, 0.15f, 18.f);
        out.inharmonicity = std::clamp(out.inharmonicity, 1e-7f, 0.03f);
        return out;
    }

    static float curve(const float* values, const float* times, int count, float seconds) {
        if (values == nullptr || times == nullptr || count <= 0)
            return 0.f;
        if (seconds <= times[0])
            return values[0];
        if (seconds >= times[count - 1])
            return values[count - 1];
        const float* upper = std::upper_bound(times, times + count, seconds);
        const int hi = std::clamp(int(upper - times), 1, count - 1);
        const int lo = hi - 1;
        const float span = std::max(1e-6f, times[hi] - times[lo]);
        const float x = std::clamp((seconds - times[lo]) / span, 0.f, 1.f);
        return values[lo] + (values[hi] - values[lo]) * x;
    }

    static float envelope(const Interp& data, float seconds) {
        return curve(data.envelope, pianodata::kEnvelopeTimes, envelopePoints(), seconds);
    }

    static float partialAmplitude(const Interp& data, int partial, float seconds) {
        if (partial < 0 || partial >= partials())
            return 0.f;
        return curve(data.partial[partial].amplitude, pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float partialRatio(const Interp& data, int partial, float seconds) {
        if (partial < 0 || partial >= partials())
            return 1.f;
        return curve(data.partial[partial].ratio, pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float partialStereo(const Interp& data, int partial, float seconds) {
        if (partial < 0 || partial >= partials())
            return 0.f;
        return curve(data.partial[partial].stereo, pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float noiseStereo(const Interp& data, int band, float seconds) {
        if (band < 0 || band >= noiseBands())
            return 0.f;
        return curve(data.noisePan[band], pianodata::kPartialTimes,
                     partialPoints(), seconds);
    }

    static float noiseAmplitude(const Interp& data, int band, float seconds) {
        if (band < 0 || band >= noiseBands())
            return 0.f;
        return curve(data.noise[band], pianodata::kPartialTimes, partialPoints(), seconds);
    }

    static float pitchCents(int note) {
        return lookup(note, 80).cents;
    }

    static float inharmonicity(int note) {
        return lookup(note, 80).inharmonicity;
    }

    static float decayT20(int note) {
        return lookup(note, 80).decayT20;
    }

    static float sympatheticT60(int note) {
        // T20 is the time to decay by 20 dB; extrapolate to 60 dB
        // for an exponential tail, with a practical resonator cap.
        return std::clamp(decayT20(note) * 3.0f, 0.45f, 7.0f);
    }
};

} // namespace fmvst
