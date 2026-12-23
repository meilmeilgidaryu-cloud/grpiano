// Meta Piano sympathetic response.
// Retains the existing 72-string resonator bank but derives pitch stiffness and
// open-string decay from measured Meta Piano key data.
#pragma once
#include "DataInterface.h"
#include "../dsp/Simd.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace fmvst {

class Sympathetic {
public:
    static constexpr int kStrings = PianoModel::keys();
    static constexpr int kLowest = 21;

    void prepare(double rate, double sustainScale = 1.0) {
        sr = (std::isfinite(rate) && rate >= 8000.0 && rate <= 384000.0)
            ? rate : 48000.0;
        scale = (std::isfinite(sustainScale) && sustainScale > 0.0)
            ? std::clamp(sustainScale, 0.1, 5.0) : 1.0;
        for (int i = 0; i < kStrings; ++i) {
            const int note = kLowest + i;
            const double cents = PianoModel::pitchCents(note);
            const double b = PianoModel::inharmonicity(note);
            const double base = 440.0 * std::pow(
                2.0, (note - 69) / 12.0 + cents / 1200.0);
            // Keep the measured fundamental tuning and add a small stiffness
            // correction to the resonator's effective centre frequency.
            const double f = base * std::sqrt((1.0 + b) / (1.0 + 0.35 * b));
            om[i] = 6.283185307179586 * f / sr;
            const auto measuredNote = PianoModel::lookup(note, 80);
            const float fundamentalExcitation = PianoModel::partialAmplitude(measuredNote, 0, 0.40f);
            coupling[i] = std::clamp(0.20f + 0.80f * fundamentalExcitation, 0.12f, 0.95f);
            const double closedRadius = std::exp(-6.90775527898 / (0.075 * sr));
            const double openT60 = std::clamp(
                PianoModel::sympatheticT60(note) * scale, 0.45, 7.0);
            const double openRadius = std::exp(-6.90775527898 / (openT60 * sr));
            closedCr[i] = float(closedRadius * std::cos(om[i]));
            closedCi[i] = float(closedRadius * std::sin(om[i]));
            openCr[i] = float(openRadius * std::cos(om[i]));
            openCi[i] = float(openRadius * std::sin(om[i]));
            openDrive[i] = float((1.0 - openRadius) * 0.30 * coupling[i]);
            re[i] = im[i] = 0.f;
            lift[i] = 0.f;
            set(i, 0.f);
            cr[i] = targetCr[i];
            ci[i] = targetCi[i];
            drive[i] = targetDrive[i];
        }
    }

    template <class F>
    void update(F damperLift) {
        for (int i = 0; i < kStrings; ++i) {
            const int note = kLowest + i;
            const float amount = note >= 90 ? 1.f :
                std::clamp(static_cast<float>(damperLift(note)), 0.f, 1.f);
            if (std::fabs(amount - lift[i]) > 0.001f)
                set(i, amount);
        }
    }

    void process(float amount, float* left, float* right, int n) {
        if (n <= 0 || n > kChunk || left == nullptr || right == nullptr)
            return;
        const float mix = std::isfinite(amount) ? std::clamp(amount, 0.f, 8.f) : 0.f;
        if (mix <= 1e-8f)
            return;

        alignas(32) float input[kChunk] {};
        for (int k = 0; k < n; ++k)
            input[k] = 0.5f * (left[k] + right[k]);

        const float ramp = 1.f - std::exp(-float(n) / float(0.012 * sr));
        const float invN = ramp / float(n);
        for (int i = 0; i < kStrings; ++i) {
            stepCr[i]    = (targetCr[i] - cr[i]) * invN;
            stepCi[i]    = (targetCi[i] - ci[i]) * invN;
            stepDrive[i] = (targetDrive[i] - drive[i]) * invN;
        }
        // Zero padding lanes so SIMD loads are safe
        for (int i = kStrings; i < kPad; ++i) {
            re[i] = im[i] = cr[i] = ci[i] = drive[i] = 0.f;
            stepCr[i] = stepCi[i] = stepDrive[i] = 0.f;
        }

        // Many notes leave most sympathetic resonators completely unexcited:
        // low/mid strings have zero drive until their key or sustain damper lifts.
        // Skip their 32-sample SIMD recurrence while retaining coefficient ramps.
        // Accumulation banks are initialized by their first active group so the
        // order of all nonzero resonator additions remains unchanged.
        alignas(32) float acc[2][kChunk][8];
        bool bankInitialized[2] = {false, false};

        for (int i = 0; i < kStrings; i += 8) {
            const int bankIndex = (i >> 3) & 1;
            bool groupActive = false;
            for (int lane = 0; lane < 8; ++lane) {
                const int index = i + lane;
                if (index >= kStrings)
                    break;
                if (re[index] != 0.f || im[index] != 0.f ||
                    drive[index] != 0.f || targetDrive[index] != 0.f) {
                    groupActive = true;
                    break;
                }
            }

            if (groupActive) {
                F8 x  = F8::load(&re[i]);
                F8 y  = F8::load(&im[i]);
                F8 c0 = F8::load(&cr[i]);
                F8 s0 = F8::load(&ci[i]);
                F8 d0 = F8::load(&drive[i]);
                const F8 dc = F8::load(&stepCr[i]);
                const F8 ds = F8::load(&stepCi[i]);
                const F8 dd = F8::load(&stepDrive[i]);
                auto& out = acc[bankIndex];
                const bool initializeBank = !bankInitialized[bankIndex];

                for (int k = 0; k < n; ++k) {
                    const F8 pos = F8::set(float(k + 1));
                    const F8 c = c0 + dc * pos;
                    const F8 s = s0 + ds * pos;
                    const F8 d = d0 + dd * pos;
                    // Resonator: nx = x*c - y*s + input*d ; y = x*s + y*c
                    const F8 nx = F8::fms(x, c, y * s) + F8::set(input[k]) * d;
                    y = F8::fma(x, s, y * c);
                    x = nx;
                    if (initializeBank)
                        y.store(out[k]);
                    else
                        (F8::load(out[k]) + y).store(out[k]);
                }
                x.store(&re[i]);
                y.store(&im[i]);
                bankInitialized[bankIndex] = true;
            }

            // Advance coefficient ramps even for silent resonators. This keeps
            // their latent state identical if a damper is lifted on a later block.
            for (int lane = 0; lane < 8; ++lane) {
                const int index = i + lane;
                if (index >= kStrings) break;
                cr[index]    += stepCr[index] * float(n);
                ci[index]    += stepCi[index] * float(n);
                drive[index] += stepDrive[index] * float(n);
            }
        }

        // A bank with no active strings contributes exact zeros to the mix.
        for (int bank = 0; bank < 2; ++bank) {
            if (bankInitialized[bank])
                continue;
            for (int k = 0; k < n; ++k)
                F8::zero().store(acc[bank][k]);
        }

        for (int k = 0; k < n; ++k) {
            float a = 0.f, b = 0.f;
            for (int lane = 0; lane < 8; ++lane) {
                a += acc[0][k][lane];
                b += acc[1][k][lane];
            }
            left[k]  += (a + 0.30f * b) * mix;
            right[k] += (b + 0.30f * a) * mix;
        }
    }

private:

    void set(int i, float damperLift) {
        const float liftAmount = std::clamp(damperLift, 0.f, 1.f);
        lift[i] = liftAmount;
        targetCr[i] = closedCr[i] + liftAmount * (openCr[i] - closedCr[i]);
        targetCi[i] = closedCi[i] + liftAmount * (openCi[i] - closedCi[i]);
        targetDrive[i] = liftAmount * openDrive[i];
    }

    // Pad to multiple of 8 for AVX2 (88 -> 88, already ok; keep 96 for safety)
    static constexpr int kPad = (kStrings + 7) & ~7;
    alignas(32) std::array<float, kPad> re {}, im {}, cr {}, ci {}, drive {};
    alignas(32) std::array<float, kPad> targetCr {}, targetCi {}, targetDrive {};
    alignas(32) std::array<float, kPad> closedCr {}, closedCi {}, openCr {}, openCi {}, openDrive {};
    alignas(32) std::array<float, kPad> stepCr {}, stepCi {}, stepDrive {};
    std::array<float, kStrings> coupling {};
    std::array<double, kStrings> om {};
    std::array<float, kStrings> lift {};
    double sr = 48000.0;
    double scale = 1.0;
};

} // namespace fmvst
