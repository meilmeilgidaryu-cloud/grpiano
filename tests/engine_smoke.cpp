#include "src/engine/Piano.h"
#include "src/engine/VoiceThreadPool.h"
#include "src/dsp/Effects.h"
#include "src/dsp/CpuFeatures.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
int failures = 0;
void check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
bool finiteBuffer(const float* values, int count) {
    for (int i = 0; i < count; ++i) if (!std::isfinite(values[i])) return false;
    return true;
}

struct VoicePoolTestState {
    std::atomic<int> next {0};
    std::array<std::atomic<unsigned>, 512> visits {};
};

void countVoicePoolTasks(void* opaque, unsigned, unsigned) noexcept {
    auto& state = *static_cast<VoicePoolTestState*>(opaque);
    for (;;) {
        const int index = state.next.fetch_add(1, std::memory_order_relaxed);
        if (index >= static_cast<int>(state.visits.size()))
            return;
        state.visits[static_cast<std::size_t>(index)].fetch_add(
            1, std::memory_order_relaxed);
    }
}
}

int main() {
    using namespace fmvst;

    VoiceThreadPool voicePool;
    voicePool.prepare();
    check(voicePool.workerCount() >= 1 &&
          voicePool.workerCount() <= VoiceThreadPool::kMaxBackgroundWorkers + 1,
          "voice worker pool uses a bounded number of persistent workers");
    VoicePoolTestState poolState;
    voicePool.run(&countVoicePoolTasks, &poolState);
    bool allPoolTasksVisitedOnce = true;
    for (const auto& visitCount : poolState.visits)
        allPoolTasksVisitedOnce = allPoolTasksVisitedOnce &&
            visitCount.load(std::memory_order_relaxed) == 1u;
    check(allPoolTasksVisitedOnce,
          "voice worker pool completes each scheduled voice task exactly once");
    voicePool.shutdown();
    check(voicePool.workerCount() == 1,
          "voice worker pool returns to serial mode after shutdown");

    const auto cpu = detectCpuRuntimeFeatures();
    check(cpu.supportsAvx2Fma3(),
          "Windows Release runner exposes AVX2, FMA3, OSXSAVE and enabled XCR0 YMM state");
    check(PianoModel::keys() == 88, "Meta Piano data contains all 88 keys");
    check(PianoModel::layers() == 4, "Meta Piano data contains four velocity layers");
    check(PianoModel::partials() == 128, "Meta Piano data contains 128 measured partial slots");
    check(PianoModel::envelopePoints() >= 24,
          "Meta Piano stores a dense, time-varying synthesized excitation envelope");
    check(PianoModel::partialPoints() >= 16,
          "Meta Piano stores time-varying partial trajectories");

    for (int note = 21; note <= 108; ++note) {
        for (int velocity : {1, 24, 32, 48, 64, 80, 96, 112, 127}) {
            const auto noteData = PianoModel::lookup(note, velocity);
            check(std::isfinite(noteData.cents) && std::isfinite(noteData.inharmonicity),
                  "Meta Piano pitch and stiffness measurements are finite");
            check(noteData.attack >= 0.003f && noteData.attack <= 0.18f,
                  "Meta Piano measured attack is clamped to the supported range");
            check(noteData.decayT20 > 0.f && std::isfinite(noteData.decayT20),
                  "Meta Piano measured decay is finite");
            bool hasPartial = false;
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const auto& p = noteData.partial[h];
                check(std::isfinite(p.phase) && std::isfinite(p.secondaryPhase) && std::isfinite(p.beatCents) &&
                      std::isfinite(p.unisonLevel) && p.unisonLevel >= 0.f && p.unisonLevel <= 0.9f &&
                      std::isfinite(p.decayT20) && p.decayT20 >= 0.15f && p.decayT20 <= 18.f,
                      "Meta Piano measured partial phase, beat split and unison strength are finite");
                for (int point = 0; point < PianoModel::partialPoints(); ++point) {
                    check(std::isfinite(p.amplitude[point]) &&
                          std::isfinite(p.ratio[point]) && std::isfinite(p.stereo[point]),
                          "Meta Piano interpolated partial trajectory is finite");
                    hasPartial = hasPartial || p.amplitude[point] > 1e-7f;
                }
            }
            check(hasPartial, "every measured key/velocity pair has audible partial data");
        }
    }
    const auto dynamicNote = PianoModel::lookup(60, 96);
    float previousEnvelope = -1.f;
    bool envelopeChanges = false;
    for (int point = 0; point < PianoModel::envelopePoints(); ++point) {
        const float seconds = pianodata::kEnvelopeTimes[point];
        const float value = PianoModel::envelope(dynamicNote, seconds);
        check(std::isfinite(value) && value >= 0.f,
              "measured note envelope is finite and non-negative");
        if (previousEnvelope >= 0.f && std::fabs(value - previousEnvelope) > 1e-4f)
            envelopeChanges = true;
        previousEnvelope = value;
    }
    check(envelopeChanges, "measured note envelope retains time-dependent dynamics");

    bool partialCurveChanges = false;
    for (int h = 0; h < PianoModel::partials(); ++h) {
        float previous = -1.f;
        for (int point = 0; point < PianoModel::partialPoints(); ++point) {
            const float seconds = pianodata::kPartialTimes[point];
            const float value = PianoModel::partialAmplitude(dynamicNote, h, seconds);
            const float ratio = PianoModel::partialRatio(dynamicNote, h, seconds);
            const float stereo = PianoModel::partialStereo(dynamicNote, h, seconds);
            check(std::isfinite(value) && value >= 0.f && std::isfinite(ratio) && ratio > 0.f
                  && std::isfinite(stereo) && stereo >= -0.9f && stereo <= 0.9f,
                  "time-varying partial amplitude, frequency and stereo remain finite");
            if (previous >= 0.f && std::fabs(value - previous) > 1e-4f)
                partialCurveChanges = true;
            previous = value;
        }
    }
    check(partialCurveChanges, "partial envelopes evolve over measured time points");

    for (int band = 0; band < PianoModel::noiseBands(); ++band) {
        for (int point = 0; point < PianoModel::partialPoints(); ++point) {
            const float value = dynamicNote.noise[band][point];
            const float pan = dynamicNote.noisePan[band][point];
            check(std::isfinite(value) && value >= 0.f &&
                  std::isfinite(pan) && pan >= -0.85f && pan <= 0.85f,
                  "time-varying residual noise amplitude and stereo are finite");
        }
    }

    check(PianoModel::bodyModes() == 24,
          "Meta Piano data contains 24 measured soundboard modes");
    for (int mode = 0; mode < PianoModel::bodyModes(); ++mode) {
        check(PianoModel::bodyModeHz(mode) > 0.f &&
              PianoModel::bodyModeTau(mode) > 0.f &&
              std::isfinite(dynamicNote.bodyPan[mode]) &&
              dynamicNote.bodyPan[mode] >= -0.85f &&
              dynamicNote.bodyPan[mode] <= 0.85f,
              "Meta Piano soundboard modes have measured frequency, decay and stereo position");
    }
    for (int note = 0; note <= 127; ++note) {
        for (int velocity : {0, 1, 30, 62, 94, 126, 127, 200, -10}) {
            const auto noteData = PianoModel::lookup(note, velocity);
            check(std::isfinite(noteData.cents) && std::isfinite(noteData.inharmonicity) &&
                  std::isfinite(noteData.sustainGain) && noteData.sustainGain >= 0.5f &&
                  noteData.sustainGain <= 2.0f,
                  "note pitch and measured sustain-gain parameters are finite");
            for (int h = 0; h < PianoModel::partials(); ++h) {
                const auto& p = noteData.partial[h];
                check(std::isfinite(p.phase) && std::isfinite(p.beatCents) &&
                      std::isfinite(p.unisonLevel) && p.unisonLevel >= 0.f && p.unisonLevel <= 0.9f,
                      "interpolated partial phase and unison measurements are finite");
                for (int point = 0; point < PianoModel::partialPoints(); ++point)
                    check(std::isfinite(p.amplitude[point]) &&
                          std::isfinite(p.ratio[point]) && std::isfinite(p.stereo[point]),
                          "interpolated partial curves are finite");
            }
        }
    }

    PianoTone tone;
    PianoVoice voice;
    voice.prepare(48000.0);
    voice.start(0, 60, 96, tone, 1);
    check(voice.active && voice.held && voice.note == 60, "starting a note activates the voice");
    check(std::isfinite(voice.measuredStereoWidthCorrection()) &&
          voice.measuredStereoWidthCorrection() >= 0.5f &&
          voice.measuredStereoWidthCorrection() <= 1.8f,
          "additive stereo width is calibrated within safe bounds");

    float peak = 0;
    for (int block = 0; block < 24; ++block) {
        float left[kChunk] = {}, right[kChunk] = {};
        voice.render(left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk), "voice output remains finite");
        for (int i = 0; i < kChunk; ++i)
            peak = std::max(peak, std::max(std::fabs(left[i]), std::fabs(right[i])));
    }
    check(peak > 1e-6f, "a played note produces audible output");
    voice.release();
    check(!voice.held, "release clears the held state");

    voice.start(0, 67, 80, tone, 2);
    voice.setSustain(true);
    voice.release();
    check(voice.sustained, "sustain holds a released note");
    voice.setSustain(false);
    check(!voice.sustained, "releasing sustain clears the pedal state");

    // Turning an already-off sustain pedal off must not apply the damper twice.
    PianoVoice releaseOnly, releaseThenPedalOff;
    releaseOnly.prepare(48000.0);
    releaseThenPedalOff.prepare(48000.0);
    releaseOnly.start(0, 60, 96, tone, 77);
    releaseThenPedalOff.start(0, 60, 96, tone, 77);
    releaseOnly.release();
    releaseThenPedalOff.release();
    releaseThenPedalOff.setSustain(false);
    float onceL[kChunk] = {}, onceR[kChunk] = {};
    float twiceL[kChunk] = {}, twiceR[kChunk] = {};
    releaseOnly.render(onceL, onceR, kChunk);
    releaseThenPedalOff.render(twiceL, twiceR, kChunk);
    bool sameRelease = true;
    for (int i = 0; i < kChunk; ++i)
        sameRelease = sameRelease && std::fabs(onceL[i] - twiceL[i]) < 1e-7f
                                  && std::fabs(onceR[i] - twiceR[i]) < 1e-7f;
    check(sameRelease, "releasing an already-off sustain pedal does not double-damp a voice");

    PianoVoice halfPedalVoice;
    halfPedalVoice.prepare(48000.0);
    halfPedalVoice.start(0, 60, 96, tone, 79);
    halfPedalVoice.setSustainAmount(0.5f);
    halfPedalVoice.release();
    check(halfPedalVoice.sustained &&
          std::fabs(halfPedalVoice.sustainPedalAmount() - 0.5f) < 1e-6f,
          "half-pedal holds released voice with a continuous damper-lift amount");
    halfPedalVoice.setSustainAmount(0.85f);
    check(halfPedalVoice.sustained &&
          std::fabs(halfPedalVoice.sustainPedalAmount() - 0.85f) < 1e-6f,
          "increasing pedal depth updates released-note damping without restarting its envelope");
    halfPedalVoice.setSustainAmount(0.f);
    check(!halfPedalVoice.sustained &&
          halfPedalVoice.sustainPedalAmount() == 0.f,
          "lifting a half pedal starts full damper closure");

    PianoVoice shallowPedalVoice, deepPedalVoice;
    shallowPedalVoice.prepare(48000.0);
    deepPedalVoice.prepare(48000.0);
    shallowPedalVoice.start(0, 60, 96, tone, 80);
    deepPedalVoice.start(0, 60, 96, tone, 80);
    shallowPedalVoice.setSustainAmount(0.25f);
    deepPedalVoice.setSustainAmount(0.90f);
    for (int block = 0; block < 12; ++block) {
        float shallowL[kChunk] = {}, shallowR[kChunk] = {};
        float deepL[kChunk] = {}, deepR[kChunk] = {};
        shallowPedalVoice.render(shallowL, shallowR, kChunk);
        deepPedalVoice.render(deepL, deepR, kChunk);
    }
    shallowPedalVoice.release();
    deepPedalVoice.release();
    double shallowLateEnergy = 0.0;
    double deepLateEnergy = 0.0;
    for (int block = 0; block < 96; ++block) {
        float shallowL[kChunk] = {}, shallowR[kChunk] = {};
        float deepL[kChunk] = {}, deepR[kChunk] = {};
        shallowPedalVoice.render(shallowL, shallowR, kChunk);
        deepPedalVoice.render(deepL, deepR, kChunk);
        if (block >= 64) {
            for (int i = 0; i < kChunk; ++i) {
                shallowLateEnergy += double(shallowL[i]) * shallowL[i] +
                                     double(shallowR[i]) * shallowR[i];
                deepLateEnergy += double(deepL[i]) * deepL[i] +
                                  double(deepR[i]) * deepR[i];
            }
        }
    }
    check(deepLateEnergy > shallowLateEnergy * 1.05,
          "deeper half-pedal preserves more released-note energy");

    PianoVoice longRelease;
    longRelease.prepare(48000.0);
    longRelease.start(0, 60, 96, tone, 78);
    // Let the measured attack settle into its decay phase before checking
    // damper behaviour. Releasing during the first few milliseconds lets the
    // natural attack rise mask the reduction from the recursive damper.
    for (int block = 0; block < 600; ++block) {
        float preL[kChunk] = {}, preR[kChunk] = {};
        longRelease.render(preL, preR, kChunk);
    }
    longRelease.release();
    double earlyReleaseEnergy = 0.0;
    double lateReleaseEnergy = 0.0;
    bool releaseFinite = true;
    for (int block = 0; block < 160; ++block) {
        float relL[kChunk] = {}, relR[kChunk] = {};
        longRelease.render(relL, relR, kChunk);
        releaseFinite = releaseFinite && finiteBuffer(relL, kChunk)
                        && finiteBuffer(relR, kChunk);
        double blockEnergy = 0.0;
        for (int i = 0; i < kChunk; ++i)
            blockEnergy += double(relL[i]) * relL[i] + double(relR[i]) * relR[i];
        if (block < 16)
            earlyReleaseEnergy += blockEnergy;
        if (block >= 144)
            lateReleaseEnergy += blockEnergy;
    }
    check(releaseFinite, "recursive damper decay remains finite across audio blocks");
    check(earlyReleaseEnergy > 0.0 && lateReleaseEnergy < earlyReleaseEnergy,
          "recursive damper decay continuously reduces released-note energy");

    voice.start(0, -12, 90, tone, 3);
    check(voice.note == 21, "low notes clamp to the lowest measured key");
    voice.start(0, 200, 90, tone, 4);
    check(voice.note == 108, "high notes clamp to the highest measured key");

    voice.prepare(8000.0); // High noise bands must be disabled above Nyquist.
    voice.start(0, 60, 90, tone, 5);
    float lowRateLeft[kChunk] = {}, lowRateRight[kChunk] = {};
    voice.render(lowRateLeft, lowRateRight, kChunk);
    check(finiteBuffer(lowRateLeft, kChunk) && finiteBuffer(lowRateRight, kChunk),
          "low sample rates do not create invalid noise filters");

    voice.prepare(0.0);
    voice.start(0, 60, 90, tone, 6);
    float oversizedLeft[kChunk + 1] = {}, oversizedRight[kChunk + 1] = {};
    oversizedLeft[kChunk] = 123.f;
    voice.render(oversizedLeft, oversizedRight, kChunk + 1);
    check(oversizedLeft[kChunk] == 123.f, "oversized voice blocks are rejected safely");

    check(Sympathetic::kStrings == 88 && Sympathetic::kLowest == 21,
          "sympathetic resonator bank covers all 88 piano keys");
    Sympathetic sympathetic;
    sympathetic.prepare(0.0, -1.0);
    sympathetic.update([](int note) { return note == 60; });
    float left[kChunk] = {}, right[kChunk] = {};
    left[0] = right[0] = 0.25f;
    sympathetic.process(1.5f, left, right, kChunk);
    check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk), "sympathetic output remains finite");
    sympathetic.process(NAN, left, right, kChunk);
    check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
          "non-finite resonance amounts are treated as zero");
    sympathetic.update([](int) { return true; });
    for (int block = 0; block < 8; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
              "open-pedal sympathetic transition remains finite");
    }
    sympathetic.update([](int) { return false; });
    bool transitionFinite = true;
    for (int block = 0; block < 32; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        transitionFinite = transitionFinite && finiteBuffer(left, kChunk)
                           && finiteBuffer(right, kChunk);
    }
    check(transitionFinite, "damper closure smoothly transitions all sympathetic strings");

    sympathetic.update([](int) { return 0.5f; });
    for (int block = 0; block < 8; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
              "half-pedal sympathetic resonators remain finite");
    }
    sympathetic.update([](int note) { return note == 60 ? 0.25f : 0.0f; });
    for (int block = 0; block < 8; ++block) {
        std::fill(left, left + kChunk, 0.f);
        std::fill(right, right + kChunk, 0.f);
        sympathetic.process(1.5f, left, right, kChunk);
        check(finiteBuffer(left, kChunk) && finiteBuffer(right, kChunk),
              "per-string half-pedal depth transitions remain finite");
    }

    float untouchedLeft = 1.25f, untouchedRight = -0.75f;
    Chorus unpreparedChorus;
    Echo unpreparedEcho;
    Reverb unpreparedReverb;
    unpreparedChorus.process(0.5f, untouchedLeft, untouchedRight);
    unpreparedEcho.process(0.5f, untouchedLeft, untouchedRight);
    unpreparedReverb.process(0.5f, untouchedLeft, untouchedRight);
    check(untouchedLeft == 1.25f && untouchedRight == -0.75f,
          "unprepared effects safely leave the output untouched");

    Chorus chorus;
    chorus.prepare(-1.0); // Invalid sample rates fall back to a safe default.
    chorus.set(NAN, NAN, NAN, NAN);
    Echo echo;
    echo.prepare(0.0);
    echo.set(NAN, NAN, NAN);
    Reverb reverb;
    reverb.prepare(0.0, -1.0, NAN);
    reverb.tune(NAN, NAN);
    float effectLeft = 0, effectRight = 0;
    for (int i = 0; i < 20000; ++i) {
        const float input = i == 0 ? 0.5f : 0.f;
        chorus.process(input, effectLeft, effectRight);
        echo.process(input, effectLeft, effectRight);
        reverb.process(input, effectLeft, effectRight);
    }
    check(std::isfinite(effectLeft) && std::isfinite(effectRight), "send effects remain finite after an impulse");

    // Exercise the optimized one-wrap delay read at both extreme Chorus tap
    // delays and at Echo's maximum delay across every supported sample rate.
    for (const double sampleRate : {8000.0, 44100.0, 48000.0, 96000.0, 384000.0}) {
        for (const double baseDelay : {0.001, 0.060}) {
            Chorus edgeChorus;
            edgeChorus.prepare(sampleRate);
            edgeChorus.set(10.0, 0.010, baseDelay, 0.8);
            bool chorusFinite = true;
            const int chorusFrames = static_cast<int>(sampleRate * 0.25);
            for (int frame = 0; frame < chorusFrames; ++frame) {
                float left = 0.f, right = 0.f;
                edgeChorus.process(frame == 0 ? 0.5f : 0.f, left, right);
                chorusFinite = chorusFinite && std::isfinite(left) && std::isfinite(right);
            }
            check(chorusFinite,
                  "Chorus minimum/maximum delay taps remain finite at supported sample rates");
        }

        for (const double delay : {0.005, 1.500}) {
            Echo edgeEcho;
            edgeEcho.prepare(sampleRate);
            edgeEcho.set(delay, delay, 0.85);
            bool echoFinite = true;
            const int echoFrames = static_cast<int>(sampleRate * (delay + 0.10));
            for (int frame = 0; frame < echoFrames; ++frame) {
                float left = 0.f, right = 0.f;
                edgeEcho.process(frame == 0 ? 0.5f : 0.f, left, right);
                echoFinite = echoFinite && std::isfinite(left) && std::isfinite(right);
            }
            check(echoFinite,
                  "Echo minimum/maximum delay taps remain finite at supported sample rates");
        }
    }

    if (failures != 0) { std::fprintf(stderr, "%d engine smoke test(s) failed\n", failures); return 1; }
    std::puts("all engine smoke tests passed");
    return 0;
}