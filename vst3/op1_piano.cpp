// Windows VST 3 instrument wrapper for the Fmvst piano engine.
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ustring.h"

#include "src/engine/Piano.h"
#include "src/engine/VoiceThreadPool.h"
#include "src/dsp/Effects.h"
#include "src/dsp/CpuFeatures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <atomic>

namespace Steinberg {
namespace Vst {
namespace {

using namespace fmvst;

enum ParameterId : ParamID {
    kBrightnessId = 1001,
    kWarmthId     = 1002,
    kResonanceId  = 1003,
    kSpaceId      = 1004,
    kOutputId     = 1005,
    kSustainId    = 1006,
    kSoftPedalId  = 1007
};

constexpr int kVoiceCount = 128;
constexpr int32 kStateMagic = 0x4F503150; // "OP1P"

struct ParameterCursor {
    IParamValueQueue* queue = nullptr;
    ParamID id = 0;
    int32 index = 0;
    int32 count = 0;
    int32 offset = 0;
    ParamValue value = 0.0;
    bool hasPoint = false;
};

struct alignas(64) VoiceMixScratch {
    alignas(32) float left[fmvst::kChunk] {};
    alignas(32) float right[fmvst::kChunk] {};
};

class FmvstPiano final : public SingleComponentEffect, public IMidiMapping {
public:
    FmvstPiano() = default;
    ~FmvstPiano() override { voiceWorkers.shutdown(); }

    static FUnknown* createInstance(void*) {
        return static_cast<IAudioProcessor*>(new FmvstPiano());
    }

    tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE {
        if (!detectCpuRuntimeFeatures().supportsAvx2Fma3())
            return kResultFalse;

        const auto result = SingleComponentEffect::initialize(context);
        if (result != kResultOk)
            return result;

        addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
        addEventInput(STR16("MIDI In"), 16);

        const int32 flags = ParameterInfo::kCanAutomate;
        parameters.addParameter(USTRING("Brightness"), nullptr,
                                kStepCountContinuous, 0.50, flags, kBrightnessId);
        parameters.addParameter(USTRING("Warmth"), nullptr,
                                kStepCountContinuous, 0.65, flags, kWarmthId);
        parameters.addParameter(USTRING("String Resonance"), nullptr,
                                kStepCountContinuous, 0.50, flags, kResonanceId);
        parameters.addParameter(USTRING("Room"), nullptr,
                                kStepCountContinuous, 0.45, flags, kSpaceId);
        parameters.addParameter(USTRING("Output"), USTRING("%"),
                                kStepCountContinuous, 0.80, flags, kOutputId);
        parameters.addParameter(USTRING("Sustain Pedal"), USTRING("%"),
                                kStepCountContinuous, 0.0, flags, kSustainId);
        parameters.addParameter(USTRING("Soft Pedal"), nullptr,
                                kStepCountToggle, 0.0, flags, kSoftPedalId);

        resetEngine();
        return kResultOk;
    }

    tresult PLUGIN_API setActive(TBool state) SMTG_OVERRIDE {
        if (state) {
            if (!voiceWorkers.hasBackgroundWorkers())
                voiceWorkers.prepare();
            resetEngine();
        } else {
            voiceWorkers.shutdown();
        }
        return kResultOk;
    }

    tresult PLUGIN_API setupProcessing(ProcessSetup& setup) SMTG_OVERRIDE {
        const auto result = SingleComponentEffect::setupProcessing(setup);
        if (result != kResultOk)
            return result;

        if (!std::isfinite(setup.sampleRate) ||
            setup.sampleRate < 8000.0 || setup.sampleRate > 384000.0)
            return kResultFalse;

        sampleRate = setup.sampleRate;
        voiceWorkers.prepare();
        resetEngine();
        return kResultOk;
    }

    tresult PLUGIN_API canProcessSampleSize(int32 symbolicSampleSize) SMTG_OVERRIDE {
        return symbolicSampleSize == kSample32 ? kResultTrue : kResultFalse;
    }

    tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs, int32 numIns,
                                          SpeakerArrangement* outputs,
                                          int32 numOuts) SMTG_OVERRIDE {
        if (numIns != 0 || numOuts != 1 || outputs == nullptr)
            return kResultFalse;
        if (outputs[0] != SpeakerArr::kStereo && outputs[0] != SpeakerArr::kMono)
            return kResultFalse;
        return SingleComponentEffect::setBusArrangements(inputs, numIns, outputs, numOuts);
    }

    uint32 PLUGIN_API getTailSamples() SMTG_OVERRIDE {
        return static_cast<uint32>(sampleRate * 5.0);
    }

    tresult PLUGIN_API getMidiControllerAssignment(int32 busIndex, int16,
                                                    CtrlNumber midiControllerNumber,
                                                    ParamID& tag) SMTG_OVERRIDE {
        if (busIndex != 0)
            return kResultFalse;
        if (midiControllerNumber == kCtrlSustainOnOff) {
            tag = kSustainId;
            return kResultTrue;
        }
        if (midiControllerNumber == kCtrlSoftPedalOnOff) {
            tag = kSoftPedalId;
            return kResultTrue;
        }
        return kResultFalse;
    }

    tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE {
        if (data.numSamples <= 0 || data.numOutputs <= 0 || data.outputs == nullptr)
            return kResultOk;
        if (data.symbolicSampleSize != kSample32)
            return kResultFalse;

        auto& output = data.outputs[0];
        if (output.numChannels < 1 || output.channelBuffers32 == nullptr)
            return kResultFalse;

        for (int32 channel = 0; channel < output.numChannels; ++channel) {
            if (output.channelBuffers32[channel] == nullptr)
                return kResultFalse;
            std::fill_n(output.channelBuffers32[channel], data.numSamples, 0.0f);
        }
        output.silenceFlags = 0;

        float* outLeft = output.channelBuffers32[0];
        float* outRight = output.numChannels > 1 ? output.channelBuffers32[1] : nullptr;

        std::array<ParameterCursor, 8> parameterCursors {};
        int32 parameterCursorCount = 0;
        if (data.inputParameterChanges != nullptr) {
            const int32 queueCount = std::min<int32>(
                data.inputParameterChanges->getParameterCount(),
                static_cast<int32>(parameterCursors.size()));
            for (int32 i = 0; i < queueCount; ++i) {
                auto* queue = data.inputParameterChanges->getParameterData(i);
                if (queue == nullptr)
                    continue;
                auto& cursor = parameterCursors[static_cast<size_t>(parameterCursorCount++)];
                cursor.queue = queue;
                cursor.id = queue->getParameterId();
                cursor.count = queue->getPointCount();
                loadNextParameterPoint(cursor, data.numSamples);
            }
        }

        IEventList* events = data.inputEvents;
        const int32 eventCount = events != nullptr ? events->getEventCount() : 0;
        int32 eventIndex = 0;
        Event nextEvent {};
        bool hasEvent = readNextEvent(events, eventCount, eventIndex, nextEvent);

        int32 position = 0;
        while (position < data.numSamples) {
            while (hasEvent && eventOffset(nextEvent, data.numSamples) <= position) {
                handleEvent(nextEvent);
                hasEvent = readNextEvent(events, eventCount, eventIndex, nextEvent);
            }

            for (int32 i = 0; i < parameterCursorCount; ++i) {
                auto& cursor = parameterCursors[static_cast<size_t>(i)];
                while (cursor.hasPoint && cursor.offset <= position) {
                    applyParameter(cursor.id, cursor.value);
                    ++cursor.index;
                    loadNextParameterPoint(cursor, data.numSamples);
                }
            }

            int32 end = std::min<int32>(data.numSamples, position + fmvst::kChunk);
            if (hasEvent) {
                const int32 offset = eventOffset(nextEvent, data.numSamples);
                if (offset > position)
                    end = std::min(end, offset);
            }
            for (int32 i = 0; i < parameterCursorCount; ++i) {
                const auto& cursor = parameterCursors[static_cast<size_t>(i)];
                if (cursor.hasPoint && cursor.offset > position)
                    end = std::min(end, cursor.offset);
            }

            if (end <= position)
                end = std::min<int32>(data.numSamples, position + 1);

            renderSegment(outLeft, outRight, position, end - position);
            position = end;
        }

        while (hasEvent && eventOffset(nextEvent, data.numSamples) <= data.numSamples) {
            handleEvent(nextEvent);
            hasEvent = readNextEvent(events, eventCount, eventIndex, nextEvent);
        }
        for (int32 i = 0; i < parameterCursorCount; ++i) {
            auto& cursor = parameterCursors[static_cast<size_t>(i)];
            while (cursor.hasPoint && cursor.offset <= data.numSamples) {
                applyParameter(cursor.id, cursor.value);
                ++cursor.index;
                loadNextParameterPoint(cursor, data.numSamples);
            }
        }

        return kResultOk;
    }

    tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE {
        if (state == nullptr)
            return kInvalidArgument;

        IBStreamer streamer(state, kLittleEndian);
        int32 magic = 0;
        float values[7] {};
        if (!streamer.readInt32(magic) || magic != kStateMagic)
            return kResultFalse;
        for (float& value : values) {
            if (!streamer.readFloat(value) || !std::isfinite(value))
                return kResultFalse;
        }

        const ParamValue brightness = std::clamp<double>(values[0], 0.0, 1.0);
        const ParamValue warmth = std::clamp<double>(values[1], 0.0, 1.0);
        const ParamValue resonance = std::clamp<double>(values[2], 0.0, 1.0);
        const ParamValue room = std::clamp<double>(values[3], 0.0, 1.0);
        const ParamValue output = std::clamp<double>(values[4], 0.0, 1.0);
        const ParamValue sustainValue = std::clamp<ParamValue>(values[5], 0.0, 1.0);
        const ParamValue softValue = values[6] >= 0.5f ? 1.0 : 0.0;

        setParamNormalized(kBrightnessId, brightness);
        setParamNormalized(kWarmthId, warmth);
        setParamNormalized(kResonanceId, resonance);
        setParamNormalized(kSpaceId, room);
        setParamNormalized(kOutputId, output);
        setParamNormalized(kSustainId, sustainValue);
        setParamNormalized(kSoftPedalId, softValue);

        applyParameter(kBrightnessId, brightness);
        applyParameter(kWarmthId, warmth);
        applyParameter(kResonanceId, resonance);
        applyParameter(kSpaceId, room);
        applyParameter(kOutputId, output);
        applyParameter(kSustainId, sustainValue);
        applyParameter(kSoftPedalId, softValue);
        return kResultOk;
    }

    tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE {
        if (state == nullptr)
            return kInvalidArgument;

        IBStreamer streamer(state, kLittleEndian);
        streamer.writeInt32(kStateMagic);
        streamer.writeFloat(tone.brightness);
        streamer.writeFloat(tone.warmth);
        streamer.writeFloat(tone.resonance);
        streamer.writeFloat(tone.space);
        streamer.writeFloat(outputGain);
        streamer.writeFloat(globalSustain);
        streamer.writeFloat(globalSoftPedal ? 1.0f : 0.0f);
        return kResultOk;
    }

    OBJ_METHODS(FmvstPiano, SingleComponentEffect)
    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE {
        DEF_INTERFACE(IMidiMapping)
        return SingleComponentEffect::queryInterface(_iid, obj);
    }
    REFCOUNT_METHODS(SingleComponentEffect)

private:
    struct VoiceRenderJobContext {
        PianoVoice* voices = nullptr;
        VoiceMixScratch* scratch = nullptr;
        const int* activeVoiceIndices = nullptr;
        int activeCount = 0;
        int samples = 0;
        std::atomic<int> next {0};
    };

    static void renderVoiceWorker(void* opaque, unsigned, unsigned) noexcept {
        auto& job = *static_cast<VoiceRenderJobContext*>(opaque);
        for (;;) {
            const int activeSlot = job.next.fetch_add(1, std::memory_order_relaxed);
            if (activeSlot >= job.activeCount)
                return;
            const int voiceIndex = job.activeVoiceIndices[activeSlot];
            auto& destination = job.scratch[voiceIndex];
            std::fill_n(destination.left, job.samples, 0.0f);
            std::fill_n(destination.right, job.samples, 0.0f);
            // Each worker owns a different PianoVoice and a different scratch
            // pair. The caller performs the deterministic final reduction.
            job.voices[voiceIndex].render(
                destination.left, destination.right, job.samples, 1.0f);
        }
    }

    void renderVoices(float* left, float* right, int samples) {
        std::array<int, kVoiceCount> activeIndices {};
        int activeCount = 0;
        for (int index = 0; index < kVoiceCount; ++index) {
            if (voices[static_cast<size_t>(index)].active)
                activeIndices[static_cast<size_t>(activeCount++)] = index;
        }

        if (activeCount >= 8 && voiceWorkers.hasBackgroundWorkers()) {
            VoiceRenderJobContext job;
            job.voices = voices.data();
            job.scratch = voiceMixScratch.data();
            job.activeVoiceIndices = activeIndices.data();
            job.activeCount = activeCount;
            job.samples = samples;
            voiceWorkers.run(&renderVoiceWorker, &job);

            // Merge in the same ascending voice order as the old serial loop.
            // Worker completion order therefore cannot alter float summation.
            for (int active = 0; active < activeCount; ++active) {
                const int voiceIndex = activeIndices[static_cast<size_t>(active)];
                const auto& source = voiceMixScratch[static_cast<size_t>(voiceIndex)];
                for (int sample = 0; sample < samples; ++sample) {
                    left[sample] += source.left[sample] * 0.20f;
                    right[sample] += source.right[sample] * 0.20f;
                }
            }
            return;
        }

        for (int active = 0; active < activeCount; ++active) {
            auto& voice = voices[static_cast<size_t>(
                activeIndices[static_cast<size_t>(active)])];
            voice.render(left, right, samples, 0.20f);
        }
    }

    static int32 eventOffset(const Event& event, int32 numSamples) {
        return std::clamp<int32>(event.sampleOffset, 0, numSamples);
    }

    static bool readNextEvent(IEventList* events, int32 count, int32& index, Event& event) {
        while (events != nullptr && index < count) {
            if (events->getEvent(index++, event) == kResultOk)
                return true;
        }
        return false;
    }

    static void loadNextParameterPoint(ParameterCursor& cursor, int32 numSamples) {
        cursor.hasPoint = false;
        while (cursor.queue != nullptr && cursor.index < cursor.count) {
            if (cursor.queue->getPoint(cursor.index, cursor.offset, cursor.value) == kResultTrue) {
                cursor.offset = std::clamp<int32>(cursor.offset, 0, numSamples);
                cursor.hasPoint = true;
                return;
            }
            ++cursor.index;
        }
    }

    void applyParameter(ParamID id, ParamValue normalized) {
        const float value = static_cast<float>(std::clamp<ParamValue>(normalized, 0.0, 1.0));
        switch (id) {
            case kBrightnessId: tone.brightness = value; break;
            case kWarmthId:     tone.warmth = value; break;
            case kResonanceId:  tone.resonance = value; break;
            case kSpaceId:      tone.space = value; break;
            case kOutputId:     outputGain = value; break;
            case kSustainId:    setGlobalSustain(value); break;
            case kSoftPedalId:  setGlobalSoftPedal(value >= 0.5f); break;
            default: break;
        }
    }

    void setGlobalSustain(float amount) {
        globalSustain = std::clamp(amount, 0.f, 1.f);
        for (size_t channel = 0; channel < sustain.size(); ++channel) {
            sustain[channel] = globalSustain;
            for (auto& voice : voices) {
                if (voice.active && voice.channel == static_cast<int>(channel))
                    voice.setSustainAmount(sustain[channel]);
            }
        }
    }

    void setGlobalSoftPedal(bool down) {
        globalSoftPedal = down;
        softPedal.fill(down ? 1.0f : 0.0f);
    }

    void handleEvent(const Event& event) {
        if (event.busIndex != 0)
            return;

        if (event.type == Event::kNoteOnEvent) {
            const int channel = std::clamp<int>(event.noteOn.channel, 0, 15);
            const int note = event.noteOn.pitch;
            if (note < 21 || note > 108)
                return;
            const float velocity = std::clamp(event.noteOn.velocity, 0.0f, 1.0f);
            if (velocity <= 0.0f) {
                noteOff(channel, note);
                return;
            }

            PianoVoice* voice = nullptr;
            for (auto& candidate : voices) {
                if (!candidate.active) {
                    voice = &candidate;
                    break;
                }
            }
            if (voice == nullptr) {
                for (auto& candidate : voices) {
                    if (!candidate.held && !candidate.sustained &&
                        (voice == nullptr || candidate.level < voice->level))
                        voice = &candidate;
                }
            }
            if (voice == nullptr) {
                voice = &voices[0];
                for (auto& candidate : voices) {
                    if (candidate.age < voice->age)
                        voice = &candidate;
                }
            }

            voice->start(channel, note, std::max(1, static_cast<int>(velocity * 127.0f + 0.5f)),
                         tone, ++voiceStamp, softPedal[static_cast<size_t>(channel)]);
            if (sustain[static_cast<size_t>(channel)] > 0.005f)
                voice->setSustainAmount(sustain[static_cast<size_t>(channel)]);
            return;
        }

        if (event.type == Event::kNoteOffEvent) {
            const int note = event.noteOff.pitch;
            if (note >= 21 && note <= 108) {
                noteOff(std::clamp<int>(event.noteOff.channel, 0, 15), note);
            }
            return;
        }

        if (event.type == Event::kLegacyMIDICCOutEvent) {
            const int channel = std::clamp<int>(event.midiCCOut.channel, 0, 15);
            const int controller = event.midiCCOut.controlNumber;
            const int value = std::clamp<int>(event.midiCCOut.value, 0, 127);
            const size_t ch = static_cast<size_t>(channel);

            if (controller == 64) {
                sustain[ch] = float(value) / 127.f;
                for (auto& voice : voices) {
                    if (voice.active && voice.channel == channel)
                        voice.setSustainAmount(sustain[ch]);
                }
            } else if (controller == 67) {
                softPedal[ch] = value >= 64 ? 1.0f : 0.0f;
            } else if (controller == 120) {
                for (auto& voice : voices) {
                    if (voice.active && voice.channel == channel)
                        voice.kill();
                }
            } else if (controller == 123) {
                for (auto& voice : voices) {
                    if (voice.active && voice.channel == channel)
                        voice.release();
                }
            }
        }
    }

    void noteOff(int channel, int note) {
        PianoVoice* oldest = nullptr;
        for (auto& voice : voices) {
            if (voice.active && voice.held && voice.channel == channel && voice.note == note &&
                (oldest == nullptr || voice.age < oldest->age))
                oldest = &voice;
        }
        if (oldest != nullptr)
            oldest->release();
    }

    void resetEngine() {
        for (auto& voice : voices)
            voice.prepare(sampleRate);
        sustain.fill(globalSustain);
        softPedal.fill(globalSoftPedal ? 1.0f : 0.0f);
        voiceStamp = 0;
        strings.prepare(sampleRate, 1.7);
        reverb.prepare(sampleRate, 2.4, 4800.0);
    }

    void renderSegment(float* outLeft, float* outRight, int32 offset, int32 samples) {
        if (samples <= 0 || samples > fmvst::kChunk)
            return;

        float left[fmvst::kChunk] {};
        float right[fmvst::kChunk] {};
        renderVoices(left, right, samples);

        // Aggregate damper lift once while traversing voices. The old callback
        // rescanned all 64 voices for each of the 88 strings (5,632 comparisons
        // per 32-sample chunk) even though each voice contributes to one note.
        float globalPedalLift = 0.f;
        for (float pedal : sustain)
            globalPedalLift = std::max(globalPedalLift, pedal);
        std::array<float, Sympathetic::kStrings> sympatheticLift {};
        sympatheticLift.fill(globalPedalLift);
        std::array<bool, Sympathetic::kStrings> sympatheticHeld {};
        for (const auto& voice : voices) {
            if (!voice.active)
                continue;
            const int noteIndex = voice.note - Sympathetic::kLowest;
            if (noteIndex < 0 || noteIndex >= Sympathetic::kStrings)
                continue;
            const size_t index = static_cast<size_t>(noteIndex);
            if (voice.held) {
                sympatheticHeld[index] = true;
            } else if (voice.sustained) {
                sympatheticLift[index] = std::max(
                    sympatheticLift[index], voice.sustainPedalAmount());
            }
        }
        strings.update([&sympatheticLift, &sympatheticHeld](int note) {
            const int noteIndex = note - Sympathetic::kLowest;
            if (noteIndex < 0 || noteIndex >= Sympathetic::kStrings)
                return 0.f;
            const size_t index = static_cast<size_t>(noteIndex);
            return sympatheticHeld[index] ? 1.f : sympatheticLift[index];
        });
        strings.process(tone.resonance * 3.6f, left, right, samples);

        for (int32 i = 0; i < samples; ++i) {
            const float send = (left[i] + right[i]) * 0.5f * tone.space * 0.85f;
            reverb.process(send, left[i], right[i]);
            if (outRight != nullptr) {
                outLeft[offset + i] = left[i] * outputGain;
                outRight[offset + i] = right[i] * outputGain;
            } else {
                outLeft[offset + i] = (left[i] + right[i]) * 0.5f * outputGain;
            }
        }
    }

    double sampleRate = 48000.0;
    uint64_t voiceStamp = 0;
    PianoTone tone {};
    float outputGain = 0.80f;
    float globalSustain = 0.f;
    bool globalSoftPedal = false;
    VoiceThreadPool voiceWorkers;
    std::array<PianoVoice, kVoiceCount> voices {};
    std::array<VoiceMixScratch, kVoiceCount> voiceMixScratch {};
    std::array<float, 16> sustain {};
    std::array<float, 16> softPedal {};
    Sympathetic strings;
    Reverb reverb;
};

} // namespace
} // namespace Vst
} // namespace Steinberg

using namespace Steinberg;
using namespace Steinberg::Vst;

BEGIN_FACTORY_DEF("Fmvst Project", "https://github.com/yayulabuki-png/op1", "")

DEF_CLASS2(INLINE_UID(0x4B10A1F2, 0x7D21476A, 0xA4C5214B, 0x8E6F3D90),
           PClassInfo::kManyInstances,
           kVstAudioEffectClass,
           "Fmvst Piano",
           0,
           "Instrument|Synth",
           "1.0.0",
           kVstVersionString,
           FmvstPiano::createInstance)

END_FACTORY
