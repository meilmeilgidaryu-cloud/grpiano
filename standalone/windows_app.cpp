// Native Windows standalone piano with WinMM audio/MIDI and a built-in piano keyboard.
// No third-party runtime or audio SDK is required.
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <avrt.h>
#include <commctrl.h>

#include "src/engine/Piano.h"
#include "src/engine/VoiceThreadPool.h"
#include "src/dsp/Effects.h"
#include "src/dsp/CpuFeatures.h"
#include "WasapiLoopbackCapture.h"
#include "WasapiRenderOutput.h"
#if defined(FMVST_HAS_FXSOUND_DSP) && FMVST_HAS_FXSOUND_DSP
#include "DfxDsp.h"
#endif
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>
#include <propidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cwchar>
#include <cstdint>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <iterator>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace fmvst;

std::string utf8FromWide(const std::wstring& value) {
    if (value.empty())
        return {};
    const int sourceLength = static_cast<int>(value.size());
    const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        value.data(), sourceLength, nullptr, 0, nullptr, nullptr);
    if (required <= 0)
        return {};
    std::string result(static_cast<std::size_t>(required), char {});
    const int written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        value.data(), sourceLength, result.data(), required, nullptr, nullptr);
    return written == required ? result : std::string {};
}

std::string csvEscapeField(const std::string& value) {
    if (value.find(',') == std::string::npos &&
        value.find('"') == std::string::npos &&
        value.find('\r') == std::string::npos &&
        value.find('\n') == std::string::npos)
        return value;
    std::string escaped;
    escaped.reserve(value.size() + 2);
    escaped.push_back('"');
    for (char character : value) {
        if (character == '"')
            escaped.push_back('"');
        escaped.push_back(character);
    }
    escaped.push_back('"');
    return escaped;
}

constexpr wchar_t kWindowClass[] = L"FmvstPianoStandaloneWindow";
constexpr wchar_t kWindowTitle[] = L"Fmvst Piano";
constexpr wchar_t kFxWindowClass[] = L"FmvstPianoFxSoundWindow";
constexpr wchar_t kFxWindowTitle[] = L"FxSound Audio Enhancer";


constexpr int kAudioRate = 48000;
constexpr int kAudioFrames = 512; // renderer benchmark reference block and default output block
constexpr int kMinimumAudioFrames = 128;
constexpr int kMaximumAudioFrames = 1024;
constexpr int kAudioBufferCount = 3;
constexpr int kVoiceCount = 128;
constexpr int kAutomaticDiagnosticButtonId = 2206;
constexpr std::uint32_t kAutomaticDiagnosticFrames = 12u * kAudioRate;
constexpr std::array<int, 4> kAudioBufferOptions = {128, 256, 512, 1024};
constexpr std::array<std::uint32_t, 15> kAutomaticDiagnosticTargetFrames = {
    0u, 45u * kAudioFrames, 60u * kAudioFrames, 105u * kAudioFrames,
    135u * kAudioFrames, 165u * kAudioFrames, 210u * kAudioFrames,
    240u * kAudioFrames, 300u * kAudioFrames, 336u * kAudioFrames,
    390u * kAudioFrames, 435u * kAudioFrames, 540u * kAudioFrames,
    630u * kAudioFrames, 660u * kAudioFrames
};
constexpr UINT kAudioDeviceComboId = 2110;
constexpr UINT kAudioBufferComboId = 2111;
constexpr UINT kAudioApplyButtonId = 2112;
constexpr UINT kAudioRefreshButtonId = 2113;
constexpr UINT kMidiStatusLabelId = 2115;
constexpr UINT kAudioBackendComboId = 2116;
constexpr UINT kAudioDeviceLabelId = 2117;
constexpr UINT kFxWindowButtonId = 2210;
constexpr UINT kFxPowerCheckId = 2211;
constexpr UINT kFxResetButtonId = 2212;
constexpr UINT kFxEffectSliderBaseId = 2220;
constexpr std::array<const wchar_t*, 5> kFxEffectNames = {
    L"Clarity", L"Ambience", L"Surround Sound", L"Dynamic Boost", L"Bass Boost"
};
// FxSound's effect controls start at zero; the piano output remains neutral
// until the user raises an effect in the separate control window.
constexpr std::array<int, 5> kFxEffectDefaults = {0, 0, 0, 0, 0};

enum AudioBackend : int {
    kAudioBackendWinMM = 0,
    kAudioBackendWasapiShared = 1,
    kAudioBackendWasapiExclusive = 2,
    kAudioBackendAsio = 3
};

enum ParameterId {
    kBrightness = 1,
    kWarmth,
    kResonance,
    kRoom,
    kOutput
};

enum CommandType {
    kNoteOn = 1,
    kNoteOff,
    kControlChange,
    kSetParameter
};

struct Command {
    int type = 0;
    int channel = 0;
    int data1 = 0;
    int data2 = 0;
    float value = 0.0f;
};

class CommandQueue {
public:
    CommandQueue() { InitializeCriticalSection(&lock); }
    ~CommandQueue() { DeleteCriticalSection(&lock); }

    CommandQueue(const CommandQueue&) = delete;
    CommandQueue& operator=(const CommandQueue&) = delete;

    void push(const Command& command) {
        EnterCriticalSection(&lock);
        const size_t next = (writeIndex + 1) % commands.size();
        if (next == readIndex) {
            // Preserve the existing bounded-queue policy, but make dropped
            // MIDI/UI commands visible in the standalone diagnostics. Replacing
            // the oldest entry keeps the pending count unchanged.
            readIndex = (readIndex + 1) % commands.size();
            droppedCommandCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            pendingCommandCount.fetch_add(1, std::memory_order_release);
        }
        commands[writeIndex] = command;
        writeIndex = next;
        LeaveCriticalSection(&lock);
    }

    bool pop(Command& command) {
        // Empty-queue polls are the steady state during continuous audio.
        // Avoid entering the producer critical section when there is no work.
        if (pendingCommandCount.load(std::memory_order_acquire) == 0)
            return false;

        // The audio worker must never wait behind a UI/MIDI producer. If the
        // short producer critical section is occupied, defer this poll to the
        // next 32-frame render chunk; the queued command remains intact.
        if (!TryEnterCriticalSection(&lock)) {
            consumerLockContentionCount.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (readIndex == writeIndex) {
            // Defensive reconciliation: indices are authoritative while the
            // lock is held, so never leave a stale nonzero fast-path count.
            pendingCommandCount.store(0, std::memory_order_release);
            LeaveCriticalSection(&lock);
            return false;
        }
        command = commands[readIndex];
        readIndex = (readIndex + 1) % commands.size();
        pendingCommandCount.fetch_sub(1, std::memory_order_release);
        LeaveCriticalSection(&lock);
        return true;
    }

    void clear() {
        EnterCriticalSection(&lock);
        readIndex = writeIndex;
        pendingCommandCount.store(0, std::memory_order_release);
        LeaveCriticalSection(&lock);
    }

    void resetDiagnostics() {
        consumerLockContentionCount.store(0, std::memory_order_relaxed);
        droppedCommandCount.store(0, std::memory_order_relaxed);
    }

    std::uint64_t lockContentionCount() const {
        return consumerLockContentionCount.load(std::memory_order_relaxed);
    }

    std::uint64_t droppedCommands() const {
        return droppedCommandCount.load(std::memory_order_relaxed);
    }

private:
    CRITICAL_SECTION lock {};
    std::array<Command, 512> commands {};
    size_t readIndex = 0;
    size_t writeIndex = 0;
    std::atomic<std::uint32_t> pendingCommandCount {0};
    std::atomic<std::uint64_t> consumerLockContentionCount {0};
    std::atomic<std::uint64_t> droppedCommandCount {0};
};

struct alignas(64) VoiceMixScratch {
    alignas(32) float left[fmvst::kChunk] {};
    alignas(32) float right[fmvst::kChunk] {};
};

class PianoRenderer {
public:
    explicit PianoRenderer(CommandQueue& queue) : commandQueue(queue) {}
    ~PianoRenderer() { voiceWorkers.shutdown(); }

    void prepare(double sampleRate, bool enableParallelWorkers = true) {
        if (enableParallelWorkers)
            voiceWorkers.prepare();
        else
            voiceWorkers.shutdown();
        rate = sampleRate;
        for (auto& voice : voices)
            voice.prepare(rate);
        strings.prepare(rate, 1.7);
        reverb.prepare(rate, 2.4, 4200.0);
        sustain.fill(0.f);
        softPedal.fill(0.0f);
    }
    void setParallelVoiceRenderingEnabled(bool enabled) noexcept {
        parallelVoiceRenderingEnabled = enabled;
    }

    unsigned voiceWorkerCount() const noexcept {
        return voiceWorkers.workerCount();
    }

    void renderPcm16(short* output, int frameCount) {
        if (output == nullptr || frameCount <= 0)
            return;

        int offset = 0;
        while (offset < frameCount) {
            const int count = std::min(kChunk, frameCount - offset);
            applyQueuedCommands();

            float left[kChunk] {};
            float right[kChunk] {};

            // Sympathetic::update needs only the per-note damper lift. Aggregate
            // it during the existing voice traversal instead of rescanning all
            // 128 voices separately for each of the 88 strings.
            float globalPedalLift = 0.f;
            for (float pedal : sustain)
                globalPedalLift = std::max(globalPedalLift, pedal);
            std::array<float, Sympathetic::kStrings> sympatheticLift {};
            sympatheticLift.fill(globalPedalLift);
            std::array<bool, Sympathetic::kStrings> sympatheticHeld {};

            renderVoices(left, right, count);

            // The resonator bank is shared. Aggregate damper state only after
            // every independent voice render has completed.
            for (const auto& voice : voices) {
                if (!voice.active)
                    continue;
                const int noteIndex = voice.note - Sympathetic::kLowest;
                if (noteIndex < 0 || noteIndex >= Sympathetic::kStrings)
                    continue;
                if (voice.held) {
                    sympatheticHeld[static_cast<size_t>(noteIndex)] = true;
                } else if (voice.sustained) {
                    float& lift = sympatheticLift[static_cast<size_t>(noteIndex)];
                    lift = std::max(lift, voice.sustainPedalAmount());
                }
            }

            strings.update([&sympatheticLift, &sympatheticHeld](int note) {
                const int noteIndex = note - Sympathetic::kLowest;
                if (noteIndex < 0 || noteIndex >= Sympathetic::kStrings)
                    return 0.f;
                const size_t index = static_cast<size_t>(noteIndex);
                return sympatheticHeld[index] ? 1.f : sympatheticLift[index];
            });
            strings.process(tone.resonance * 3.6f, left, right, count);

            for (int i = 0; i < count; ++i) {
                const float send = (left[i] + right[i]) * 0.5f * tone.space * 0.90f;
                reverb.process(send, left[i], right[i]);

                const float l = std::clamp(left[i] * outputGain, -1.0f, 1.0f);
                const float r = std::clamp(right[i] * outputGain, -1.0f, 1.0f);
                output[(offset + i) * 2] = static_cast<short>(l * 32767.0f);
                output[(offset + i) * 2 + 1] = static_cast<short>(r * 32767.0f);
            }

            offset += count;
        }
    }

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

        if (parallelVoiceRenderingEnabled && activeCount >= 8 && voiceWorkers.hasBackgroundWorkers()) {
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

    void applyQueuedCommands() {
        Command command;
        while (commandQueue.pop(command)) {
            if (command.type == kNoteOn) {
                noteOn(command.channel, command.data1, command.data2);
            } else if (command.type == kNoteOff) {
                noteOff(command.channel, command.data1);
            } else if (command.type == kControlChange) {
                controlChange(command.channel, command.data1, command.data2);
            } else if (command.type == kSetParameter) {
                applyParameter(command.data1, command.value);
            }
        }
    }

    void noteOn(int channel, int note, int velocity) {
        if (note < 21 || note > 108 || velocity <= 0)
            return;

        PianoVoice* selected = nullptr;
        for (auto& voice : voices) {
            if (!voice.active) {
                selected = &voice;
                break;
            }
        }
        if (selected == nullptr) {
            for (auto& voice : voices) {
                if (!voice.held && !voice.sustained &&
                    (selected == nullptr || voice.level < selected->level))
                    selected = &voice;
            }
        }
        if (selected == nullptr) {
            selected = &voices[0];
            for (auto& voice : voices) {
                if (voice.age < selected->age)
                    selected = &voice;
            }
        }

        selected->start(channel, note, std::clamp(velocity, 1, 127), tone,
                        ++voiceStamp, softPedal[static_cast<size_t>(channel)]);
        if (sustain[static_cast<size_t>(channel)] > 0.005f)
            selected->setSustainAmount(sustain[static_cast<size_t>(channel)]);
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

    void controlChange(int channel, int controller, int value) {
        if (channel < 0 || channel > 15)
            return;
        const size_t ch = static_cast<size_t>(channel);
        if (controller == 64) {
            sustain[ch] = float(std::clamp(value, 0, 127)) / 127.f;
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

    void applyParameter(int id, float value) {
        value = std::clamp(value, 0.0f, 1.0f);
        switch (id) {
            case kBrightness: tone.brightness = value; break;
            case kWarmth: tone.warmth = value; break;
            case kResonance: tone.resonance = value; break;
            case kRoom: tone.space = value; break;
            case kOutput: outputGain = value; break;
            default: break;
        }
    }

    CommandQueue& commandQueue;
    VoiceThreadPool voiceWorkers;
    bool parallelVoiceRenderingEnabled = true;
    std::array<PianoVoice, kVoiceCount> voices {};
    std::array<VoiceMixScratch, kVoiceCount> voiceMixScratch {};
    std::array<float, 16> sustain {};
    std::array<float, 16> softPedal {};
    PianoTone tone {};
    Sympathetic strings;
    Reverb reverb;
    double rate = kAudioRate;
    uint64_t voiceStamp = 0;
    float outputGain = 0.80f;
};

struct AudioBuffer {
    WAVEHDR header {};
    std::array<short, kMaximumAudioFrames * 2> samples {};
};

struct AudioTimingSample {
    std::uint32_t firstFrame = 0;
    std::uint32_t frameCount = 0;
    std::uint64_t renderTicks = 0;
};

struct Slider {
    int controlId = 0;
    int parameterId = 0;
    const wchar_t* title = L"";
    HWND titleLabel = nullptr;
    HWND track = nullptr;
    HWND valueLabel = nullptr;
    int defaultValue = 50;
};

class App {
    static constexpr size_t kAudioDiagnosticSampleCapacity = 32768;

public:
    App() : renderer(std::make_unique<PianoRenderer>(commands)) {
        QueryPerformanceFrequency(&performanceFrequency);
        sliderData = {{
            {2001, kBrightness, L"Brightness", nullptr, nullptr, nullptr, 50},
            {2002, kWarmth, L"Warmth", nullptr, nullptr, nullptr, 65},
            {2003, kResonance, L"String Resonance", nullptr, nullptr, nullptr, 50},
            {2004, kRoom, L"Room", nullptr, nullptr, nullptr, 45},
            {2005, kOutput, L"Output", nullptr, nullptr, nullptr, 80}
        }};
        for (size_t i = 0; i < fxEffectValues.size(); ++i)
            fxEffectValues[i].store(kFxEffectDefaults[i], std::memory_order_relaxed);
    }

    ~App() {
        stopMidi();
        stopAudio();
        if (fxWindow != nullptr && IsWindow(fxWindow))
            DestroyWindow(fxWindow);
#if defined(FMVST_HAS_FXSOUND_DSP) && FMVST_HAS_FXSOUND_DSP
        fxDsp.reset();
#endif
        if (uiFont != nullptr)
            DeleteObject(uiFont);
        if (uiBackgroundBrush != nullptr)
            DeleteObject(uiBackgroundBrush);
        if (uiControlBrush != nullptr)
            DeleteObject(uiControlBrush);
        if (uiCardBrush != nullptr)
            DeleteObject(uiCardBrush);
        if (uiRaisedBrush != nullptr)
            DeleteObject(uiRaisedBrush);
        if (uiKeyWhiteBrush != nullptr)
            DeleteObject(uiKeyWhiteBrush);
        if (uiKeyBlackBrush != nullptr)
            DeleteObject(uiKeyBlackBrush);
        if (uiKeyActiveBrush != nullptr)
            DeleteObject(uiKeyActiveBrush);
        if (uiKeyBorderPen != nullptr)
            DeleteObject(uiKeyBorderPen);
        if (uiLiveBrush != nullptr)
            DeleteObject(uiLiveBrush);
        if (uiIdleBrush != nullptr)
            DeleteObject(uiIdleBrush);
        if (uiBorderPen != nullptr)
            DeleteObject(uiBorderPen);
        if (uiAccentPen != nullptr)
            DeleteObject(uiAccentPen);
        if (uiTitleFont != nullptr)
            DeleteObject(uiTitleFont);
        if (uiSmallFont != nullptr)
            DeleteObject(uiSmallFont);
    }

    int run(HINSTANCE instance, int showCommand) {
        WNDCLASSEXW wc {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = windowProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kWindowClass;

        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return 1;

        WNDCLASSEXW fxWc {};
        fxWc.cbSize = sizeof(fxWc);
        fxWc.lpfnWndProc = fxWindowProc;
        fxWc.hInstance = instance;
        fxWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        fxWc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        fxWc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        fxWc.lpszClassName = kFxWindowClass;
        if (!RegisterClassExW(&fxWc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return 1;

        // Compact, fixed-size instrument surface. The client layout is
        // designed around an 800 x 600 outer window rather than scaling down
        // the previous wide desktop layout.
        hwnd = CreateWindowExW(
            0, kWindowClass, kWindowTitle,
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            CW_USEDEFAULT, CW_USEDEFAULT, 800, 600,
            nullptr, nullptr, instance, this);
        if (hwnd == nullptr)
            return 2;

        ShowWindow(hwnd, showCommand);
        UpdateWindow(hwnd);

        MSG message {};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return static_cast<int>(message.wParam);
    }

    static LRESULT CALLBACK windowProc(HWND window, UINT message,
                                       WPARAM wParam, LPARAM lParam) {
        App* self = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<App*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd = window;
        }
        if (self != nullptr)
            return self->handleMessage(message, wParam, lParam);
        return DefWindowProcW(window, message, wParam, lParam);
    }

    static LRESULT CALLBACK fxWindowProc(HWND window, UINT message,
                                         WPARAM wParam, LPARAM lParam) {
        App* self = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<App*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->fxWindow = window;
        }
        if (self != nullptr)
            return self->handleFxWindowMessage(message, wParam, lParam);
        return DefWindowProcW(window, message, wParam, lParam);
    }

private:
    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                initializeUi();
                loadAudioSettings();
                refreshAudioDevices();
                renderer->prepare(kAudioRate);
                initializeFxSoundStage();
                startAudio();
                refreshMidiDevices();
                SetTimer(hwnd, 1, 250, nullptr);
                return 0;

            case WM_ERASEBKGND:
                return 1;

            case WM_CTLCOLORSTATIC: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(215, 222, 232));
                return reinterpret_cast<LRESULT>(uiBackgroundBrush);
            }

            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORLISTBOX: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkMode(dc, OPAQUE);
                SetBkColor(dc, RGB(36, 43, 53));
                SetTextColor(dc, RGB(239, 243, 248));
                return reinterpret_cast<LRESULT>(uiControlBrush);
            }

            case WM_CTLCOLORBTN: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(230, 236, 244));
                return reinterpret_cast<LRESULT>(uiBackgroundBrush);
            }

            case WM_DRAWITEM: {
                auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                if (item != nullptr && item->CtlType == ODT_BUTTON) {
                    drawOwnerButton(*item);
                    return TRUE;
                }
                return DefWindowProcW(hwnd, message, wParam, lParam);
            }

            case WM_PAINT:
                paint();
                return 0;

            case WM_HSCROLL:
                handleSlider(reinterpret_cast<HWND>(lParam));
                return 0;

            case WM_COMMAND:
                handleCommand(LOWORD(wParam), HIWORD(wParam));
                return 0;

            case WM_LBUTTONDOWN:
                if (!handleNavigationClick(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)))
                    handleMouseDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;

            case WM_LBUTTONUP:
                handleMouseUp();
                return 0;

            case WM_MOUSEMOVE:
                if ((wParam & MK_LBUTTON) != 0)
                    handleMouseDrag(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;

            case WM_CAPTURECHANGED:
                releaseMouseNote();
                return 0;

            case WM_KEYDOWN:
                handleKeyDown(wParam, lParam);
                return 0;

            case WM_KEYUP:
                handleKeyUp(wParam);
                return 0;

            case WM_KILLFOCUS:
                releaseComputerKeys();
                return 0;

            case WM_TIMER:
                if (audioOutputFailed()) {
                    setAudioFailureStatus();
                } else if (automaticDiagnosticWaitingForLoopback &&
                           (wasapiLoopback.ready() || wasapiLoopback.finished())) {
                    automaticDiagnosticWaitingForLoopback = false;
                    automaticDiagnosticBlockIndex = 0;
                    automaticDiagnosticCapturedFrames.store(0, std::memory_order_relaxed);
                    automaticDiagnosticFinished.store(false, std::memory_order_relaxed);
                    automaticDiagnosticActive.store(true, std::memory_order_release);
                    setStatus(wasapiLoopback.ready()
                        ? L"Automatic diagnosis running: endpoint loopback active"
                        : L"Endpoint loopback unavailable; capturing pre-output PCM only");
                } else if (automaticDiagnosticFinished.load(std::memory_order_acquire) &&
                           wasapiLoopback.finished()) {
                    automaticDiagnosticFinished.store(false, std::memory_order_release);
                    const bool saved = writeAutomaticDiagnosticFiles();
                    automaticDiagnosticLockout.store(false, std::memory_order_release);
                    setDiagnosticControlsEnabled(true);
                    if (diagnosticButton != nullptr)
                        EnableWindow(diagnosticButton, TRUE);
                    setStatus(saved && automaticDiagnosticLoopbackSaved
                        ? L"Automatic diagnosis saved: pre-output and endpoint loopback WAV"
                        : saved
                            ? L"Pre-output diagnosis saved; endpoint loopback unavailable"
                            : L"Automatic diagnosis file save failed");
                } else if (audioPrimed.exchange(false)) {
                    setAudioReadyStatus();
                }
                return 0;

            case WM_SIZE:
                layoutControls();
                return 0;

            case WM_DESTROY:
                KillTimer(hwnd, 1);
                releaseAllNotes();
                stopMidi();
                stopAudio();
                PostQuitMessage(0);
                return 0;

            default:
                return DefWindowProcW(hwnd, message, wParam, lParam);
        }
    }

    enum class UiPage : int { Play = 0, Audio = 1, Diagnostics = 2 };

    void initializeUi() {
        INITCOMMONCONTROLSEX controls {};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_BAR_CLASSES;
        InitCommonControlsEx(&controls);

        uiBackgroundBrush = CreateSolidBrush(RGB(12, 17, 26));
        uiControlBrush = CreateSolidBrush(RGB(28, 39, 54));
        uiCardBrush = CreateSolidBrush(RGB(19, 28, 41));
        uiRaisedBrush = CreateSolidBrush(RGB(25, 37, 52));
        uiKeyWhiteBrush = CreateSolidBrush(RGB(230, 237, 246));
        uiKeyBlackBrush = CreateSolidBrush(RGB(24, 32, 44));
        uiKeyActiveBrush = CreateSolidBrush(RGB(75, 211, 190));
        uiKeyBorderPen = CreatePen(PS_SOLID, 1, RGB(115, 134, 157));
        uiLiveBrush = CreateSolidBrush(RGB(75, 211, 153));
        uiIdleBrush = CreateSolidBrush(RGB(226, 165, 96));
        uiBorderPen = CreatePen(PS_SOLID, 1, RGB(47, 63, 82));
        uiAccentPen = CreatePen(PS_SOLID, 2, RGB(75, 211, 190));
        uiFont = CreateFontW(-15, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        uiTitleFont = CreateFontW(-27, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        uiSmallFont = CreateFontW(-11, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HFONT font = uiFont != nullptr
            ? uiFont : reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

        auto makeChild = [&](DWORD exStyle, const wchar_t* className,
                             const wchar_t* text, DWORD style,
                             int x, int y, int width, int height, int id) {
            HWND child = CreateWindowExW(exStyle, className, text,
                WS_CHILD | WS_VISIBLE | style, x, y, width, height,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)),
                nullptr);
            if (child != nullptr)
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            return child;
        };

        // Audio routing lives on its own page so device names never compete
        // with the note keyboard or the tone controls for horizontal space.
        audioOutputLabel = makeChild(0, L"STATIC", L"DRIVER", SS_LEFT,
            40, 20, 100, 22, 2103);
        audioBackendCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            40, 16, 220, 240, kAudioBackendComboId);
        SendMessageW(audioBackendCombo, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"Windows (WinMM)"));
        SendMessageW(audioBackendCombo, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"WASAPI Shared"));
        SendMessageW(audioBackendCombo, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"WASAPI Exclusive"));
        SendMessageW(audioBackendCombo, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(L"ASIO (SDK/license pending)"));
        SendMessageW(audioBackendCombo, CB_SETCURSEL, audioBackend, 0);

        audioDeviceLabel = makeChild(0, L"STATIC", L"OUTPUT DEVICE", SS_LEFT,
            300, 20, 160, 22, kAudioDeviceLabelId);
        audioDeviceCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            300, 16, 420, 240, kAudioDeviceComboId);
        audioBufferLabel = makeChild(0, L"STATIC", L"BUFFER SIZE", SS_LEFT,
            40, 250, 120, 22, 2109);
        audioBufferCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            40, 246, 160, 220, kAudioBufferComboId);
        audioApplyButton = makeChild(0, L"BUTTON", L"APPLY",
            BS_OWNERDRAW | WS_TABSTOP, 220, 246, 104, 32, kAudioApplyButtonId);
        audioRefreshButton = makeChild(0, L"BUTTON", L"REFRESH",
            BS_OWNERDRAW | WS_TABSTOP, 340, 246, 104, 32, kAudioRefreshButtonId);

        statusLabel = makeChild(0, L"STATIC", L"Opening Windows audio output...",
            SS_LEFT, 40, 332, 680, 40, 2114);

        midiCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP,
            530, 188, 218, 220, 2101);
        midiStatusLabel = makeChild(0, L"STATIC", L"On-screen keyboard ready",
            SS_LEFT, 530, 216, 218, 32, kMidiStatusLabelId);

        for (size_t i = 0; i < sliderData.size(); ++i) {
            Slider& slider = sliderData[i];
            slider.valueLabel = makeChild(0, L"STATIC", L"",
                SS_RIGHT, 430, 0, 52, 18, slider.controlId + 100);
            slider.titleLabel = makeChild(0, L"STATIC", slider.title, SS_LEFT,
                40, 0, 330, 18, slider.controlId + 200);
            slider.track = makeChild(0, TRACKBAR_CLASSW, L"",
                TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
                40, 0, 440, 26, slider.controlId);
            SendMessageW(slider.track, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(slider.track, TBM_SETPOS, TRUE, slider.defaultValue);
            SendMessageW(slider.track, TBM_SETLINESIZE, 0, 1);
            SendMessageW(slider.track, TBM_SETPAGESIZE, 0, 10);
            updateSliderLabel(slider);
            commands.push({kSetParameter, 0, slider.parameterId, 0,
                           slider.defaultValue / 100.0f});
        }

        sustainLabel = makeChild(0, L"STATIC", L"SUSTAIN DEPTH", SS_LEFT,
            530, 252, 150, 18, 2204);
        sustainValueLabel = makeChild(0, L"STATIC", L"0%",
            SS_RIGHT, 700, 252, 48, 18, 2205);
        sustainTrack = makeChild(0, TRACKBAR_CLASSW, L"",
            TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
            530, 270, 218, 28, 2201);
        SendMessageW(sustainTrack, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(sustainTrack, TBM_SETPOS, TRUE, 0);
        SendMessageW(sustainTrack, TBM_SETLINESIZE, 0, 1);
        SendMessageW(sustainTrack, TBM_SETPAGESIZE, 0, 10);
        softCheck = makeChild(0, L"BUTTON", L"Soft pedal",
            BS_AUTOCHECKBOX | WS_TABSTOP, 530, 304, 218, 28, 2202);
        diagnosticButton = makeChild(0, L"BUTTON", L"RUN AUTOMATIC DIAGNOSIS",
            BS_OWNERDRAW | WS_TABSTOP, 40, 236, 300, 42,
            kAutomaticDiagnosticButtonId);
        fxWindowButton = makeChild(0, L"BUTTON", L"FXSOUND DSP",
            BS_OWNERDRAW | WS_TABSTOP, 396, 72, 132, 36, kFxWindowButtonId);

        layoutControls();
        SetFocus(hwnd);
    }

    void showControl(HWND control, bool visible) const {
        if (control != nullptr)
            ShowWindow(control, visible ? SW_SHOW : SW_HIDE);
    }

    void layoutControls() {
        if (hwnd == nullptr)
            return;
        RECT client {};
        GetClientRect(hwnd, &client);
        const int width = client.right - client.left;
        const int height = client.bottom - client.top;
        if (width <= 0 || height <= 0)
            return;

        const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
        const int margin = 20;
        const int right = width - margin;
        const int gap = 16;
        const int leftPanelWidth = std::max(360, (width - 2 * margin - gap) * 63 / 100);
        const int leftPanelRight = margin + leftPanelWidth;
        const int rightPanelLeft = leftPanelRight + gap;
        const int rightPanelWidth = std::max(210, right - rightPanelLeft);
        const int contentTop = 126;
        const int contentBottom = height - 154;

        const bool playPage = currentPage == UiPage::Play;
        const bool audioPage = currentPage == UiPage::Audio;
        const bool diagnosticsPage = currentPage == UiPage::Diagnostics;

        auto place = [&](HWND control, int x, int y, int w, int h, bool visible) {
            if (control == nullptr)
                return;
            SetWindowPos(control, nullptr, x, y, w, h, flags);
            showControl(control, visible);
        };

        // Play page: five tone controls and pedal/MIDI access fit without
        // scrolling at the fixed window size.
        place(midiCombo, rightPanelLeft + 18, 197, rightPanelWidth - 36, 25, playPage);
        place(midiStatusLabel, rightPanelLeft + 18, 224, rightPanelWidth - 36, 26, playPage);
        place(sustainLabel, rightPanelLeft + 18, 254, rightPanelWidth - 84, 18, playPage);
        place(sustainValueLabel, right - 64, 254, 46, 18, playPage);
        place(sustainTrack, rightPanelLeft + 16, 274, rightPanelWidth - 32, 27, playPage);
        place(softCheck, rightPanelLeft + 16, 306, rightPanelWidth - 32, 26, playPage);

        const int sliderLeft = margin + 18;
        const int sliderWidth = leftPanelWidth - 36;
        for (size_t i = 0; i < sliderData.size(); ++i) {
            Slider& slider = sliderData[i];
            const int y = contentTop + 84 + static_cast<int>(i) * 36;
            place(slider.titleLabel, sliderLeft, y, sliderWidth - 56, 18, playPage);
            place(slider.valueLabel, sliderLeft + sliderWidth - 52, y, 52, 18, playPage);
            place(slider.track, sliderLeft, y + 17, sliderWidth, 22, playPage);
        }

        // Audio page: controls are deliberately grouped into two clean rows.
        place(audioOutputLabel, margin + 18, contentTop + 86, 220, 18, audioPage);
        place(audioBackendCombo, margin + 18, contentTop + 108, 235, 27, audioPage);
        place(audioDeviceLabel, margin + 280, contentTop + 86,
              std::max(150, right - (margin + 280)), 18, audioPage);
        place(audioDeviceCombo, margin + 280, contentTop + 108,
              std::max(150, right - (margin + 280)), 27, audioPage);
        place(audioBufferLabel, margin + 18, contentTop + 154, 160, 18, audioPage);
        place(audioBufferCombo, margin + 18, contentTop + 176, 160, 27, audioPage);
        place(audioApplyButton, margin + 198, contentTop + 174, 100, 32, audioPage);
        place(audioRefreshButton, margin + 312, contentTop + 174, 100, 32, audioPage);

        const int statusY = diagnosticsPage ? contentTop + 218
            : audioPage ? contentTop + 232 : contentBottom - 48;
        const int statusX = diagnosticsPage ? margin + 18
            : audioPage ? margin + 18 : rightPanelLeft + 18;
        const int statusWidth = diagnosticsPage || audioPage
            ? width - 2 * margin - 36 : rightPanelWidth - 36;
        place(statusLabel, statusX, statusY, std::max(140, statusWidth), 42,
              true);

        place(diagnosticButton, margin + 18, contentTop + 138, 300, 42,
              diagnosticsPage);
        place(fxWindowButton, 396, 72, 132, 36, true);

        // Every child control is positioned from the actual client rectangle;
        // the fixed 800 x 600 surface remains safe if Windows DPI metrics vary.
        rebuildKeyboardGeometry(client);
    }

    bool handleNavigationClick(int x, int y) {
        if (y < 72 || y > 112 || x < 20 || x > 380)
            return false;
        UiPage next = currentPage;
        if (x < 124)
            next = UiPage::Play;
        else if (x < 238)
            next = UiPage::Audio;
        else if (x < 380)
            next = UiPage::Diagnostics;
        else
            return false;
        if (next != currentPage) {
            currentPage = next;
            layoutControls();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }

    void setStatus(const wchar_t* text) {
        if (statusLabel != nullptr)
            SetWindowTextW(statusLabel, text);
    }

    void setMidiStatus(const wchar_t* text) {
        if (midiStatusLabel != nullptr)
            SetWindowTextW(midiStatusLabel, text);
    }

    void setAudioFailureStatus() {
        if (audioBackend == kAudioBackendAsio) {
            setStatus(L"Standalone ASIO is not enabled in this build; select another output driver");
        } else if (audioBackend == kAudioBackendWinMM) {
            wchar_t text[192] {};
            swprintf_s(text, L"WinMM output stopped (MMRESULT %u). Choose another device or driver.",
                       static_cast<unsigned>(audioError.load(std::memory_order_acquire)));
            setStatus(text);
        } else {
            wchar_t text[224] {};
            swprintf_s(text, L"WASAPI output stopped (HRESULT 0x%08lX). Try Shared mode or another endpoint.",
                       static_cast<unsigned long>(wasapiError.load(std::memory_order_acquire)));
            setStatus(text);
        }
    }

    void setAudioReadyStatus() {
        wchar_t text[448] {};
        const double periodMs = 1000.0 * double(audioFramesPerBuffer) / kAudioRate;
        const wchar_t* driver = audioBackend == kAudioBackendWinMM
            ? L"WinMM" : audioBackend == kAudioBackendWasapiShared
                ? L"WASAPI Shared" : audioBackend == kAudioBackendWasapiExclusive
                    ? L"WASAPI Exclusive" : L"ASIO";
        if (audioBackend == kAudioBackendWasapiShared ||
            audioBackend == kAudioBackendWasapiExclusive) {
            const UINT32 endpointFrames =
                wasapiActualBufferFrames.load(std::memory_order_acquire);
            const double endpointMs = 1000.0 * double(endpointFrames) / kAudioRate;
            const UINT16 bits = wasapiFormatBits.load(std::memory_order_acquire);
            const bool floating = wasapiFormatFloat.load(std::memory_order_acquire);
            swprintf_s(text,
                L"READY  |  %ls  |  %ls  |  48 kHz stereo %u-bit %ls  |  endpoint %u frames / %.2f ms  |  render chunk %d",
                driver, audioDeviceName.c_str(), bits, floating ? L"float" : L"PCM",
                endpointFrames, endpointMs, audioFramesPerBuffer);
        } else {
            swprintf_s(text, L"READY  |  %ls  |  %ls  |  48 kHz stereo  |  %d frames  |  %.2f ms",
                       driver, audioDeviceName.c_str(), audioFramesPerBuffer, periodMs);
        }
        setStatus(text);
    }

    void drawOwnerButton(const DRAWITEMSTRUCT& item) {
        const bool disabled = (item.itemState & ODS_DISABLED) != 0;
        const bool pressed = (item.itemState & ODS_SELECTED) != 0;
        const UINT id = static_cast<UINT>(item.CtlID);
        const COLORREF fill = disabled ? RGB(48, 57, 70)
            : pressed ? RGB(33, 117, 115)
            : id == kAutomaticDiagnosticButtonId ? RGB(36, 142, 132)
            : id == kAudioApplyButtonId ? RGB(55, 126, 190)
            : id == kFxWindowButtonId ? RGB(37, 115, 127)
            : RGB(43, 59, 78);
        HBRUSH brush = CreateSolidBrush(fill);
        HPEN pen = CreatePen(PS_SOLID, 1, fill);
        HGDIOBJ oldBrush = SelectObject(item.hDC, brush);
        HGDIOBJ oldPen = SelectObject(item.hDC, pen);
        RoundRect(item.hDC, item.rcItem.left, item.rcItem.top,
                  item.rcItem.right, item.rcItem.bottom, 10, 10);
        SelectObject(item.hDC, oldBrush);
        SelectObject(item.hDC, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);

        wchar_t caption[128] {};
        GetWindowTextW(item.hwndItem, caption, static_cast<int>(std::size(caption)));
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, disabled ? RGB(137, 150, 165) : RGB(245, 250, 255));
        HGDIOBJ oldFont = nullptr;
        if (uiFont != nullptr)
            oldFont = SelectObject(item.hDC, uiFont);
        RECT textRect = item.rcItem;
        DrawTextW(item.hDC, caption, -1, &textRect,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (oldFont != nullptr)
            SelectObject(item.hDC, oldFont);
        if ((item.itemState & ODS_FOCUS) != 0) {
            InflateRect(&textRect, -5, -5);
            DrawFocusRect(item.hDC, &textRect);
        }
    }

    void updateSliderLabel(Slider& slider) {
        wchar_t value[24] {};
        swprintf_s(value, L"%d%%", static_cast<int>(SendMessageW(slider.track, TBM_GETPOS, 0, 0)));
        SetWindowTextW(slider.valueLabel, value);
    }

    void updateSustainLabel() {
        if (sustainTrack == nullptr || sustainValueLabel == nullptr)
            return;
        wchar_t value[24] {};
        const int depth = static_cast<int>(SendMessageW(sustainTrack, TBM_GETPOS, 0, 0));
        swprintf_s(value, L"%d%%", depth);
        SetWindowTextW(sustainValueLabel, value);
    }

    void openFxWindow() {
        if (fxWindow == nullptr || !IsWindow(fxWindow)) {
            fxWindow = CreateWindowExW(
                0, kFxWindowClass, kFxWindowTitle,
                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                CW_USEDEFAULT, CW_USEDEFAULT, 560, 500,
                hwnd, nullptr,
                reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)),
                this);
        }
        if (fxWindow != nullptr) {
            ShowWindow(fxWindow, SW_SHOWNORMAL);
            SetForegroundWindow(fxWindow);
            updateFxWindowStatus();
            InvalidateRect(fxWindow, nullptr, TRUE);
        }
    }

    HWND makeFxChild(const wchar_t* className, const wchar_t* caption,
                     DWORD style, int x, int y, int width, int height, int id) {
        HWND child = CreateWindowExW(0, className, caption,
            WS_CHILD | WS_VISIBLE | style, x, y, width, height,
            fxWindow, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(fxWindow, GWLP_HINSTANCE)),
            nullptr);
        if (child != nullptr) {
            HFONT font = uiFont != nullptr
                ? uiFont : reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        return child;
    }

    void createFxWindowControls() {
        fxPowerCheck = makeFxChild(L"BUTTON", L"FxSound enhancement enabled",
            BS_AUTOCHECKBOX | WS_TABSTOP, 30, 54, 250, 26, kFxPowerCheckId);
        SendMessageW(fxPowerCheck, BM_SETCHECK,
            fxEnabled.load(std::memory_order_acquire) ? BST_CHECKED : BST_UNCHECKED, 0);

        fxResetButton = makeFxChild(L"BUTTON", L"RESET",
            BS_OWNERDRAW | WS_TABSTOP, 410, 50, 110, 32, kFxResetButtonId);
        fxWindowStatusLabel = makeFxChild(L"STATIC", L"",
            SS_LEFT, 30, 84, 490, 24, 2230);

        for (size_t i = 0; i < kFxEffectNames.size(); ++i) {
            const int y = 116 + static_cast<int>(i) * 62;
            fxEffectTitleLabels[i] = makeFxChild(L"STATIC", kFxEffectNames[i],
                SS_LEFT, 32, y, 360, 18, 2231 + static_cast<int>(i) * 3);
            fxEffectValueLabels[i] = makeFxChild(L"STATIC", L"",
                SS_RIGHT, 460, y, 58, 18, 2232 + static_cast<int>(i) * 3);
            fxEffectTracks[i] = makeFxChild(L"TRACKBAR_CLASS", L"",
                TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
                30, y + 20, 490, 28,
                kFxEffectSliderBaseId + static_cast<int>(i));
            SendMessageW(fxEffectTracks[i], TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(fxEffectTracks[i], TBM_SETPOS, TRUE,
                fxEffectValues[i].load(std::memory_order_relaxed));
            SendMessageW(fxEffectTracks[i], TBM_SETLINESIZE, 0, 1);
            SendMessageW(fxEffectTracks[i], TBM_SETPAGESIZE, 0, 10);
            updateFxValueLabel(i);
        }
        updateFxWindowStatus();
    }

    void updateFxWindowStatus() {
        if (fxWindowStatusLabel == nullptr)
            return;
#if defined(FMVST_HAS_FXSOUND_DSP) && FMVST_HAS_FXSOUND_DSP
        const wchar_t* status = fxSoundReady.load(std::memory_order_acquire)
            ? (fxRuntimeFailed.load(std::memory_order_acquire)
                ? L"FxSound DSP error; output has returned to dry bypass."
                : L"FxSound DfxDsp is processing stereo output before WinMM/WASAPI.")
            : L"FxSound DSP could not initialize; piano output remains available dry.";
#else
        const wchar_t* status =
            L"FxSound DSP integration is disabled in this build configuration.";
#endif
        SetWindowTextW(fxWindowStatusLabel, status);
    }

    void updateFxValueLabel(size_t index) {
        if (index >= fxEffectValues.size() || fxEffectValueLabels[index] == nullptr)
            return;
        wchar_t value[24] {};
        const int amount = fxEffectValues[index].load(std::memory_order_relaxed);
        swprintf_s(value, L"%d%%", amount);
        SetWindowTextW(fxEffectValueLabels[index], value);
    }

    void handleFxSlider(HWND track) {
        for (size_t i = 0; i < fxEffectTracks.size(); ++i) {
            if (fxEffectTracks[i] != track)
                continue;
            const int value = std::clamp(
                static_cast<int>(SendMessageW(track, TBM_GETPOS, 0, 0)), 0, 100);
            fxEffectValues[i].store(value, std::memory_order_release);
            updateFxValueLabel(i);
            break;
        }
    }

    void resetFxControls() {
        for (size_t i = 0; i < fxEffectValues.size(); ++i) {
            fxEffectValues[i].store(kFxEffectDefaults[i], std::memory_order_release);
            if (fxEffectTracks[i] != nullptr)
                SendMessageW(fxEffectTracks[i], TBM_SETPOS, TRUE, kFxEffectDefaults[i]);
            updateFxValueLabel(i);
        }
        fxEnabled.store(true, std::memory_order_release);
        if (fxPowerCheck != nullptr)
            SendMessageW(fxPowerCheck, BM_SETCHECK, BST_CHECKED, 0);
    }

    LRESULT handleFxWindowMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                createFxWindowControls();
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_CTLCOLORSTATIC: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(215, 222, 232));
                return reinterpret_cast<LRESULT>(uiBackgroundBrush);
            }
            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORLISTBOX: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkColor(dc, RGB(36, 43, 53));
                SetTextColor(dc, RGB(239, 243, 248));
                return reinterpret_cast<LRESULT>(uiControlBrush);
            }
            case WM_CTLCOLORBTN: {
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(230, 236, 244));
                return reinterpret_cast<LRESULT>(uiBackgroundBrush);
            }
            case WM_DRAWITEM: {
                auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
                if (item != nullptr && item->CtlType == ODT_BUTTON) {
                    drawOwnerButton(*item);
                    return TRUE;
                }
                return DefWindowProcW(fxWindow, message, wParam, lParam);
            }
            case WM_HSCROLL:
                handleFxSlider(reinterpret_cast<HWND>(lParam));
                return 0;
            case WM_COMMAND:
                if (LOWORD(wParam) == kFxPowerCheckId && HIWORD(wParam) == BN_CLICKED) {
                    fxEnabled.store(
                        SendMessageW(fxPowerCheck, BM_GETCHECK, 0, 0) == BST_CHECKED,
                        std::memory_order_release);
                } else if (LOWORD(wParam) == kFxResetButtonId &&
                           HIWORD(wParam) == BN_CLICKED) {
                    resetFxControls();
                }
                return 0;
            case WM_PAINT: {
                PAINTSTRUCT paintState {};
                HDC dc = BeginPaint(fxWindow, &paintState);
                RECT client {};
                GetClientRect(fxWindow, &client);
                if (uiBackgroundBrush != nullptr)
                    FillRect(dc, &client, uiBackgroundBrush);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(240, 246, 252));
                HGDIOBJ oldFont = uiTitleFont != nullptr
                    ? SelectObject(dc, uiTitleFont) : nullptr;
                RECT titleRect {30, 12, client.right - 30, 48};
                DrawTextW(dc, L"F X S O U N D   /   AUDIO ENHANCER", -1,
                    &titleRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                if (oldFont != nullptr)
                    SelectObject(dc, oldFont);
                HGDIOBJ oldSmallFont = uiSmallFont != nullptr
                    ? SelectObject(dc, uiSmallFont) : nullptr;
                SetTextColor(dc, RGB(133, 151, 174));
                RECT hintRect {30, 452, client.right - 30, 474};
                DrawTextW(dc, L"Live output processing  |  Separate window  |  Dry bypass available",
                    -1, &hintRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                if (oldSmallFont != nullptr)
                    SelectObject(dc, oldSmallFont);
                EndPaint(fxWindow, &paintState);
                return 0;
            }
            case WM_CLOSE:
                ShowWindow(fxWindow, SW_HIDE);
                return 0;
            case WM_DESTROY:
                fxWindow = nullptr;
                fxPowerCheck = nullptr;
                fxResetButton = nullptr;
                fxWindowStatusLabel = nullptr;
                fxEffectTracks.fill(nullptr);
                fxEffectTitleLabels.fill(nullptr);
                fxEffectValueLabels.fill(nullptr);
                return 0;
            default:
                return DefWindowProcW(fxWindow, message, wParam, lParam);
        }
    }

    void setSustainDepth(int depth) {
        const int value = std::clamp(depth, 0, 100);
        if (sustainTrack != nullptr)
            SendMessageW(sustainTrack, TBM_SETPOS, TRUE, value);
        updateSustainLabel();
        commands.push({kControlChange, 0, 64,
                       static_cast<int>(std::lround(value * 127.0 / 100.0)), 0.0f});
    }

    void handleSlider(HWND track) {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;
        if (track == sustainTrack) {
            updateSustainLabel();
            const int value = static_cast<int>(SendMessageW(track, TBM_GETPOS, 0, 0));
            commands.push({kControlChange, 0, 64,
                           static_cast<int>(std::lround(value * 127.0 / 100.0)), 0.0f});
            return;
        }
        for (auto& slider : sliderData) {
            if (slider.track != track)
                continue;
            const int value = static_cast<int>(SendMessageW(track, TBM_GETPOS, 0, 0));
            updateSliderLabel(slider);
            commands.push({kSetParameter, 0, slider.parameterId, 0, value / 100.0f});
            break;
        }
    }

    void handleCommand(int id, int notification) {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire) &&
            id != kAutomaticDiagnosticButtonId)
            return;
        if (id == kAudioBackendComboId && notification == CBN_SELCHANGE) {
            const LRESULT selected = SendMessageW(audioBackendCombo, CB_GETCURSEL, 0, 0);
            if (selected >= kAudioBackendWinMM && selected <= kAudioBackendAsio) {
                selectedAudioBackend = static_cast<AudioBackend>(selected);
                refreshAudioDevices();
            }
            setStatus(selectedAudioBackend == kAudioBackendAsio
                ? L"ASIO requires the separately licensed Steinberg ASIO SDK; this build does not enable it"
                : L"Audio driver changed  |  Select an endpoint and press APPLY");
        } else if ((id == kAudioDeviceComboId || id == kAudioBufferComboId) &&
            notification == CBN_SELCHANGE) {
            if (id == kAudioBufferComboId &&
                selectedAudioBackend == kAudioBackendWasapiShared)
                setStatus(L"WASAPI Shared render chunk changed  |  Windows controls the endpoint buffer period  |  Press APPLY");
            else
                setStatus(L"Audio selection changed  |  Press APPLY to restart the output safely");
        } else if (id == kAudioApplyButtonId && notification == BN_CLICKED) {
            applyAudioSettings();
        } else if (id == kAudioRefreshButtonId && notification == BN_CLICKED) {
            refreshAudioDevices();
        } else if (id == kFxWindowButtonId && notification == BN_CLICKED) {
            openFxWindow();
        } else if (id == 2101 && notification == CBN_SELCHANGE) {
            changeMidiDevice();
        } else if (id == 2202 && notification == BN_CLICKED) {
            const bool down = SendMessageW(softCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            commands.push({kControlChange, 0, 67, down ? 127 : 0, 0.0f});
        } else if (id == kAutomaticDiagnosticButtonId && notification == BN_CLICKED) {
            startAutomaticDiagnostic();
        }
    }

    std::filesystem::path audioSettingsPath() const {
        wchar_t localAppData[32768] {};
        const DWORD length = GetEnvironmentVariableW(
            L"LOCALAPPDATA", localAppData, static_cast<DWORD>(std::size(localAppData)));
        if (length > 0 && length < std::size(localAppData))
            return std::filesystem::path(localAppData) / L"Fmvst Piano" / L"audio-settings.ini";
        return executableDirectory() / L"FmvstPiano.ini";
    }

    void loadAudioSettings() {
        const auto settingsPath = audioSettingsPath();
        wchar_t savedName[256] {};
        GetPrivateProfileStringW(L"Audio", L"DeviceName", L"Default Windows output",
                                 savedName, static_cast<DWORD>(std::size(savedName)),
                                 settingsPath.c_str());
        audioDeviceName = savedName;
        audioDeviceId = static_cast<UINT>(
            GetPrivateProfileIntW(L"Audio", L"DeviceId", -1, settingsPath.c_str()));
        const int savedBackend = static_cast<int>(
            GetPrivateProfileIntW(L"Audio", L"Backend", kAudioBackendWinMM,
                                  settingsPath.c_str()));
        audioBackend = savedBackend >= kAudioBackendWinMM && savedBackend <= kAudioBackendAsio
            ? static_cast<AudioBackend>(savedBackend) : kAudioBackendWinMM;
        selectedAudioBackend = audioBackend;
        SendMessageW(audioBackendCombo, CB_SETCURSEL, audioBackend, 0);
        wchar_t savedEndpoint[512] {};
        GetPrivateProfileStringW(L"Audio", L"EndpointId", L"", savedEndpoint,
                                 static_cast<DWORD>(std::size(savedEndpoint)), settingsPath.c_str());
        audioEndpointId = savedEndpoint;
        const int savedFrames = static_cast<int>(
            GetPrivateProfileIntW(L"Audio", L"BufferFrames", kAudioFrames,
                                  settingsPath.c_str()));
        audioFramesPerBuffer =
            std::find(kAudioBufferOptions.begin(), kAudioBufferOptions.end(), savedFrames)
                != kAudioBufferOptions.end() ? savedFrames : kAudioFrames;
    }

    void saveAudioSettings() const {
        const auto settingsPath = audioSettingsPath();
        std::error_code error;
        std::filesystem::create_directories(settingsPath.parent_path(), error);
        if (error)
            return;
        const std::wstring deviceId = audioDeviceId == WAVE_MAPPER
            ? L"-1" : std::to_wstring(audioDeviceId);
        const std::wstring frames = std::to_wstring(audioFramesPerBuffer);
        const std::wstring backend = std::to_wstring(static_cast<int>(audioBackend));
        WritePrivateProfileStringW(L"Audio", L"Backend", backend.c_str(),
                                   settingsPath.c_str());
        WritePrivateProfileStringW(L"Audio", L"EndpointId", audioEndpointId.c_str(),
                                   settingsPath.c_str());
        WritePrivateProfileStringW(L"Audio", L"DeviceName", audioDeviceName.c_str(),
                                   settingsPath.c_str());
        WritePrivateProfileStringW(L"Audio", L"DeviceId", deviceId.c_str(),
                                   settingsPath.c_str());
        WritePrivateProfileStringW(L"Audio", L"BufferFrames", frames.c_str(),
                                   settingsPath.c_str());
    }

    void refreshAudioDevices() {
        if (audioDeviceCombo == nullptr)
            return;
        if (audioBufferLabel != nullptr) {
            SetWindowTextW(audioBufferLabel,
                selectedAudioBackend == kAudioBackendWasapiShared ? L"CHUNK" : L"BUFFER");
        }

        SendMessageW(audioDeviceCombo, CB_RESETCONTENT, 0, 0);
        audioDeviceIds.clear();
        audioDeviceNames.clear();
        audioEndpointIds.clear();

        const auto addDevice = [this](const wchar_t* name, UINT deviceId) {
            const LRESULT item = SendMessageW(audioDeviceCombo, CB_ADDSTRING, 0,
                                               reinterpret_cast<LPARAM>(name));
            if (item == CB_ERR || item == CB_ERRSPACE)
                return;
            SendMessageW(audioDeviceCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                         static_cast<LPARAM>(static_cast<UINT_PTR>(deviceId)));
            audioDeviceIds.push_back(deviceId);
            audioDeviceNames.emplace_back(name);
        };

        if (selectedAudioBackend == kAudioBackendWinMM) {
            addDevice(L"Default Windows output", WAVE_MAPPER);
            const UINT count = waveOutGetNumDevs();
            for (UINT i = 0; i < count; ++i) {
                WAVEOUTCAPSW caps {};
                if (waveOutGetDevCapsW(static_cast<UINT_PTR>(i), &caps, sizeof(caps))
                    != MMSYSERR_NOERROR)
                    continue;
                addDevice(caps.szPname, i);
            }
        } else if (selectedAudioBackend == kAudioBackendWasapiShared ||
                   selectedAudioBackend == kAudioBackendWasapiExclusive) {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            const bool uninitializeCom = SUCCEEDED(com);
            if (FAILED(com) && com != RPC_E_CHANGED_MODE) {
                setStatus(L"WASAPI endpoint enumeration could not initialize COM");
                return;
            }

            win::WasapiComPtr<IMMDeviceEnumerator> enumerator;
            win::WasapiComPtr<IMMDeviceCollection> collection;
            HRESULT result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                reinterpret_cast<void**>(enumerator.put()));
            if (SUCCEEDED(result))
                result = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE,
                                                          collection.put());
            if (SUCCEEDED(result)) {
                const auto addEndpoint = [this](const std::wstring& name,
                                                 const std::wstring& endpointId) {
                    const LRESULT item = SendMessageW(audioDeviceCombo, CB_ADDSTRING, 0,
                        reinterpret_cast<LPARAM>(name.c_str()));
                    if (item == CB_ERR || item == CB_ERRSPACE)
                        return;
                    const size_t index = audioEndpointIds.size();
                    SendMessageW(audioDeviceCombo, CB_SETITEMDATA,
                        static_cast<WPARAM>(item), static_cast<LPARAM>(index));
                    audioEndpointIds.push_back(endpointId);
                    audioDeviceNames.push_back(name);
                };
                addEndpoint(L"Default Windows endpoint", L"");
                UINT count = 0;
                result = collection->GetCount(&count);
                for (UINT i = 0; SUCCEEDED(result) && i < count; ++i) {
                    win::WasapiComPtr<IMMDevice> device;
                    win::WasapiComPtr<IPropertyStore> properties;
                    result = collection->Item(i, device.put());
                    if (FAILED(result))
                        break;
                    LPWSTR rawId = nullptr;
                    result = device->GetId(&rawId);
                    if (FAILED(result))
                        break;
                    const std::wstring endpointId = rawId != nullptr ? rawId : L"";
                    CoTaskMemFree(rawId);
                    std::wstring friendlyName = endpointId;
                    result = device->OpenPropertyStore(STGM_READ, properties.put());
                    if (SUCCEEDED(result)) {
                        PROPVARIANT value;
                        PropVariantInit(&value);
                        const HRESULT propertyResult = properties->GetValue(
                            PKEY_Device_FriendlyName, &value);
                        if (SUCCEEDED(propertyResult) && value.vt == VT_LPWSTR &&
                            value.pwszVal != nullptr)
                            friendlyName = value.pwszVal;
                        PropVariantClear(&value);
                        if (FAILED(propertyResult))
                            result = propertyResult;
                    }
                    if (SUCCEEDED(result))
                        addEndpoint(friendlyName, endpointId);
                }
            }
            if (uninitializeCom)
                CoUninitialize();
            if (FAILED(result)) {
                wchar_t errorText[160] {};
                swprintf_s(errorText, L"WASAPI endpoint enumeration failed (0x%08lX)",
                           static_cast<unsigned long>(result));
                setStatus(errorText);
            }
        } else {
            setStatus(L"ASIO is not enabled in this build; a licensed SDK integration is required");
        }

        LRESULT selection = CB_ERR;
        if (selectedAudioBackend == kAudioBackendWinMM) {
            for (size_t i = 0; i < audioDeviceNames.size(); ++i) {
                if (CompareStringOrdinal(audioDeviceNames[i].c_str(), -1,
                                         audioDeviceName.c_str(), -1, TRUE) == CSTR_EQUAL) {
                    selection = static_cast<LRESULT>(i);
                    break;
                }
            }
            if (selection == CB_ERR && audioDeviceName == L"Default Windows output")
                selection = 0;
            if (selection == CB_ERR)
                selection = 0;
            if (!audioRunning.load(std::memory_order_acquire) &&
                !audioDeviceIds.empty()) {
                audioDeviceId = audioDeviceIds[static_cast<size_t>(selection)];
                audioDeviceName = audioDeviceNames[static_cast<size_t>(selection)];
            }
        } else if (selectedAudioBackend == kAudioBackendWasapiShared ||
                   selectedAudioBackend == kAudioBackendWasapiExclusive) {
            for (size_t i = 0; i < audioEndpointIds.size(); ++i) {
                if (audioEndpointIds[i] == audioEndpointId) {
                    selection = static_cast<LRESULT>(i);
                    break;
                }
            }
            if (selection == CB_ERR)
                selection = 0;
            if (!audioRunning.load(std::memory_order_acquire) &&
                !audioEndpointIds.empty()) {
                audioEndpointId = audioEndpointIds[static_cast<size_t>(selection)];
                audioDeviceName = audioDeviceNames[static_cast<size_t>(selection)];
                if (selection == 0)
                    audioDeviceName = L"Default Windows endpoint";
            }
        }
        if (selection != CB_ERR)
            SendMessageW(audioDeviceCombo, CB_SETCURSEL, static_cast<WPARAM>(selection), 0);

        if (audioBufferCombo != nullptr) {
            SendMessageW(audioBufferCombo, CB_RESETCONTENT, 0, 0);
            LRESULT bufferSelection = CB_ERR;
            for (size_t i = 0; i < kAudioBufferOptions.size(); ++i) {
                const int frames = kAudioBufferOptions[i];
                wchar_t label[64] {};
                const double periodMs = 1000.0 * double(frames) / kAudioRate;
                swprintf_s(label, L"%d frames  (%.2f ms)", frames, periodMs);
                const LRESULT item = SendMessageW(audioBufferCombo, CB_ADDSTRING, 0,
                                                    reinterpret_cast<LPARAM>(label));
                if (item == CB_ERR || item == CB_ERRSPACE)
                    continue;
                SendMessageW(audioBufferCombo, CB_SETITEMDATA, static_cast<WPARAM>(item),
                             static_cast<LPARAM>(frames));
                if (frames == audioFramesPerBuffer)
                    bufferSelection = item;
            }
            if (bufferSelection == CB_ERR)
                bufferSelection = 2;
            SendMessageW(audioBufferCombo, CB_SETCURSEL,
                         static_cast<WPARAM>(bufferSelection), 0);
        }

        if (selectedAudioBackend == kAudioBackendAsio)
            setStatus(L"ASIO is not enabled in this build; install/use a licensed ASIO SDK integration");
        else
            setStatus(L"Audio device list refreshed  |  Select a device and press APPLY");
    }

    void applyAudioSettings() {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;

        const LRESULT backendSelection = SendMessageW(audioBackendCombo, CB_GETCURSEL, 0, 0);
        if (backendSelection == CB_ERR ||
            backendSelection < kAudioBackendWinMM ||
            backendSelection > kAudioBackendAsio) {
            setStatus(L"The selected audio driver is invalid");
            return;
        }
        const auto requestedBackend = static_cast<AudioBackend>(backendSelection);
        if (requestedBackend == kAudioBackendAsio) {
            setStatus(L"ASIO is not enabled in this build. The Steinberg SDK requires a separate license agreement.");
            return;
        }
        const LRESULT deviceSelection = SendMessageW(audioDeviceCombo, CB_GETCURSEL, 0, 0);
        const LRESULT bufferSelection = SendMessageW(audioBufferCombo, CB_GETCURSEL, 0, 0);
        if (deviceSelection == CB_ERR || bufferSelection == CB_ERR) {
            setStatus(L"Choose an output device and buffer size first");
            return;
        }

        const LRESULT rawFrames = SendMessageW(
            audioBufferCombo, CB_GETITEMDATA, static_cast<WPARAM>(bufferSelection), 0);
        if (rawFrames == CB_ERR) {
            setStatus(L"The selected audio setting is invalid");
            return;
        }
        const int requestedFrames = static_cast<int>(rawFrames);
        if (requestedFrames < kMinimumAudioFrames ||
            requestedFrames > kMaximumAudioFrames ||
            std::find(kAudioBufferOptions.begin(), kAudioBufferOptions.end(), requestedFrames)
                == kAudioBufferOptions.end()) {
            setStatus(L"The selected audio buffer size is unsupported");
            return;
        }

        std::wstring requestedName;
        std::wstring requestedEndpointId;
        UINT requestedWinMmId = WAVE_MAPPER;
        if (requestedBackend == kAudioBackendWinMM) {
            const LRESULT rawDevice = SendMessageW(
                audioDeviceCombo, CB_GETITEMDATA, static_cast<WPARAM>(deviceSelection), 0);
            if (rawDevice == CB_ERR) {
                setStatus(L"The selected WinMM audio device is invalid");
                return;
            }
            requestedWinMmId = static_cast<UINT>(static_cast<UINT_PTR>(rawDevice));
            const size_t index = static_cast<size_t>(deviceSelection);
            requestedName = index < audioDeviceNames.size()
                ? audioDeviceNames[index] : L"Default Windows output";
        } else {
            const size_t index = static_cast<size_t>(deviceSelection);
            if (index >= audioEndpointIds.size() || index >= audioDeviceNames.size()) {
                setStatus(L"The selected WASAPI endpoint is invalid");
                return;
            }
            requestedEndpointId = audioEndpointIds[index];
            requestedName = audioDeviceNames[index];
        }

        if (requestedBackend == audioBackend &&
            requestedWinMmId == audioDeviceId &&
            requestedEndpointId == audioEndpointId &&
            requestedName == audioDeviceName &&
            requestedFrames == audioFramesPerBuffer &&
            audioRunning.load(std::memory_order_acquire)) {
            setAudioReadyStatus();
            return;
        }

        setStatus(L"Applying audio settings  |  Releasing voices and restarting the output");
        releaseAllNotes();
        stopAudio();
        if (waveOut != nullptr || audioWorker.joinable() || wasapiWorker.joinable()) {
            setStatus(L"Audio restart cancelled  |  Windows has not released the previous output stream");
            return;
        }
        commands.clear();
        audioBackend = requestedBackend;
        selectedAudioBackend = requestedBackend;
        SendMessageW(audioBackendCombo, CB_SETCURSEL, requestedBackend, 0);
        audioDeviceId = requestedWinMmId;
        audioEndpointId = requestedEndpointId;
        audioDeviceName = requestedName;
        audioFramesPerBuffer = requestedFrames;
        renderer->prepare(kAudioRate);

        const int sustainValue = sustainTrack != nullptr
            ? static_cast<int>(SendMessageW(sustainTrack, TBM_GETPOS, 0, 0)) : 0;
        const bool softDown = softCheck != nullptr &&
            SendMessageW(softCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
        commands.push({kControlChange, 0, 64,
                       static_cast<int>(std::lround(sustainValue * 127.0 / 100.0)), 0.0f});
        commands.push({kControlChange, 0, 67, softDown ? 127 : 0, 0.0f});
        startAudio();
        if (audioRunning.load(std::memory_order_acquire))
            saveAudioSettings();
    }

    void refreshMidiDevices() {
        SendMessageW(midiCombo, CB_RESETCONTENT, 0, 0);
        midiDeviceIds.clear();
        SendMessageW(midiCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"No MIDI input"));
        midiDeviceIds.push_back(MIDI_MAPPER);

        const UINT count = midiInGetNumDevs();
        for (UINT i = 0; i < count; ++i) {
            MIDIINCAPSW caps {};
            if (midiInGetDevCapsW(static_cast<UINT_PTR>(i), &caps, sizeof(caps)) != MMSYSERR_NOERROR)
                continue;
            const LRESULT item = SendMessageW(midiCombo, CB_ADDSTRING, 0,
                                               reinterpret_cast<LPARAM>(caps.szPname));
            if (item != CB_ERR) {
                SendMessageW(midiCombo, CB_SETITEMDATA, static_cast<WPARAM>(item), i);
                midiDeviceIds.push_back(i);
            }
        }

        if (midiDeviceIds.size() > 1) {
            SendMessageW(midiCombo, CB_SETCURSEL, 1, 0);
            changeMidiDevice();
        } else {
            SendMessageW(midiCombo, CB_SETCURSEL, 0, 0);
            setMidiStatus(L"No MIDI input device found  |  On-screen and computer keyboard ready");
        }
    }

    void changeMidiDevice() {
        stopMidi();
        const LRESULT selection = SendMessageW(midiCombo, CB_GETCURSEL, 0, 0);
        if (selection <= 0) {
            setMidiStatus(L"No MIDI input selected  |  On-screen and computer keyboard ready");
            return;
        }

        const DWORD_PTR device = static_cast<DWORD_PTR>(
            SendMessageW(midiCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        const MMRESULT openResult = midiInOpen(&midiInput, static_cast<UINT>(device),
            reinterpret_cast<DWORD_PTR>(midiCallback), reinterpret_cast<DWORD_PTR>(this),
            CALLBACK_FUNCTION);
        if (openResult != MMSYSERR_NOERROR) {
            midiInput = nullptr;
            setMidiStatus(L"Could not open the selected MIDI input");
            return;
        }
        const MMRESULT startResult = midiInStart(midiInput);
        if (startResult != MMSYSERR_NOERROR) {
            midiInClose(midiInput);
            midiInput = nullptr;
            setMidiStatus(L"Could not start the selected MIDI input");
            return;
        }
        setMidiStatus(L"MIDI input connected");
    }

    void stopMidi() {
        if (midiInput != nullptr) {
            midiInStop(midiInput);
            midiInReset(midiInput);
            midiInClose(midiInput);
            midiInput = nullptr;
        }
    }

    static void CALLBACK midiCallback(HMIDIIN, UINT message, DWORD_PTR instance,
                                      DWORD_PTR parameter1, DWORD_PTR) {
        if (message != MIM_DATA)
            return;
        auto* self = reinterpret_cast<App*>(instance);
        if (self == nullptr ||
            self->automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;

        const DWORD packed = static_cast<DWORD>(parameter1);
        const int status = packed & 0xFF;
        const int data1 = (packed >> 8) & 0x7F;
        const int data2 = (packed >> 16) & 0x7F;
        const int channel = status & 0x0F;
        const int command = status & 0xF0;

        if (command == 0x90 && data2 > 0) {
            self->commands.push({kNoteOn, channel, data1, data2, 0.0f});
        } else if (command == 0x80 || (command == 0x90 && data2 == 0)) {
            self->commands.push({kNoteOff, channel, data1, 0, 0.0f});
        } else if (command == 0xB0) {
            self->commands.push({kControlChange, channel, data1, data2, 0.0f});
        }
    }

    void initializeFxSoundStage() {
#if defined(FMVST_HAS_FXSOUND_DSP) && FMVST_HAS_FXSOUND_DSP
        try {
            fxDsp = std::make_unique<DfxDsp>();
            if (fxDsp->setSignalFormat(16, 2, kAudioRate, 16) != 0) {
                fxDsp.reset();
                fxSoundReady.store(false, std::memory_order_release);
                return;
            }

            // Match FxSound's deterministic initialization sequence. The
            // upstream engine can inherit old EQ bands from the Windows registry,
            // so clear all 31 possible bands before selecting the default 10-band
            // layout. The GUI exposes the five FxSound effects, not inherited EQ.
            fxDsp->powerOn(true);
            fxDsp->eqOn(true);
            fxDsp->setFilterQ(1.0f);
            fxDsp->setMasterGain(0.0f);
            fxDsp->setBalance(0.0f);
            fxDsp->setNormalization(0.0f);
            fxDsp->setVolumeLeveling(0.0f);
            fxDsp->setNumBands(31);
            for (int band = 0; band < 31; ++band)
                fxDsp->setEqBandBoostCut(band, 0.0f);
            fxDsp->setNumBands(10);
            for (size_t i = 0; i < kFxEffectDefaults.size(); ++i) {
                fxDsp->setEffectValue(static_cast<DfxDsp::Effect>(i),
                    static_cast<float>(kFxEffectDefaults[i]) / 10.0f);
                fxAppliedValues[i] = kFxEffectDefaults[i];
            }

            // DFX lazily initializes some processing state on its first call.
            // Prime it here so the first real-time buffer avoids setup work.
            std::array<short, 512> silenceInput {};
            std::array<short, 512> silenceOutput {};
            if (fxDsp->processAudio(silenceInput.data(), silenceOutput.data(), 256, 0) != 0) {
                fxDsp.reset();
                fxSoundReady.store(false, std::memory_order_release);
                return;
            }

            fxAppliedPower = true;
            fxSoundReady.store(true, std::memory_order_release);
        } catch (...) {
            fxDsp.reset();
            fxSoundReady.store(false, std::memory_order_release);
        }
#else
        fxSoundReady.store(false, std::memory_order_release);
#endif
    }

    void processFxSound(short* samples, int frameCount) noexcept {
#if defined(FMVST_HAS_FXSOUND_DSP) && FMVST_HAS_FXSOUND_DSP
        if (!fxSoundReady.load(std::memory_order_acquire) || !fxDsp ||
            samples == nullptr || frameCount <= 0 ||
            frameCount > kMaximumAudioFrames ||
            fxRuntimeFailed.load(std::memory_order_acquire))
            return;

        const bool enabled = fxEnabled.load(std::memory_order_acquire);
        if (enabled != fxAppliedPower) {
            fxDsp->powerOn(enabled);
            fxAppliedPower = enabled;
        }
        if (!enabled)
            return; // True dry bypass: no DFX gain stage or virtual driver is involved.

        for (size_t i = 0; i < fxEffectValues.size(); ++i) {
            const int value = std::clamp(
                fxEffectValues[i].load(std::memory_order_relaxed), 0, 100);
            if (value != fxAppliedValues[i]) {
                fxDsp->setEffectValue(static_cast<DfxDsp::Effect>(i),
                    static_cast<float>(value) / 10.0f);
                fxAppliedValues[i] = value;
            }
        }

        const int result = fxDsp->processAudio(
            samples, fxOutputScratch.data(), frameCount, 0);
        if (result == 0) {
            std::copy_n(fxOutputScratch.data(),
                static_cast<size_t>(frameCount) * 2, samples);
        } else {
            fxRuntimeFailed.store(true, std::memory_order_release);
            fxProcessErrorCount.fetch_add(1, std::memory_order_relaxed);
        }
#else
        (void)samples;
        (void)frameCount;
#endif
    }

    bool audioOutputFailed() const {
        if (audioBackend == kAudioBackendWinMM)
            return audioError.load(std::memory_order_acquire) != MMSYSERR_NOERROR;
        if (audioBackend == kAudioBackendAsio)
            return true;
        const HRESULT result = static_cast<HRESULT>(
            wasapiError.load(std::memory_order_acquire));
        return result != S_OK && result != E_PENDING;
    }

    void startAudio() {
        wasapiError.store(E_PENDING, std::memory_order_release);
        wasapiActualBufferFrames.store(0, std::memory_order_relaxed);
        wasapiFormatBits.store(0, std::memory_order_relaxed);
        wasapiFormatFloat.store(false, std::memory_order_relaxed);
        if (audioBackend == kAudioBackendAsio) {
            // Never let an unsupported persisted ASIO setting fall through to
            // WinMM. Standalone ASIO requires the separately licensed SDK.
            wasapiError.store(E_NOTIMPL, std::memory_order_release);
            audioRunning.store(false, std::memory_order_release);
            setStatus(L"Standalone ASIO is not enabled; select WinMM or WASAPI Shared/Exclusive");
            return;
        }
        if (audioBackend == kAudioBackendWasapiShared ||
            audioBackend == kAudioBackendWasapiExclusive) {
            startWasapiAudio();
            return;
        }
        resetAudioDiagnostics();
        audioInitializationAttempted = true;
        audioError.store(MMSYSERR_NOERROR, std::memory_order_release);
        audioWakeEvent.store(CreateEventW(nullptr, FALSE, FALSE, nullptr),
                             std::memory_order_release);
        if (audioWakeEvent.load(std::memory_order_acquire) == nullptr) {
            audioError.store(MMSYSERR_NOMEM);
            stopAudio();
            setStatus(L"Could not create Windows audio worker event");
            return;
        }

        WAVEFORMATEX format {};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 2;
        format.nSamplesPerSec = kAudioRate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = 4;
        format.nAvgBytesPerSec = kAudioRate * format.nBlockAlign;
        format.cbSize = 0;

        const MMRESULT openResult = waveOutOpen(&waveOut, audioDeviceId, &format,
            reinterpret_cast<DWORD_PTR>(waveOutCallback),
            reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION);
        if (openResult != MMSYSERR_NOERROR) {
            waveOut = nullptr;
            audioError.store(openResult);
            stopAudio();
            setStatus(L"Could not open Windows audio output");
            return;
        }
        audioSessionStarted = true;

        audioBufferPrepared.fill(false);
        completedBufferMask.store(0, std::memory_order_release);
        audioPrimed.store(false, std::memory_order_release);

        for (size_t i = 0; i < audioBuffers.size(); ++i) {
            auto& buffer = audioBuffers[i];
            buffer.header = {};
            // Keep the fixed buffer index in the WinMM user field so WOM_DONE
            // dispatch never needs to linearly scan the three prepared headers.
            buffer.header.dwUser = static_cast<DWORD_PTR>(i);
            buffer.header.lpData = reinterpret_cast<LPSTR>(buffer.samples.data());
            buffer.header.dwBufferLength = static_cast<DWORD>(audioFramesPerBuffer * 4);
            const MMRESULT prepareResult = waveOutPrepareHeader(
                waveOut, &buffer.header, sizeof(buffer.header));
            if (prepareResult != MMSYSERR_NOERROR) {
                audioError.store(prepareResult);
                stopAudio();
                setStatus(L"Could not prepare Windows audio buffer");
                return;
            }
            audioBufferPrepared[i] = true;
        }

        // From this point onward the renderer is owned exclusively by the
        // worker. The WinMM WOM_DONE callback never performs DSP work.
        audioRunning.store(true, std::memory_order_release);
        try {
            audioWorker = std::thread(&App::audioRenderWorker, this);
        } catch (...) {
            audioError.store(MMSYSERR_NOMEM);
            stopAudio();
            setStatus(L"Could not start Windows audio render worker");
            return;
        }
        wchar_t opening[256] {};
        swprintf_s(opening, L"Opening  |  %ls  |  %d frames / %.2f ms",
                   audioDeviceName.c_str(), audioFramesPerBuffer,
                   1000.0 * double(audioFramesPerBuffer) / kAudioRate);
        setStatus(opening);
    }

    void startWasapiAudio() {
        resetAudioDiagnostics();
        audioInitializationAttempted = true;
        audioError.store(MMSYSERR_NOERROR, std::memory_order_release);
        wasapiError.store(E_PENDING, std::memory_order_release);
        audioWakeEvent.store(CreateEventW(nullptr, FALSE, FALSE, nullptr),
                             std::memory_order_release);
        wasapiInitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (audioWakeEvent.load(std::memory_order_acquire) == nullptr ||
            wasapiInitEvent == nullptr) {
            wasapiError.store(HRESULT_FROM_WIN32(GetLastError()), std::memory_order_release);
            stopAudio();
            setStatus(L"Could not create the WASAPI worker events");
            return;
        }

        audioRunning.store(true, std::memory_order_release);
        try {
            wasapiWorker = std::thread(&App::wasapiRenderWorker, this);
        } catch (...) {
            wasapiError.store(E_OUTOFMEMORY, std::memory_order_release);
            stopAudio();
            setStatus(L"Could not start the WASAPI render worker");
            return;
        }

        const DWORD waitResult = WaitForSingleObject(wasapiInitEvent, 10000);
        if (waitResult != WAIT_OBJECT_0) {
            wasapiError.store(waitResult == WAIT_TIMEOUT
                ? HRESULT_FROM_WIN32(WAIT_TIMEOUT)
                : HRESULT_FROM_WIN32(GetLastError()), std::memory_order_release);
            stopAudio();
            setStatus(L"WASAPI output initialization timed out");
            return;
        }

        const HRESULT result = static_cast<HRESULT>(
            wasapiError.load(std::memory_order_acquire));
        if (FAILED(result)) {
            wchar_t message[192] {};
            swprintf_s(message, L"WASAPI could not open this endpoint (HRESULT 0x%08lX)",
                       static_cast<unsigned long>(result));
            stopAudio();
            setStatus(message);
            return;
        }

        saveAudioSettings();
        setAudioReadyStatus();
    }

    bool renderWasapiFrames(win::WasapiRenderOutput& output,
                            BYTE* destination, UINT32 frameCount) {
        if (destination == nullptr || frameCount == 0)
            return false;
        alignas(32) std::array<short, kMaximumAudioFrames * 2> pcm {};
        UINT32 rendered = 0;
        const size_t bytesPerFrame = output.blockAlign();
        if (bytesPerFrame == 0)
            return false;
        while (rendered < frameCount && audioRunning.load(std::memory_order_acquire)) {
            const int chunk = static_cast<int>(std::min<UINT32>(
                static_cast<UINT32>(audioFramesPerBuffer), frameCount - rendered));
            if (chunk <= 0 || chunk > kMaximumAudioFrames)
                return false;
            if (!renderAudioSamples(pcm.data(), chunk))
                return false;
            BYTE* outputBlock = destination + static_cast<size_t>(rendered) * bytesPerFrame;
            const size_t outputBytes = static_cast<size_t>(chunk) * bytesPerFrame;
            if (!output.convertPcm16(pcm.data(), static_cast<UINT32>(chunk),
                                     outputBlock, outputBytes))
                return false;
            rendered += static_cast<UINT32>(chunk);
        }
        return rendered == frameCount;
    }

    void wasapiRenderWorker() {
        DWORD taskIndex = 0;
        HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        mmcssRegistered.store(mmcssHandle != nullptr, std::memory_order_release);
        if (mmcssHandle != nullptr) {
            const BOOL applied = AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_HIGH);
            mmcssPriorityApplied.store(applied == TRUE, std::memory_order_release);
        }

        HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HRESULT result = FAILED(comResult) ? comResult : S_OK;
        bool initSignaled = false;
        win::WasapiRenderOutput output;
        if (SUCCEEDED(result)) {
            result = output.open(audioEndpointId,
                audioBackend == kAudioBackendWasapiExclusive,
                static_cast<UINT32>(audioFramesPerBuffer),
                static_cast<UINT32>(kAudioRate));
        }

        if (SUCCEEDED(result)) {
            audioSessionStarted = true;
            wasapiActualBufferFrames.store(output.bufferFrames(), std::memory_order_release);
            wasapiFormatBits.store(output.bitsPerSample(), std::memory_order_release);
            wasapiFormatFloat.store(output.isFloat(), std::memory_order_release);
            BYTE* initialBuffer = nullptr;
            result = output.getBuffer(output.bufferFrames(), &initialBuffer);
            if (SUCCEEDED(result) &&
                !renderWasapiFrames(output, initialBuffer, output.bufferFrames()))
                result = E_FAIL;
            if (SUCCEEDED(result))
                result = output.releaseBuffer(output.bufferFrames());
        }
        if (SUCCEEDED(result))
            result = output.start();

        wasapiError.store(result, std::memory_order_release);
        if (wasapiInitEvent != nullptr) {
            SetEvent(wasapiInitEvent);
            initSignaled = true;
        }
        if (SUCCEEDED(result)) {
            audioPrimed.store(true, std::memory_order_release);
            HANDLE stopEvent = audioWakeEvent.load(std::memory_order_acquire);
            HANDLE events[2] = {stopEvent, output.eventHandle()};
            constexpr DWORD kMaximumConsecutiveEventTimeouts = 3;
            DWORD consecutiveWaitTimeouts = 0;
            while (audioRunning.load(std::memory_order_acquire)) {
                const DWORD waitResult = WaitForMultipleObjects(2, events, FALSE, 2000);
                if (waitResult == WAIT_OBJECT_0)
                    break;
                if (waitResult == WAIT_TIMEOUT) {
                    // A healthy 48 kHz endpoint signals far more frequently than
                    // two seconds. Tolerate brief scheduler stalls, but do not
                    // leave the render worker blocked forever after device loss.
                    if (++consecutiveWaitTimeouts >= kMaximumConsecutiveEventTimeouts) {
                        result = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
                        break;
                    }
                    continue;
                }
                if (waitResult != WAIT_OBJECT_0 + 1) {
                    result = HRESULT_FROM_WIN32(GetLastError());
                    break;
                }
                consecutiveWaitTimeouts = 0;

                UINT32 padding = 0;
                result = output.currentPadding(padding);
                if (FAILED(result))
                    break;
                if (padding > output.bufferFrames()) {
                    result = AUDCLNT_E_BUFFER_SIZE_ERROR;
                    break;
                }
                // In exclusive event-driven mode the packet submitted at each
                // event must match the entire endpoint buffer. Shared mode may
                // submit only the unpadded remainder.
                if (output.exclusive() && padding != 0) {
                    result = AUDCLNT_E_BUFFER_SIZE_ERROR;
                    break;
                }
                const UINT32 available = output.exclusive()
                    ? output.bufferFrames() : output.bufferFrames() - padding;
                if (available == 0)
                    continue;

                BYTE* destination = nullptr;
                result = output.getBuffer(available, &destination);
                if (FAILED(result))
                    break;
                const bool rendered = renderWasapiFrames(output, destination, available);
                // Every successful GetBuffer must be paired with ReleaseBuffer.
                // If shutdown interrupted rendering, return a silent packet so
                // no partially rendered/uninitialized data reaches the endpoint.
                const HRESULT releaseResult = output.releaseBuffer(
                    available, rendered ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
                if (!rendered) {
                    if (!audioRunning.load(std::memory_order_acquire))
                        break; // normal stop/driver switch
                    result = E_FAIL;
                    break;
                }
                if (FAILED(releaseResult)) {
                    result = releaseResult;
                    break;
                }
            }
        }
        output.stop();
        if (FAILED(result)) {
            wasapiError.store(result, std::memory_order_release);
            audioRunning.store(false, std::memory_order_release);
            audioPrimed.store(false, std::memory_order_release);
        }
        if (!initSignaled && wasapiInitEvent != nullptr)
            SetEvent(wasapiInitEvent);
        if (SUCCEEDED(comResult))
            CoUninitialize();
        if (mmcssHandle != nullptr)
            AvRevertMmThreadCharacteristics(mmcssHandle);
    }

    static void CALLBACK waveOutCallback(HWAVEOUT, UINT message, DWORD_PTR instance,
                                         DWORD_PTR parameter1, DWORD_PTR) {
        if (message != WOM_DONE)
            return;
        auto* self = reinterpret_cast<App*>(instance);
        auto* header = reinterpret_cast<WAVEHDR*>(parameter1);
        if (self == nullptr || header == nullptr)
            return;

        LARGE_INTEGER begin {};
        LARGE_INTEGER end {};
        QueryPerformanceCounter(&begin);
        const size_t bufferIndex = static_cast<size_t>(header->dwUser);
        self->onAudioBufferDone(bufferIndex, header,
                                static_cast<std::uint64_t>(begin.QuadPart));
        QueryPerformanceCounter(&end);
        if (end.QuadPart >= begin.QuadPart)
            self->recordCallbackDuration(
                static_cast<std::uint64_t>(end.QuadPart - begin.QuadPart));
    }

    void updateMinimumQueuedBufferCount(int count) {
        int observed = minimumQueuedBufferCount.load(std::memory_order_relaxed);
        while (count < observed &&
               !minimumQueuedBufferCount.compare_exchange_weak(
                   observed, count, std::memory_order_relaxed)) {
        }
    }

    void onAudioBufferDone(size_t index, WAVEHDR* header,
                           std::uint64_t callbackBeginTicks) {
        // dwUser is assigned when the fixed ring of WAVEHDRs is prepared.
        // Keep a pointer check as a cheap guard against malformed callbacks.
        if (index >= audioBuffers.size() || header != &audioBuffers[index].header)
            return;

        // A WOM_DONE callback returns ownership to the application.
        // Also count returns during waveOutReset/shutdown.
        if (bufferOnDevice[index].exchange(false, std::memory_order_acq_rel)) {
            const int remaining = queuedBufferCount.fetch_sub(
                1, std::memory_order_acq_rel) - 1;
            updateMinimumQueuedBufferCount(remaining);
            lastBufferCompletedTicks[index].store(
                callbackBeginTicks, std::memory_order_release);
        }

        if (audioRunning.load(std::memory_order_acquire)) {
            completedBufferMask.fetch_or(
                static_cast<std::uint32_t>(1u << index), std::memory_order_release);
            HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
            if (wakeEvent != nullptr)
                SetEvent(wakeEvent);
        }
    }

    bool queueAudioBuffer(size_t index) {
        if (index >= audioBuffers.size())
            return false;

        std::lock_guard<std::mutex> lock(waveOutMutex);
        if (!audioRunning.load(std::memory_order_acquire) || waveOut == nullptr)
            return false;

        bool expected = false;
        if (!bufferOnDevice[index].compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            audioError.store(MMSYSERR_ERROR, std::memory_order_release);
            audioRunning.store(false, std::memory_order_release);
            return false;
        }
        queuedBufferCount.fetch_add(1, std::memory_order_acq_rel);

        // Callback-to-refill includes worker wake-up + render + pre-submit time.
        // It is a scheduling metric, not a hardware underrun counter.
        const std::uint64_t completedAt = lastBufferCompletedTicks[index].exchange(
            0, std::memory_order_acq_rel);
        LARGE_INTEGER submitAt {};
        QueryPerformanceCounter(&submitAt);
        if (completedAt != 0 &&
            static_cast<std::uint64_t>(submitAt.QuadPart) >= completedAt) {
            const std::uint64_t latency =
                static_cast<std::uint64_t>(submitAt.QuadPart) - completedAt;
            recordRefillLatency(latency);
            if (performanceFrequency.QuadPart > 0) {
                const double periodTicks =
                    double(performanceFrequency.QuadPart) *
                    double(audioFramesPerBuffer) / double(kAudioRate);
                if (double(latency) > periodTicks)
                    refillLatencyOverPeriodCount.fetch_add(1, std::memory_order_relaxed);
            }
        }

        const MMRESULT result = waveOutWrite(
            waveOut, &audioBuffers[index].header, sizeof(audioBuffers[index].header));
        if (result != MMSYSERR_NOERROR) {
            if (bufferOnDevice[index].exchange(false, std::memory_order_acq_rel)) {
                const int remaining = queuedBufferCount.fetch_sub(
                    1, std::memory_order_acq_rel) - 1;
                updateMinimumQueuedBufferCount(remaining);
            }
            audioError.store(result, std::memory_order_release);
            audioRunning.store(false, std::memory_order_release);
            HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
            if (wakeEvent != nullptr)
                SetEvent(wakeEvent);
            return false;
        }
        return true;
    }

    void applyAutomaticDiagnosticEvents(std::uint32_t frameOffset) {
        // Events keep their target sample times while dispatch is quantized to
        // the first selected output-buffer boundary after each target.
        while (automaticDiagnosticNextEvent < kAutomaticDiagnosticTargetFrames.size() &&
               frameOffset >= kAutomaticDiagnosticTargetFrames[automaticDiagnosticNextEvent]) {
            const std::size_t event = automaticDiagnosticNextEvent;
            automaticDiagnosticEventActualFrames[event] = frameOffset;
            switch (event) {
            case 0:
                commands.push({kControlChange, 0, 64, 0, 0.0f});
                commands.push({kControlChange, 0, 123, 0, 0.0f});
                commands.push({kNoteOn, 0, 33, 96, 0.0f});
                commands.push({kNoteOn, 0, 36, 92, 0.0f});
                commands.push({kNoteOn, 0, 40, 88, 0.0f});
                break;
            case 1:
                commands.push({kNoteOff, 0, 33, 0, 0.0f});
                commands.push({kNoteOff, 0, 36, 0, 0.0f});
                commands.push({kNoteOff, 0, 40, 0, 0.0f});
                break;
            case 2:
                commands.push({kControlChange, 0, 64, 127, 0.0f});
                commands.push({kNoteOn, 0, 57, 92, 0.0f});
                commands.push({kNoteOn, 0, 60, 96, 0.0f});
                commands.push({kNoteOn, 0, 64, 90, 0.0f});
                commands.push({kNoteOn, 0, 67, 88, 0.0f});
                break;
            case 3:
                commands.push({kNoteOff, 0, 57, 0, 0.0f});
                commands.push({kNoteOff, 0, 60, 0, 0.0f});
                commands.push({kNoteOff, 0, 64, 0, 0.0f});
                commands.push({kNoteOff, 0, 67, 0, 0.0f});
                break;
            case 4:
                commands.push({kControlChange, 0, 64, 0, 0.0f});
                break;
            case 5:
                commands.push({kNoteOn, 0, 81, 88, 0.0f});
                commands.push({kNoteOn, 0, 84, 92, 0.0f});
                commands.push({kNoteOn, 0, 88, 90, 0.0f});
                commands.push({kNoteOn, 0, 91, 86, 0.0f});
                break;
            case 6:
                commands.push({kNoteOff, 0, 81, 0, 0.0f});
                commands.push({kNoteOff, 0, 84, 0, 0.0f});
                commands.push({kNoteOff, 0, 88, 0, 0.0f});
                commands.push({kNoteOff, 0, 91, 0, 0.0f});
                break;
            case 7:
                commands.push({kControlChange, 0, 64, 127, 0.0f});
                commands.push({kNoteOn, 0, 36, 92, 0.0f});
                commands.push({kNoteOn, 0, 48, 88, 0.0f});
                commands.push({kNoteOn, 0, 60, 96, 0.0f});
                commands.push({kNoteOn, 0, 72, 92, 0.0f});
                commands.push({kNoteOn, 0, 84, 86, 0.0f});
                break;
            case 8:
                commands.push({kNoteOff, 0, 36, 0, 0.0f});
                commands.push({kNoteOff, 0, 48, 0, 0.0f});
                commands.push({kNoteOff, 0, 60, 0, 0.0f});
                commands.push({kNoteOff, 0, 72, 0, 0.0f});
                commands.push({kNoteOff, 0, 84, 0, 0.0f});
                break;
            case 9:
                commands.push({kControlChange, 0, 64, 0, 0.0f});
                break;
            case 10:
                commands.push({kNoteOn, 0, 69, 104, 0.0f});
                break;
            case 11:
                commands.push({kNoteOff, 0, 69, 0, 0.0f});
                break;
            case 12:
                // 128-voice stress: eight octave-spaced registers distributed
                // over all sixteen MIDI channels, with sustain held throughout.
                for (int channel = 0; channel < 16; ++channel)
                    commands.push({kControlChange, channel, 64, 127, 0.0f});
                for (int voiceIndex = 0; voiceIndex < 128; ++voiceIndex) {
                    const int channel = voiceIndex & 15;
                    const int note = 21 + (voiceIndex / 16) * 12;
                    const int velocity = 72 + (voiceIndex % 25);
                    commands.push({kNoteOn, channel, note, velocity, 0.0f});
                }
                break;
            case 13:
                for (int voiceIndex = 0; voiceIndex < 128; ++voiceIndex) {
                    const int channel = voiceIndex & 15;
                    const int note = 21 + (voiceIndex / 16) * 12;
                    commands.push({kNoteOff, channel, note, 0, 0.0f});
                }
                break;
            case 14:
                for (int channel = 0; channel < 16; ++channel)
                    commands.push({kControlChange, channel, 64, 0, 0.0f});
                break;
            default:
                break;
            }
            ++automaticDiagnosticNextEvent;
        }
    }

    void setDiagnosticControlsEnabled(bool enabled) {
        if (midiCombo != nullptr)
            EnableWindow(midiCombo, enabled);
        if (audioDeviceCombo != nullptr)
            EnableWindow(audioDeviceCombo, enabled);
        if (audioBufferCombo != nullptr)
            EnableWindow(audioBufferCombo, enabled);
        if (audioApplyButton != nullptr)
            EnableWindow(audioApplyButton, enabled);
        if (audioRefreshButton != nullptr)
            EnableWindow(audioRefreshButton, enabled);
        for (const auto& slider : sliderData) {
            if (slider.track != nullptr)
                EnableWindow(slider.track, enabled);
        }
        if (sustainTrack != nullptr)
            EnableWindow(sustainTrack, enabled);
        if (softCheck != nullptr)
            EnableWindow(softCheck, enabled);
    }

    void startAutomaticDiagnostic() {
        if (!audioRunning.load(std::memory_order_acquire)) {
            setStatus(L"Automatic diagnosis requires active Windows audio output");
            return;
        }
        if (automaticDiagnosticActive.load(std::memory_order_acquire)) {
            setStatus(L"Automatic diagnosis is already running");
            return;
        }

        try {
            // Allocate the complete 12-second capture on the UI thread. The
            // render worker only copies into this fixed buffer; it never allocates
            // or performs file I/O.
            automaticDiagnosticPcm.assign(static_cast<std::size_t>(kAutomaticDiagnosticFrames) * 2, 0);
            // WASAPI endpoint packets need not equal the selected render chunk
            // (especially in Shared mode). Preallocate one timing slot per
            // 32-frame engine quantum and keep the exact frame range per call.
            constexpr size_t timingQuantum = 32;
            const size_t tickCount =
                (static_cast<size_t>(kAutomaticDiagnosticFrames) + timingQuantum - 1)
                / timingQuantum;
            automaticDiagnosticRenderTicks.assign(tickCount, AudioTimingSample {});
        } catch (...) {
            setStatus(L"Could not allocate automatic diagnosis capture buffer");
            return;
        }

        // Release any notes already held by live input before locking controls.
        releaseAllNotes();
        automaticDiagnosticLockout.store(true, std::memory_order_release);
        setDiagnosticControlsEnabled(false);
        automaticDiagnosticBlockIndex = 0;
        automaticDiagnosticNextEvent = 0;
        automaticDiagnosticEventActualFrames.fill(UINT32_MAX);
        std::fill(automaticDiagnosticRenderTicks.begin(),
                  automaticDiagnosticRenderTicks.end(), AudioTimingSample {});
        automaticDiagnosticCapturedFrames.store(0, std::memory_order_relaxed);
        automaticDiagnosticFinished.store(false, std::memory_order_relaxed);
        automaticDiagnosticLoopbackSaved = false;
        automaticDiagnosticLoopbackEndpointId =
            (audioBackend == kAudioBackendWasapiShared ||
             audioBackend == kAudioBackendWasapiExclusive)
                ? audioEndpointId : std::wstring {};
        if (diagnosticButton != nullptr)
            EnableWindow(diagnosticButton, FALSE);
        automaticDiagnosticWaitingForLoopback = true;
        if (!wasapiLoopback.start(13.0, automaticDiagnosticLoopbackEndpointId)) {
            automaticDiagnosticWaitingForLoopback = false;
            automaticDiagnosticActive.store(true, std::memory_order_release);
            setStatus(L"WASAPI loopback start failed; capturing pre-output PCM only");
        } else {
            setStatus(automaticDiagnosticLoopbackEndpointId.empty()
                ? L"Starting default Windows render-endpoint loopback capture..."
                : L"Starting selected WASAPI endpoint loopback capture...");
        }
    }

    std::filesystem::path executableDirectory() const {
        wchar_t modulePath[32768] {};
        const DWORD length = GetModuleFileNameW(
            nullptr, modulePath, static_cast<DWORD>(std::size(modulePath)));
        if (length > 0 && length < std::size(modulePath))
            return std::filesystem::path(modulePath).parent_path();
        std::error_code error;
        const auto current = std::filesystem::current_path(error);
        return error ? std::filesystem::path(L".") : current;
    }

    bool writeEndpointLoopbackWaveFile(const std::filesystem::path& path) {
        if (!wasapiLoopback.succeeded())
            return false;
        const auto& format = wasapiLoopback.waveFormatBytes();
        const auto& data = wasapiLoopback.capturedBytes();
        if (format.size() < sizeof(WAVEFORMATEX) || data.empty() ||
            format.size() > 512 || data.size() > 0xffffffffu)
            return false;

        const std::uint32_t formatBytes = static_cast<std::uint32_t>(format.size());
        const std::uint32_t dataBytes = static_cast<std::uint32_t>(data.size());
        const std::uint32_t formatPadding = formatBytes & 1u;
        const std::uint32_t dataPadding = dataBytes & 1u;
        const std::uint64_t riffSize = 4ull + 8ull + formatBytes + formatPadding
                                     + 8ull + dataBytes + dataPadding;
        if (riffSize > 0xffffffffull)
            return false;

        std::ofstream wav(path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!wav)
            return false;
        const auto writeU32 = [&wav](std::uint32_t value) {
            const char b[4] = {
                static_cast<char>(value & 0xffu),
                static_cast<char>((value >> 8) & 0xffu),
                static_cast<char>((value >> 16) & 0xffu),
                static_cast<char>((value >> 24) & 0xffu)
            };
            wav.write(b, sizeof(b));
        };

        wav.write("RIFF", 4);
        writeU32(static_cast<std::uint32_t>(riffSize));
        wav.write("WAVEfmt ", 8);
        writeU32(formatBytes);
        wav.write(reinterpret_cast<const char*>(format.data()),
                  static_cast<std::streamsize>(format.size()));
        if (formatPadding)
            wav.put('\0');
        wav.write("data", 4);
        writeU32(dataBytes);
        wav.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
        if (dataPadding)
            wav.put('\0');
        wav.flush();
        return wav.good();
    }

    bool writeAutomaticDiagnosticFiles() {
        const std::uint32_t frames = automaticDiagnosticCapturedFrames.load(
            std::memory_order_acquire);
        if (frames != kAutomaticDiagnosticFrames ||
            automaticDiagnosticPcm.size() < static_cast<std::size_t>(frames) * 2)
            return false;

        const std::uint32_t dataBytes = frames * 4u; // stereo PCM16
        const auto directory = executableDirectory();
        const auto wavPath = directory / L"AudioRenderCapture_PreOutput.wav";
        std::ofstream wav(wavPath, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!wav)
            return false;

        const auto writeU16 = [&wav](std::uint16_t value) {
            const char bytes[2] = {
                static_cast<char>(value & 0xffu),
                static_cast<char>((value >> 8) & 0xffu)
            };
            wav.write(bytes, sizeof(bytes));
        };
        const auto writeU32 = [&wav](std::uint32_t value) {
            const char bytes[4] = {
                static_cast<char>(value & 0xffu),
                static_cast<char>((value >> 8) & 0xffu),
                static_cast<char>((value >> 16) & 0xffu),
                static_cast<char>((value >> 24) & 0xffu)
            };
            wav.write(bytes, sizeof(bytes));
        };

        wav.write("RIFF", 4);
        writeU32(36u + dataBytes);
        wav.write("WAVEfmt ", 8);
        writeU32(16u);
        writeU16(1u);
        writeU16(2u);
        writeU32(kAudioRate);
        writeU32(kAudioRate * 4u);
        writeU16(4u);
        writeU16(16u);
        wav.write("data", 4);
        writeU32(dataBytes);
        wav.write(reinterpret_cast<const char*>(automaticDiagnosticPcm.data()),
                  static_cast<std::streamsize>(dataBytes));
        wav.flush();
        if (!wav.good())
            return false;
        wav.close();

        const auto csvPath = directory / L"AudioAutoTest.csv";
        std::ofstream csv(csvPath, std::ios::out | std::ios::trunc);
        if (!csv)
            return false;
        csv << "metric,value,unit,notes\n";
        csv << "sample_rate_hz," << kAudioRate << ",Hz,\n";
        csv << "frames_per_render_chunk," << audioFramesPerBuffer << ",frames,\n";
        csv << "render_chunk_period_ms," << std::fixed << std::setprecision(6)
            << 1000.0 * double(audioFramesPerBuffer) / kAudioRate
            << ",ms,render chunk duration rather than hardware period for WASAPI Shared\n";
        csv << "polyphony_limit,128,voices,maximum simultaneous note voices\n";
        csv << "voice_render_worker_count," << (renderer ? renderer->voiceWorkerCount() : 1)
            << ",threads,includes the audio render thread\n";
        csv << "voice_render_background_workers,"
            << (renderer ? renderer->voiceWorkerCount() - 1 : 0)
            << ",threads,persistent workers separate from the audio render thread\n";
        csv << "audio_backend," << (audioBackend == kAudioBackendWinMM ? "WinMM"
            : audioBackend == kAudioBackendWasapiShared ? "WASAPI Shared"
            : audioBackend == kAudioBackendWasapiExclusive ? "WASAPI Exclusive"
            : "ASIO unavailable") << ",text,active standalone output backend\n";
        csv << "audio_device_name," << csvEscapeField(utf8FromWide(audioDeviceName))
            << ",text,selected endpoint friendly name\n";
        csv << "audio_device_id," << (audioBackend == kAudioBackendWinMM
            ? (audioDeviceId == WAVE_MAPPER ? -1 : static_cast<long>(audioDeviceId)) : -2)
            << ",WinMM index; -1=default; -2=not WinMM,\n";
        csv << "wasapi_error_hresult," << static_cast<long>(
            wasapiError.load(std::memory_order_acquire)) << ",HRESULT,zero indicates success\n";
        csv << "captured_frames," << frames << ",frames,\n";
        csv << "captured_duration_seconds," << std::fixed << std::setprecision(6)
            << double(frames) / kAudioRate << ",seconds,\n";
        csv << "channels,2,count,stereo\n";
        csv << "format,PCM16,encoding,\n";
        csv << "pre_output_capture_point,pre_audio_backend_submit,stage,"
               "PCM after renderer conversion before selected Windows output backend submission\n";
        csv << "pre_output_wav_file,AudioRenderCapture_PreOutput.wav,file,\n";
        const auto& endpointFormatBytes = wasapiLoopback.waveFormatBytes();
        WAVEFORMATEX endpointFormat {};
        const bool hasEndpointFormat = endpointFormatBytes.size() >= sizeof(WAVEFORMATEX);
        if (hasEndpointFormat)
            std::memcpy(&endpointFormat, endpointFormatBytes.data(), sizeof(endpointFormat));
        csv << "wasapi_loopback_endpoint_selection,"
            << (automaticDiagnosticLoopbackEndpointId.empty()
                ? "default Windows render endpoint" : "selected WASAPI endpoint")
            << ",text,WinMM capture uses the default endpoint; WASAPI capture follows the selected endpoint when an endpoint ID is present\n";
        csv << "wasapi_loopback_selected_piano_signal_expectation,"
            << (audioBackend == kAudioBackendWasapiExclusive
                ? "not guaranteed; exclusive stream bypasses the shared audio-engine mix"
                : audioBackend == kAudioBackendWinMM
                    ? "not guaranteed if the selected WinMM device differs from the default render endpoint"
                    : "selected WASAPI Shared endpoint mix")
            << ",text,loopback is not a physical DAC recording\n";
        csv << "wasapi_loopback_endpoint_id,"
            << csvEscapeField(utf8FromWide(automaticDiagnosticLoopbackEndpointId))
            << ",text,empty means the Windows default render endpoint\n";
        csv << "wasapi_loopback_status,"
            << (automaticDiagnosticLoopbackSaved ? "success" : "unavailable")
            << ",state,selected or default shared-mode render endpoint mix\n";
        csv << "wasapi_loopback_hresult," << static_cast<long>(wasapiLoopback.result())
            << ",HRESULT,zero indicates success\n";
        csv << "wasapi_endpoint_sample_rate_hz,"
            << (hasEndpointFormat ? endpointFormat.nSamplesPerSec : 0)
            << ",Hz,device mix format\n";
        csv << "wasapi_endpoint_channels,"
            << (hasEndpointFormat ? endpointFormat.nChannels : 0)
            << ",count,device mix format\n";
        csv << "wasapi_endpoint_bits_per_sample,"
            << (hasEndpointFormat ? endpointFormat.wBitsPerSample : 0)
            << ",bits,device mix format\n";
        csv << "wasapi_loopback_captured_frames," << wasapiLoopback.capturedFrames()
            << ",frames,\n";
        csv << "wasapi_loopback_duration_seconds," << std::fixed << std::setprecision(6)
            << (hasEndpointFormat && endpointFormat.nSamplesPerSec != 0
                ? double(wasapiLoopback.capturedFrames()) / endpointFormat.nSamplesPerSec : 0.0)
            << ",seconds,capture starts shortly before the automated sequence\n";
        csv << "wasapi_loopback_capture_point,shared_audio_engine_mix,stage,"
               "selected/default render endpoint loopback before physical DAC and analog output\n";
        csv << "wasapi_loopback_wav_file,"
            << (automaticDiagnosticLoopbackSaved ? "AudioEndpointLoopback.wav" : "unavailable")
            << ",file,\n";
        csv << "event_index,target_frame,actual_frame,target_time_seconds,actual_time_seconds,action,notes\n";
        const std::array<const char*, 15> eventActions = {{
            "note_on", "note_off", "sustain_on_and_note_on", "note_off",
            "sustain_off", "note_on", "note_off", "sustain_on_and_note_on",
            "note_off", "sustain_off", "note_on", "note_off",
            "sustain_on_and_note_on", "note_off", "sustain_off"
        }};
        const std::array<const char*, 15> eventNotes = {{
            "low register chord MIDI 33 36 40", "low chord release",
            "mid register chord MIDI 57 60 64 67", "mid chord held by sustain",
            "mid chord release tail", "high register chord MIDI 81 84 88 91",
            "high chord release", "wide register chord MIDI 36 48 60 72 84",
            "wide chord held by sustain", "wide chord release tail",
            "single mid-high note MIDI 69", "final note release",
            "128-voice register-spread chord across 16 MIDI channels",
            "128-voice chord note-off while sustain is held",
            "128-voice sustain release"
        }};
        for (std::size_t i = 0; i < kAutomaticDiagnosticTargetFrames.size(); ++i) {
            const std::uint32_t targetFrame = kAutomaticDiagnosticTargetFrames[i];
            const std::uint32_t actualFrame = automaticDiagnosticEventActualFrames[i];
            csv << i << ',' << targetFrame << ',';
            if (actualFrame == UINT32_MAX)
                csv << -1 << ',' << double(targetFrame) / kAudioRate << ",-1,";
            else
                csv << actualFrame << ',' << double(targetFrame) / kAudioRate << ','
                    << double(actualFrame) / kAudioRate << ',';
            csv << eventActions[i] << ',' << eventNotes[i] << '\n';
        }
        csv << kAutomaticDiagnosticTargetFrames.size() << ','
            << kAutomaticDiagnosticFrames << ',' << kAutomaticDiagnosticFrames
            << ",12.000000,12.000000,capture_end,full 12-second capture\n";

        csv << "\nsegment,first_frame,last_frame,peak_pcm16,rms_pcm16,"
               "nonzero_sample_percent,render_p95_ms,render_max_ms\n";
        struct DiagnosticSegment {
            const char* name;
            std::uint32_t firstFrame;
            std::uint32_t lastFrame;
        };
        const std::array<DiagnosticSegment, 10> segments {{
            {"low_chord_held", 0u * kAudioFrames, 45u * kAudioFrames},
            {"low_chord_release", 45u * kAudioFrames, 60u * kAudioFrames},
            {"mid_chord_sustain", 60u * kAudioFrames, 105u * kAudioFrames},
            {"mid_chord_release", 105u * kAudioFrames, 135u * kAudioFrames},
            {"high_chord", 165u * kAudioFrames, 210u * kAudioFrames},
            {"wide_chord_sustain", 240u * kAudioFrames, 300u * kAudioFrames},
            {"wide_chord_release", 300u * kAudioFrames, 336u * kAudioFrames},
            {"single_note_tail", 390u * kAudioFrames, 480u * kAudioFrames},
            {"64_voice_sustain_held", 540u * kAudioFrames, 630u * kAudioFrames},
            {"64_voice_release_tail", 630u * kAudioFrames, kAutomaticDiagnosticFrames}
        }};
        const double qpcFrequency = performanceFrequency.QuadPart > 0
            ? static_cast<double>(performanceFrequency.QuadPart) : 0.0;
        for (const auto& segment : segments) {
            const std::size_t firstSample =
                static_cast<std::size_t>(segment.firstFrame) * 2;
            const std::size_t sampleCount =
                static_cast<std::size_t>(segment.lastFrame - segment.firstFrame) * 2;
            const std::size_t endSample = firstSample + sampleCount;
            if (sampleCount == 0 || endSample > automaticDiagnosticPcm.size())
                continue;

            int peak = 0;
            std::uint64_t nonzeroSamples = 0;
            long double sumSquares = 0.0L;
            for (std::size_t i = firstSample; i < endSample; ++i) {
                const int sample = static_cast<int>(automaticDiagnosticPcm[i]);
                const int magnitude = sample < 0 ? -sample : sample;
                peak = std::max(peak, magnitude);
                if (sample != 0)
                    ++nonzeroSamples;
                sumSquares += static_cast<long double>(sample)
                            * static_cast<long double>(sample);
            }
            const double rms = std::sqrt(
                static_cast<double>(sumSquares / static_cast<long double>(sampleCount)));
            const double nonzeroPercent =
                100.0 * static_cast<double>(nonzeroSamples) / static_cast<double>(sampleCount);

            std::vector<std::uint64_t> renderTicks;
            renderTicks.reserve(automaticDiagnosticBlockIndex);
            const std::size_t timingSampleCount = std::min<std::size_t>(
                static_cast<std::size_t>(automaticDiagnosticBlockIndex),
                automaticDiagnosticRenderTicks.size());
            for (std::size_t block = 0; block < timingSampleCount; ++block) {
                const AudioTimingSample& sample = automaticDiagnosticRenderTicks[block];
                const std::uint64_t sampleEnd =
                    static_cast<std::uint64_t>(sample.firstFrame) + sample.frameCount;
                const bool overlapsSegment =
                    sample.frameCount != 0 &&
                    sampleEnd > segment.firstFrame &&
                    sample.firstFrame < segment.lastFrame;
                if (overlapsSegment && sample.renderTicks != 0)
                    renderTicks.push_back(sample.renderTicks);
            }
            double renderP95Ms = 0.0;
            double renderMaxMs = 0.0;
            if (!renderTicks.empty() && qpcFrequency > 0.0) {
                std::sort(renderTicks.begin(), renderTicks.end());
                const std::size_t p95Index = std::min(
                    renderTicks.size() - 1,
                    static_cast<std::size_t>(
                        std::ceil(0.95 * static_cast<double>(renderTicks.size()))) - 1);
                renderP95Ms = 1000.0 * static_cast<double>(renderTicks[p95Index])
                            / qpcFrequency;
                renderMaxMs = 1000.0 * static_cast<double>(renderTicks.back())
                            / qpcFrequency;
            }

            csv << segment.name << ',' << segment.firstFrame << ','
                << segment.lastFrame << ',' << peak << ','
                << std::fixed << std::setprecision(3) << rms << ','
                << std::setprecision(3) << nonzeroPercent << ','
                << std::setprecision(4) << renderP95Ms << ','
                << renderMaxMs << '\n';
        }
        csv.flush();
        return csv.good();
    }

    bool renderAudioBuffer(size_t index) {
        if (index >= audioBuffers.size() ||
            !audioRunning.load(std::memory_order_acquire))
            return false;

        auto& buffer = audioBuffers[index];
        if (!renderAudioSamples(buffer.samples.data(), audioFramesPerBuffer))
            return false;
        buffer.header.dwBufferLength = static_cast<DWORD>(audioFramesPerBuffer * 4);
        return true;
    }

    bool renderAudioSamples(short* destination, int frameCount) {
        if (destination == nullptr || frameCount <= 0 ||
            !audioRunning.load(std::memory_order_acquire))
            return false;

        const bool captureDiagnostic =
            automaticDiagnosticActive.load(std::memory_order_acquire);
        const std::uint32_t frameOffset = captureDiagnostic
            ? automaticDiagnosticCapturedFrames.load(std::memory_order_relaxed) : 0u;
        if (captureDiagnostic)
            applyAutomaticDiagnosticEvents(frameOffset);

        LARGE_INTEGER begin {};
        LARGE_INTEGER end {};
        QueryPerformanceCounter(&begin);
        renderer->renderPcm16(destination, frameCount);
        processFxSound(destination, frameCount);
        QueryPerformanceCounter(&end);

        std::uint64_t renderTicks = 0;
        if (end.QuadPart >= begin.QuadPart) {
            renderTicks = static_cast<std::uint64_t>(end.QuadPart - begin.QuadPart);
            recordWorkerRenderDuration(renderTicks);
        }

        if (captureDiagnostic) {
            const std::uint32_t remaining = kAutomaticDiagnosticFrames - frameOffset;
            const std::uint32_t copiedFrames = std::min<std::uint32_t>(
                static_cast<std::uint32_t>(frameCount), remaining);
            const std::size_t sampleOffset = static_cast<std::size_t>(frameOffset) * 2;
            const std::size_t sampleCount = static_cast<std::size_t>(copiedFrames) * 2;
            if (sampleOffset + sampleCount > automaticDiagnosticPcm.size()) {
                automaticDiagnosticActive.store(false, std::memory_order_release);
                automaticDiagnosticFinished.store(true, std::memory_order_release);
                if (audioBackend == kAudioBackendWinMM)
                    audioError.store(MMSYSERR_ERROR, std::memory_order_release);
                else
                    wasapiError.store(HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER),
                                      std::memory_order_release);
                audioRunning.store(false, std::memory_order_release);
                return false;
            }

            std::copy_n(destination, sampleCount,
                        automaticDiagnosticPcm.data() + sampleOffset);
            if (automaticDiagnosticBlockIndex < automaticDiagnosticRenderTicks.size()) {
                AudioTimingSample& timing =
                    automaticDiagnosticRenderTicks[automaticDiagnosticBlockIndex];
                timing.firstFrame = frameOffset;
                timing.frameCount = copiedFrames;
                timing.renderTicks = renderTicks;
            }
            ++automaticDiagnosticBlockIndex;

            const std::uint32_t captured = frameOffset + copiedFrames;
            automaticDiagnosticCapturedFrames.store(captured, std::memory_order_release);
            if (captured >= kAutomaticDiagnosticFrames) {
                automaticDiagnosticActive.store(false, std::memory_order_release);
                automaticDiagnosticFinished.store(true, std::memory_order_release);
            }
        }
        return audioRunning.load(std::memory_order_acquire);
    }

    void audioRenderWorker() {
        DWORD taskIndex = 0;
        HANDLE mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        mmcssRegistered.store(mmcssHandle != nullptr, std::memory_order_release);
        if (mmcssHandle != nullptr) {
            const BOOL applied = AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_HIGH);
            mmcssPriorityApplied.store(applied == TRUE, std::memory_order_release);
        }

        bool keepRunning = true;
        for (size_t i = 0; i < audioBuffers.size() && keepRunning; ++i)
            keepRunning = renderAudioBuffer(i);
        for (size_t i = 0; i < audioBuffers.size() && keepRunning; ++i)
            keepRunning = queueAudioBuffer(i);
        if (keepRunning)
            audioPrimed.store(true, std::memory_order_release);

        while (keepRunning && audioRunning.load(std::memory_order_acquire)) {
            HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
            if (wakeEvent == nullptr)
                break;

            const DWORD waitResult = WaitForSingleObject(wakeEvent, INFINITE);
            if (waitResult != WAIT_OBJECT_0) {
                audioError.store(MMSYSERR_ERROR, std::memory_order_release);
                audioRunning.store(false, std::memory_order_release);
                break;
            }

            std::uint32_t completed = completedBufferMask.exchange(
                0, std::memory_order_acq_rel);
            while (completed != 0 && audioRunning.load(std::memory_order_acquire)) {
                size_t index = 0;
                while (index < audioBuffers.size() &&
                       (completed & static_cast<std::uint32_t>(1u << index)) == 0)
                    ++index;
                if (index >= audioBuffers.size())
                    break;

                completed &= ~static_cast<std::uint32_t>(1u << index);
                if (!renderAudioBuffer(index) || !queueAudioBuffer(index)) {
                    keepRunning = false;
                    break;
                }
            }
        }

        if (mmcssHandle != nullptr)
            AvRevertMmThreadCharacteristics(mmcssHandle);
    }

    void resetAudioDiagnostics() {
        commands.resetDiagnostics();
        callbackCount.store(0, std::memory_order_relaxed);
        callbackDurationSampleCount.store(0, std::memory_order_relaxed);
        callbackDurationOverflowCount.store(0, std::memory_order_relaxed);
        workerRenderSampleCount = 0;
        workerRenderOverflowCount = 0;
        refillLatencySampleCount = 0;
        refillLatencyOverflowCount = 0;
        refillLatencyOverPeriodCount.store(0, std::memory_order_relaxed);
        queuedBufferCount.store(0, std::memory_order_relaxed);
        minimumQueuedBufferCount.store(kAudioBufferCount, std::memory_order_relaxed);
        mmcssRegistered.store(false, std::memory_order_relaxed);
        mmcssPriorityApplied.store(false, std::memory_order_relaxed);
        audioSessionStarted = false;
        audioInitializationAttempted = false;
        diagnosticsWritten = false;

        for (auto& sample : callbackDurationTicks)
            sample.store(0, std::memory_order_relaxed);
        for (auto& owned : bufferOnDevice)
            owned.store(false, std::memory_order_relaxed);
        for (auto& completedAt : lastBufferCompletedTicks)
            completedAt.store(0, std::memory_order_relaxed);
    }

    void recordCallbackDuration(std::uint64_t ticks) {
        callbackCount.fetch_add(1, std::memory_order_relaxed);
        const std::uint32_t index = callbackDurationSampleCount.fetch_add(
            1, std::memory_order_relaxed);
        if (index < kAudioDiagnosticSampleCapacity)
            callbackDurationTicks[index].store(ticks, std::memory_order_relaxed);
        else
            callbackDurationOverflowCount.fetch_add(1, std::memory_order_relaxed);
    }

    void recordWorkerRenderDuration(std::uint64_t ticks) {
        if (workerRenderSampleCount < kAudioDiagnosticSampleCapacity)
            workerRenderDurationTicks[workerRenderSampleCount++] = ticks;
        else
            ++workerRenderOverflowCount;
    }

    void recordRefillLatency(std::uint64_t ticks) {
        if (refillLatencySampleCount < kAudioDiagnosticSampleCapacity)
            refillLatencyTicks[refillLatencySampleCount++] = ticks;
        else
            ++refillLatencyOverflowCount;
    }

    void writeAudioDiagnostics() {
        if (diagnosticsWritten || !audioInitializationAttempted)
            return;
        diagnosticsWritten = true;

        const std::uint64_t frequency = performanceFrequency.QuadPart > 0
            ? static_cast<std::uint64_t>(performanceFrequency.QuadPart) : 0;
        if (frequency == 0)
            return;

        std::vector<std::uint64_t> callbackSamples;
        const std::uint32_t callbackStored = std::min<std::uint32_t>(
            callbackDurationSampleCount.load(std::memory_order_relaxed),
            static_cast<std::uint32_t>(kAudioDiagnosticSampleCapacity));
        callbackSamples.reserve(callbackStored);
        for (std::uint32_t i = 0; i < callbackStored; ++i) {
            const std::uint64_t value =
                callbackDurationTicks[i].load(std::memory_order_relaxed);
            if (value != 0)
                callbackSamples.push_back(value);
        }

        std::vector<std::uint64_t> renderSamples(
            workerRenderDurationTicks.begin(),
            workerRenderDurationTicks.begin() + workerRenderSampleCount);
        std::vector<std::uint64_t> refillSamples(
            refillLatencyTicks.begin(),
            refillLatencyTicks.begin() + refillLatencySampleCount);

        struct TimingSummary {
            std::size_t count = 0;
            double mean = 0.0;
            double p50 = 0.0;
            double p95 = 0.0;
            double p99 = 0.0;
            double maximum = 0.0;
        };
        const auto summarize = [frequency](std::vector<std::uint64_t> values,
                                           double unitsPerSecond) {
            TimingSummary summary;
            if (values.empty())
                return summary;

            std::sort(values.begin(), values.end());
            summary.count = values.size();
            long double total = 0.0;
            for (std::uint64_t value : values)
                total += static_cast<long double>(value);
            const auto percentile = [&values](double q) {
                const std::size_t index = std::min(
                    values.size() - 1,
                    static_cast<std::size_t>(std::ceil(q * double(values.size()))) - 1);
                return values[index];
            };
            const double scale = unitsPerSecond / double(frequency);
            summary.mean = double(total / static_cast<long double>(values.size())) * scale;
            summary.p50 = double(percentile(0.50)) * scale;
            summary.p95 = double(percentile(0.95)) * scale;
            summary.p99 = double(percentile(0.99)) * scale;
            summary.maximum = double(values.back()) * scale;
            return summary;
        };

        const TimingSummary callback = summarize(callbackSamples, 1.0e6);
        const TimingSummary render = summarize(renderSamples, 1.0e3);
        const TimingSummary refill = summarize(refillSamples, 1.0e3);

        wchar_t modulePath[32768] {};
        const DWORD moduleLength = GetModuleFileNameW(
            nullptr, modulePath, static_cast<DWORD>(std::size(modulePath)));
        std::filesystem::path diagnosticsPath = L"AudioDiagnostics.csv";
        if (moduleLength > 0 && moduleLength < std::size(modulePath))
            diagnosticsPath = std::filesystem::path(modulePath).parent_path() /
                              L"AudioDiagnostics.csv";

        std::ofstream csv(diagnosticsPath, std::ios::out | std::ios::trunc);
        if (!csv) {
            wchar_t tempPath[MAX_PATH] {};
            const DWORD tempLength = GetTempPathW(MAX_PATH, tempPath);
            if (tempLength > 0 && tempLength < MAX_PATH) {
                diagnosticsPath = std::filesystem::path(tempPath) / L"AudioDiagnostics.csv";
                csv.clear();
                csv.open(diagnosticsPath, std::ios::out | std::ios::trunc);
            }
        }
        if (!csv)
            return;

        csv << "metric,value,unit,notes\n";
        csv << std::fixed << std::setprecision(6);
        const auto metric = [&csv](const char* name, double value,
                                   const char* unit, const char* notes = "") {
            csv << name << ',' << value << ',' << unit << ',' << notes << '\n';
        };

        const CpuRuntimeFeatures cpu = detectCpuRuntimeFeatures();
        metric("cpu_avx2_available", cpu.avx2 ? 1.0 : 0.0, "bool");
        metric("cpu_fma3_available", cpu.fma3 ? 1.0 : 0.0, "bool");
        metric("cpu_osxsave_available", cpu.osxsave ? 1.0 : 0.0, "bool");
        metric("cpu_xcr0_avx_state_enabled", cpu.avxStateEnabled ? 1.0 : 0.0, "bool");
        metric("cpu_avx2_fma3_runtime_ready", cpu.supportsAvx2Fma3() ? 1.0 : 0.0, "bool");
        csv << "cpu_brand," << (cpu.brand[0] != '\0' ? cpu.brand : "unknown")
            << ",text,CPUID brand string\n";

        const double bufferPeriodMs =
            1000.0 * double(audioFramesPerBuffer) / double(kAudioRate);
        const char* backendName = audioBackend == kAudioBackendWinMM
            ? "WinMM" : audioBackend == kAudioBackendWasapiShared
                ? "WASAPI Shared" : audioBackend == kAudioBackendWasapiExclusive
                    ? "WASAPI Exclusive" : "ASIO unavailable";
        metric("polyphony_limit", 128.0, "voices", "maximum active note voices");
        metric("voice_render_worker_count", renderer ? renderer->voiceWorkerCount() : 1,
               "threads", "includes the audio render thread");
        metric("voice_render_background_workers",
               renderer ? renderer->voiceWorkerCount() - 1 : 0,
               "threads", "persistent workers separate from the audio render thread");
        csv << "audio_backend," << backendName << ",text,active standalone output backend\n";
        csv << "audio_device_name," << std::string(audioDeviceName.begin(), audioDeviceName.end())
            << ",text,selected endpoint friendly name\n";
        csv << "wasapi_endpoint_id," << std::string(audioEndpointId.begin(), audioEndpointId.end())
            << ",text,blank means Windows default endpoint\n";
        metric("wasapi_error_hresult",
               static_cast<double>(wasapiError.load(std::memory_order_relaxed)), "HRESULT");
        metric("wasapi_actual_device_buffer_frames",
               static_cast<double>(wasapiActualBufferFrames.load(std::memory_order_relaxed)), "frames");
        metric("wasapi_output_bits_per_sample",
               static_cast<double>(wasapiFormatBits.load(std::memory_order_relaxed)), "bits");
        metric("wasapi_output_float",
               wasapiFormatFloat.load(std::memory_order_relaxed) ? 1.0 : 0.0, "bool");
        metric("wasapi_exclusive_mode",
               audioBackend == kAudioBackendWasapiExclusive ? 1.0 : 0.0, "bool");
        metric("audio_initialization_attempted",
               audioInitializationAttempted ? 1.0 : 0.0, "bool");
        metric("audio_session_opened",
               audioSessionStarted ? 1.0 : 0.0, "bool");
        metric("sample_rate_hz", kAudioRate, "Hz");
        metric("frames_per_buffer", audioFramesPerBuffer, "frames");
        metric("buffer_period_ms", bufferPeriodMs, "ms");
        metric("audio_device_id", audioBackend == kAudioBackendWinMM
            ? (audioDeviceId == WAVE_MAPPER ? -1.0 : static_cast<double>(audioDeviceId))
            : -2.0, "WinMM index; -1=default; -2=not WinMM");
        metric("winmm_wom_done_callback_count",
               double(callbackCount.load(std::memory_order_relaxed)), "count");
        metric("winmm_callback_timing_samples", double(callback.count), "count");
        metric("winmm_callback_duration_mean", callback.mean, "us");
        metric("winmm_callback_duration_p50", callback.p50, "us");
        metric("winmm_callback_duration_p95", callback.p95, "us");
        metric("winmm_callback_duration_p99", callback.p99, "us");
        metric("winmm_callback_duration_max", callback.maximum, "us");
        metric("worker_render_block_count", double(render.count), "count");
        metric("worker_render_duration_mean", render.mean, "ms");
        metric("worker_render_duration_p50", render.p50, "ms");
        metric("worker_render_duration_p95", render.p95, "ms");
        metric("worker_render_duration_p99", render.p99, "ms");
        metric("worker_render_duration_max", render.maximum, "ms");
        metric("callback_to_refill_sample_count", double(refill.count), "count");
        metric("callback_to_refill_mean", refill.mean, "ms");
        metric("callback_to_refill_p50", refill.p50, "ms");
        metric("callback_to_refill_p95", refill.p95, "ms");
        metric("callback_to_refill_p99", refill.p99, "ms");
        metric("callback_to_refill_max", refill.maximum, "ms");
        metric("minimum_queued_buffers",
               audioBackend == kAudioBackendWinMM
                   ? double(minimumQueuedBufferCount.load(std::memory_order_relaxed)) : -1.0,
               "buffers (-1=not applicable to WASAPI)");
        metric("queued_buffers_at_shutdown",
               audioBackend == kAudioBackendWinMM
                   ? double(queuedBufferCount.load(std::memory_order_relaxed)) : -1.0,
               "buffers (-1=not applicable to WASAPI)");
        metric("command_queue_audio_lock_contention_count",
               double(commands.lockContentionCount()), "count",
               "audio worker deferred a command poll rather than waiting on the producer lock");
        metric("command_queue_dropped_command_count",
               double(commands.droppedCommands()), "count",
               "oldest queued command discarded when the bounded queue was full");
        metric("refill_latency_over_buffer_period_count",
               double(refillLatencyOverPeriodCount.load(std::memory_order_relaxed)), "count",
               "late-refill estimate only; not a hardware underrun counter");
        metric("mmcss_pro_audio_registered",
               mmcssRegistered.load(std::memory_order_relaxed) ? 1.0 : 0.0, "bool");
        metric("mmcss_high_priority_applied",
               mmcssPriorityApplied.load(std::memory_order_relaxed) ? 1.0 : 0.0, "bool");
        metric("audio_error_code",
               double(audioError.load(std::memory_order_relaxed)), "MMRESULT");
        metric("callback_duration_overflow_count",
               double(callbackDurationOverflowCount.load(std::memory_order_relaxed)), "count");
        metric("worker_render_sample_overflow_count",
               double(workerRenderOverflowCount), "count");
        metric("refill_latency_sample_overflow_count",
               double(refillLatencyOverflowCount), "count");
        metric("hardware_underrun_counter_available", 0.0, "bool",
               "the current WinMM/WASAPI render paths do not expose a direct hardware-underrun counter");
    }

    void stopAudio() {
        automaticDiagnosticActive.store(false, std::memory_order_release);
        automaticDiagnosticWaitingForLoopback = false;
        wasapiLoopback.stop();
        audioRunning.store(false, std::memory_order_release);
        audioPrimed.store(false, std::memory_order_release);

        HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
        if (wakeEvent != nullptr)
            SetEvent(wakeEvent);

        // Serialize reset/close against waveOutWrite; never lock during rendering.
        {
            std::lock_guard<std::mutex> lock(waveOutMutex);
            if (waveOut != nullptr) {
                const MMRESULT resetResult = waveOutReset(waveOut);
                if (resetResult != MMSYSERR_NOERROR)
                    audioError.store(resetResult, std::memory_order_release);
            }
        }

        if (audioWorker.joinable())
            audioWorker.join();
        if (wasapiWorker.joinable())
            wasapiWorker.join();

        {
            std::lock_guard<std::mutex> lock(waveOutMutex);
            if (waveOut != nullptr) {
                bool allHeadersUnprepared = true;
                for (size_t i = 0; i < audioBuffers.size(); ++i) {
                    if (!audioBufferPrepared[i])
                        continue;
                    const MMRESULT result = waveOutUnprepareHeader(
                        waveOut, &audioBuffers[i].header, sizeof(WAVEHDR));
                    if (result == MMSYSERR_NOERROR)
                        audioBufferPrepared[i] = false;
                    else {
                        audioError.store(result, std::memory_order_release);
                        allHeadersUnprepared = false;
                    }
                }

                if (allHeadersUnprepared) {
                    const MMRESULT closeResult = waveOutClose(waveOut);
                    if (closeResult == MMSYSERR_NOERROR)
                        waveOut = nullptr;
                    else
                        audioError.store(closeResult, std::memory_order_release);
                }
            }
        }

        // A callback that already loaded this event may still be completing;
        // waveOutClose is the lifetime barrier before the handle is destroyed.
        if (waveOut == nullptr) {
            HANDLE eventToClose =
                audioWakeEvent.exchange(nullptr, std::memory_order_acq_rel);
            if (eventToClose != nullptr)
                CloseHandle(eventToClose);
        }
        if (wasapiInitEvent != nullptr) {
            CloseHandle(wasapiInitEvent);
            wasapiInitEvent = nullptr;
        }
        completedBufferMask.store(0, std::memory_order_release);

        if (waveOut == nullptr && !wasapiWorker.joinable())
            writeAudioDiagnostics();
    }

    void drawText(HDC dc, const wchar_t* text, RECT rect,
                  COLORREF color, HFONT font = nullptr,
                  UINT format = DT_LEFT | DT_VCENTER | DT_SINGLELINE) const {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, color);
        HGDIOBJ oldFont = nullptr;
        if (font != nullptr)
            oldFont = SelectObject(dc, font);
        DrawTextW(dc, text, -1, &rect, format);
        if (oldFont != nullptr)
            SelectObject(dc, oldFont);
    }

    void drawRoundedPanel(HDC dc, const RECT& rect, HBRUSH brush) const {
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        HGDIOBJ oldPen = SelectObject(dc, uiBorderPen);
        RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, 14, 14);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
    }

    void paint() {
        PAINTSTRUCT ps {};
        HDC target = BeginPaint(hwnd, &ps);
        RECT client {};
        GetClientRect(hwnd, &client);

        // Double-buffer the 800 x 600 canvas to keep the custom panels and
        // keyboard visually stable while notes are pressed rapidly.
        HDC dc = CreateCompatibleDC(target);
        const bool buffered = dc != nullptr;
        HBITMAP bitmap = buffered ? CreateCompatibleBitmap(target,
            std::max(1L, client.right), std::max(1L, client.bottom)) : nullptr;
        const bool useBuffer = buffered && bitmap != nullptr;
        HGDIOBJ oldBitmap = useBuffer ? SelectObject(dc, bitmap) : nullptr;
        if (!useBuffer) {
            if (dc != nullptr)
                DeleteDC(dc);
            dc = target;
        }
        RECT dirty = ps.rcPaint;
        if (dirty.right <= dirty.left || dirty.bottom <= dirty.top)
            dirty = client;
        if (useBuffer)
            IntersectClipRect(dc, dirty.left, dirty.top, dirty.right, dirty.bottom);
        FillRect(dc, &dirty, uiBackgroundBrush);

        const int width = client.right;
        const int height = client.bottom;
        const RECT headerAccent {20, 18, 24, 56};
        HBRUSH accentBrush = CreateSolidBrush(RGB(75, 211, 190));
        FillRect(dc, &headerAccent, accentBrush);
        DeleteObject(accentBrush);

        drawText(dc, L"FMVST", RECT{34, 7, 118, 21},
                 RGB(90, 221, 199), uiSmallFont);
        drawText(dc, L"Piano", RECT{34, 22, 145, 56},
                 RGB(240, 246, 252), uiTitleFont);
        drawText(dc, L"MEASURED ACOUSTIC ENGINE  /  88-KEY INSTRUMENT",
                 RECT{148, 30, width - 170, 53},
                 RGB(133, 151, 174), uiSmallFont);

        const bool engineLive = audioRunning.load(std::memory_order_acquire) &&
                                !audioOutputFailed();
        const RECT livePill {width - 150, 20, width - 20, 48};
        drawRoundedPanel(dc, livePill, engineLive ? uiRaisedBrush : uiCardBrush);
        const COLORREF liveColor = engineLive
            ? RGB(75, 211, 153) : RGB(226, 165, 96);
        HBRUSH liveDot = engineLive ? uiLiveBrush : uiIdleBrush;
        HGDIOBJ oldBrush = SelectObject(dc, liveDot);
        HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, livePill.left + 12, livePill.top + 10,
                livePill.left + 20, livePill.top + 18);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        drawText(dc, engineLive ? L"OUTPUT LIVE" : L"OUTPUT CHECK",
                 RECT{livePill.left + 27, livePill.top + 3, livePill.right - 6, livePill.bottom - 3},
                 RGB(218, 231, 240), uiSmallFont);

        // Compact three-view navigation.
        const struct Tab { UiPage page; int left; int right; const wchar_t* label; } tabs[] = {
            {UiPage::Play, 20, 124, L"PLAY"},
            {UiPage::Audio, 132, 238, L"AUDIO"},
            {UiPage::Diagnostics, 246, 380, L"DIAGNOSTICS"}
        };
        for (const auto& tab : tabs) {
            const RECT tabRect {tab.left, 72, tab.right, 108};
            const bool selected = currentPage == tab.page;
            drawRoundedPanel(dc, tabRect, selected ? uiRaisedBrush : uiCardBrush);
            if (selected) {
                HPEN old = static_cast<HPEN>(SelectObject(dc, uiAccentPen));
                MoveToEx(dc, tabRect.left + 18, tabRect.bottom - 3, nullptr);
                LineTo(dc, tabRect.right - 18, tabRect.bottom - 3);
                SelectObject(dc, old);
            }
            drawText(dc, tab.label, RECT{tabRect.left + 4, tabRect.top + 2,
                tabRect.right - 4, tabRect.bottom - 3},
                selected ? RGB(101, 228, 205) : RGB(147, 164, 185),
                uiSmallFont, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        const RECT keyboard = keyboardArea(client);
        const int contentBottom = keyboard.top - 18;
        if (currentPage == UiPage::Play) {
            const int margin = 20;
            const int gap = 16;
            const int leftWidth = std::max(360, (width - 2 * margin - gap) * 63 / 100);
            const RECT tonePanel {margin, 126, margin + leftWidth, contentBottom};
            const RECT performancePanel {tonePanel.right + gap, 126, width - margin, contentBottom};
            drawRoundedPanel(dc, tonePanel, uiCardBrush);
            drawRoundedPanel(dc, performancePanel, uiCardBrush);

            drawText(dc, L"01  /  TONE",
                RECT{tonePanel.left + 18, 140, tonePanel.right - 18, 158},
                RGB(92, 212, 193), uiSmallFont);
            drawText(dc, L"Shape your piano",
                RECT{tonePanel.left + 18, 158, tonePanel.right - 18, 184},
                RGB(238, 245, 252), uiFont);
            drawText(dc, L"Five responsive controls · updates without restarting audio",
                RECT{tonePanel.left + 18, 184, tonePanel.right - 18, 202},
                RGB(126, 145, 167), uiSmallFont);

            drawText(dc, L"02  /  PERFORMANCE",
                RECT{performancePanel.left + 18, 140, performancePanel.right - 18, 158},
                RGB(92, 212, 193), uiSmallFont);
            drawText(dc, L"Play & pedal",
                RECT{performancePanel.left + 18, 158, performancePanel.right - 18, 178},
                RGB(238, 245, 252), uiFont);
            drawText(dc, L"MIDI INPUT",
                RECT{performancePanel.left + 18, 181, performancePanel.right - 18, 196},
                RGB(139, 158, 181), uiSmallFont);
            drawText(dc, L"QWERTY: Z-M / Q-P     SPACE: sustain",
                RECT{performancePanel.left + 18, 333, performancePanel.right - 12, 350},
                RGB(121, 143, 168), uiSmallFont);
        } else if (currentPage == UiPage::Audio) {
            const RECT panel {20, 126, width - 20, contentBottom};
            drawRoundedPanel(dc, panel, uiCardBrush);
            drawText(dc, L"03  /  OUTPUT ROUTING",
                RECT{panel.left + 18, panel.top + 15, panel.right - 18, panel.top + 34},
                RGB(92, 212, 193), uiSmallFont);
            drawText(dc, L"Audio device",
                RECT{panel.left + 18, panel.top + 34, panel.right - 18, panel.top + 65},
                RGB(238, 245, 252), uiTitleFont);
            drawText(dc, L"Choose the Windows output path and apply it safely.",
                RECT{panel.left + 18, panel.top + 68, panel.right - 18, panel.top + 82},
                RGB(126, 145, 167), uiSmallFont);
            drawText(dc, L"48 kHz  ·  Stereo  ·  128 / 256 / 512 / 1024 frames",
                RECT{panel.left + 18, panel.top + 208, panel.right - 18, panel.top + 228},
                RGB(126, 145, 167), uiSmallFont);
        } else {
            const RECT panel {20, 126, width - 20, contentBottom};
            drawRoundedPanel(dc, panel, uiCardBrush);
            drawText(dc, L"04  /  AUTOMATED VERIFICATION",
                RECT{panel.left + 18, panel.top + 15, panel.right - 18, panel.top + 34},
                RGB(92, 212, 193), uiSmallFont);
            drawText(dc, L"Capture a complete performance report",
                RECT{panel.left + 18, panel.top + 34, panel.right - 18, panel.top + 68},
                RGB(238, 245, 252), uiTitleFont);
            drawText(dc, L"12-second low, middle and high notes · chords · 128-voice stress · release tails",
                RECT{panel.left + 18, panel.top + 76, panel.right - 18, panel.top + 98},
                RGB(159, 177, 198), uiFont);
            drawText(dc, L"Creates pre-output WAV, endpoint loopback WAV when available, and CSV diagnostics.",
                RECT{panel.left + 18, panel.top + 100, panel.right - 18, panel.top + 122},
                RGB(126, 145, 167), uiSmallFont);
            drawText(dc, L"Close other audio apps for a cleaner endpoint loopback recording.",
                RECT{panel.left + 18, panel.top + 184, panel.right - 18, panel.top + 204},
                RGB(126, 145, 167), uiSmallFont);
        }

        drawText(dc, L"VIRTUAL KEYBOARD  /  A0 — C8",
            RECT{20, keyboard.top - 16, width - 20, keyboard.top - 2},
            RGB(132, 154, 180), uiSmallFont);
        drawPianoKeyboard(dc, client);

        if (useBuffer) {
            BitBlt(target, dirty.left, dirty.top,
                   dirty.right - dirty.left, dirty.bottom - dirty.top,
                   dc, dirty.left, dirty.top, SRCCOPY);
            SelectObject(dc, oldBitmap);
            DeleteObject(bitmap);
            DeleteDC(dc);
        }
        EndPaint(hwnd, &ps);
    }

    static bool isWhiteKey(int note) {
        const int pitchClass = note % 12;
        return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 ||
               pitchClass == 5 || pitchClass == 7 || pitchClass == 9 ||
               pitchClass == 11;
    }

    RECT keyboardArea(const RECT& client) const {
        if (cachedKeyboardClientWidth == client.right &&
            cachedKeyboardClientHeight == client.bottom &&
            cachedKeyboardArea.right > cachedKeyboardArea.left)
            return cachedKeyboardArea;
        const LONG bottom = client.bottom - 27;
        return RECT{20, bottom - 114, client.right - 20, bottom};
    }

    void rebuildKeyboardGeometry(const RECT& client) {
        const LONG bottom = client.bottom - 27;
        cachedKeyboardArea = RECT{20, bottom - 114, client.right - 20, bottom};
        cachedKeyboardClientWidth = client.right;
        cachedKeyboardClientHeight = client.bottom;
        keyboardKeyRects.fill(RECT{});

        int totalWhiteKeys = 0;
        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                ++totalWhiteKeys;
        }
        if (totalWhiteKeys == 0)
            return;

        const double whiteWidth =
            static_cast<double>(cachedKeyboardArea.right - cachedKeyboardArea.left) /
            static_cast<double>(totalWhiteKeys);
        int whiteBefore = 0;
        for (int note = 21; note <= 108; ++note) {
            RECT rect {};
            if (isWhiteKey(note)) {
                const LONG left = cachedKeyboardArea.left +
                    static_cast<LONG>(whiteBefore * whiteWidth);
                const LONG right = cachedKeyboardArea.left +
                    static_cast<LONG>((whiteBefore + 1) * whiteWidth);
                rect = RECT{left, cachedKeyboardArea.top, right, cachedKeyboardArea.bottom};
                ++whiteBefore;
            } else {
                const double center = cachedKeyboardArea.left +
                    (whiteBefore - 0.02) * whiteWidth;
                const LONG keyWidth = static_cast<LONG>(whiteWidth * 0.62);
                const LONG left = static_cast<LONG>(center - keyWidth * 0.5);
                rect = RECT{left, cachedKeyboardArea.top, left + keyWidth,
                    cachedKeyboardArea.top +
                    static_cast<LONG>((cachedKeyboardArea.bottom - cachedKeyboardArea.top) * 0.62)};
            }
            keyboardKeyRects[static_cast<size_t>(note)] = rect;
        }
    }

    void drawPianoKeyboard(HDC dc, const RECT& client) {
        const RECT keyboard = keyboardArea(client);
        HGDIOBJ oldPen = SelectObject(dc, uiKeyBorderPen);

        // Cached note rectangles avoid rebuilding 88 key positions on every
        // repaint. Draw white keys first, then their shorter black-key overlays.
        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT& rect = keyboardKeyRects[static_cast<size_t>(note)];
            if (rect.right <= rect.left)
                continue;
            const bool active = computerHeldNotes[static_cast<size_t>(note)] ||
                                mouseHeldNote == note;
            FillRect(dc, &rect, active ? uiKeyActiveBrush : uiKeyWhiteBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }
        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT& rect = keyboardKeyRects[static_cast<size_t>(note)];
            if (rect.right <= rect.left)
                continue;
            const bool active = computerHeldNotes[static_cast<size_t>(note)] ||
                                mouseHeldNote == note;
            FillRect(dc, &rect, active ? uiKeyActiveBrush : uiKeyBlackBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }

        SelectObject(dc, oldPen);
        drawText(dc, L"A0", RECT{keyboard.left, keyboard.bottom + 5,
            keyboard.left + 42, keyboard.bottom + 20}, RGB(132, 154, 180), uiSmallFont);
        drawText(dc, L"C4", RECT{(keyboard.left + keyboard.right) / 2 - 18,
            keyboard.bottom + 5, (keyboard.left + keyboard.right) / 2 + 18,
            keyboard.bottom + 20}, RGB(132, 154, 180), uiSmallFont,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        drawText(dc, L"C8", RECT{keyboard.right - 42, keyboard.bottom + 5,
            keyboard.right, keyboard.bottom + 20}, RGB(132, 154, 180), uiSmallFont,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    int hitTestPiano(int x, int y) const {
        const RECT keyboard = cachedKeyboardArea;
        if (x < keyboard.left || x >= keyboard.right ||
            y < keyboard.top || y >= keyboard.bottom)
            return -1;

        // Black keys overlap white keys and must receive mouse priority.
        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT& rect = keyboardKeyRects[static_cast<size_t>(note)];
            if (PtInRect(&rect, POINT{x, y}))
                return note;
        }
        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT& rect = keyboardKeyRects[static_cast<size_t>(note)];
            if (PtInRect(&rect, POINT{x, y}))
                return note;
        }
        return -1;
    }

    void invalidateKeyboard() const {
        if (hwnd == nullptr)
            return;
        RECT dirty = cachedKeyboardArea;
        dirty.bottom += 22;
        InvalidateRect(hwnd, &dirty, FALSE);
    }

    void handleMouseDown(int x, int y) {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;
        const int note = hitTestPiano(x, y);
        if (note < 0)
            return;
        SetCapture(hwnd);
        mouseHeldNote = note;
        commands.push({kNoteOn, 0, note, 100, 0.0f});
        invalidateKeyboard();
    }

    void handleMouseDrag(int x, int y) {
        if (GetCapture() != hwnd ||
            automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;
        const int note = hitTestPiano(x, y);
        if (note == mouseHeldNote)
            return;
        if (mouseHeldNote >= 0)
            commands.push({kNoteOff, 0, mouseHeldNote, 0, 0.0f});
        mouseHeldNote = note;
        if (mouseHeldNote >= 0)
            commands.push({kNoteOn, 0, mouseHeldNote, 100, 0.0f});
        invalidateKeyboard();
    }

    void handleMouseUp() {
        releaseMouseNote();
        if (GetCapture() == hwnd)
            ReleaseCapture();
    }

    void releaseMouseNote() {
        if (mouseHeldNote >= 0) {
            commands.push({kNoteOff, 0, mouseHeldNote, 0, 0.0f});
            mouseHeldNote = -1;
            invalidateKeyboard();
        }
    }

    static int computerKeyNote(WPARAM key) {
        switch (key) {
            case 'Z': return 48; case 'S': return 49; case 'X': return 50;
            case 'D': return 51; case 'C': return 52; case 'V': return 53;
            case 'G': return 54; case 'B': return 55; case 'H': return 56;
            case 'N': return 57; case 'J': return 58; case 'M': return 59;
            case 'Q': return 60; case '2': return 61; case 'W': return 62;
            case '3': return 63; case 'E': return 64; case 'R': return 65;
            case '5': return 66; case 'T': return 67; case '6': return 68;
            case 'Y': return 69; case '7': return 70; case 'U': return 71;
            case 'I': return 72; case '9': return 73; case 'O': return 74;
            case '0': return 75; case 'P': return 76;
            default: return -1;
        }
    }

    void handleKeyDown(WPARAM key, LPARAM flags) {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;
        if (key == VK_SPACE && (flags & (1LL << 30)) == 0) {
            setSustainDepth(100);
            return;
        }
        const int note = computerKeyNote(key);
        if (note < 21 || note > 108 || computerHeldNotes[static_cast<size_t>(note)])
            return;
        computerHeldNotes[static_cast<size_t>(note)] = true;
        commands.push({kNoteOn, 0, note, 92, 0.0f});
        invalidateKeyboard();
    }

    void handleKeyUp(WPARAM key) {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;
        if (key == VK_SPACE) {
            setSustainDepth(0);
            return;
        }
        const int note = computerKeyNote(key);
        if (note < 21 || note > 108 || !computerHeldNotes[static_cast<size_t>(note)])
            return;
        computerHeldNotes[static_cast<size_t>(note)] = false;
        commands.push({kNoteOff, 0, note, 0, 0.0f});
        invalidateKeyboard();
    }

    void releaseComputerKeys() {
        if (automaticDiagnosticLockout.load(std::memory_order_acquire))
            return;
        for (int note = 21; note <= 108; ++note) {
            if (computerHeldNotes[static_cast<size_t>(note)]) {
                computerHeldNotes[static_cast<size_t>(note)] = false;
                commands.push({kNoteOff, 0, note, 0, 0.0f});
            }
        }
        setSustainDepth(0);
        invalidateKeyboard();
    }

    void releaseAllNotes() {
        releaseMouseNote();
        releaseComputerKeys();
        for (int channel = 0; channel < 16; ++channel)
            commands.push({kControlChange, channel, 123, 0, 0.0f});
    }

public:
    // Measures the synthesis renderer independently of WinMM scheduling.
    // Each timed call renders one complete 512-frame / 48 kHz output buffer.
    static bool runRenderBenchmark() {
        std::ofstream csv("AudioRenderBenchmark.csv", std::ios::out | std::ios::trunc);
        if (!csv)
            return false;

        constexpr int warmupBlocks = 24;
        constexpr int measuredBlocks = 256;
        const double bufferBudgetMs =
            1000.0 * double(kAudioFrames) / double(kAudioRate);
        const std::array<int, 7> voiceCounts = {1, 16, 32, 48, 64, 96, 128};

        csv << "voices,sample_rate_hz,frames_per_block,measured_blocks,"
               "buffer_budget_ms,mean_ms,p50_ms,p95_ms,p99_ms,max_ms,"
               "max_budget_percent,peak_pcm16,checksum\n";
        csv << std::fixed << std::setprecision(6);

        for (const int voiceCount : voiceCounts) {
            CommandQueue queue;
            // The renderer owns 64 measured voices; keep this multi-megabyte
            // object off the Windows thread stack.
            auto benchmarkRenderer = std::make_unique<PianoRenderer>(queue);
            benchmarkRenderer->prepare(kAudioRate);

            // A relatively prime stride gives distinct notes across the keyboard.
            for (int voice = 0; voice < voiceCount; ++voice) {
                const int note = 21 + ((voice * 17) % 88);
                queue.push({kNoteOn, voice % 16, note, 96, 0.0f});
            }

            std::array<short, kAudioFrames * 2> pcm {};
            for (int block = 0; block < warmupBlocks; ++block)
                benchmarkRenderer->renderPcm16(pcm.data(), kAudioFrames);

            std::vector<double> renderMs;
            renderMs.reserve(measuredBlocks);
            unsigned long long checksum = 0;
            long peak = 0;

            for (int block = 0; block < measuredBlocks; ++block) {
                const auto begin = std::chrono::steady_clock::now();
                benchmarkRenderer->renderPcm16(pcm.data(), kAudioFrames);
                const auto end = std::chrono::steady_clock::now();

                renderMs.push_back(
                    std::chrono::duration<double, std::milli>(end - begin).count());
                for (size_t sample = 0; sample < pcm.size(); ++sample) {
                    const long value = std::labs(static_cast<long>(pcm[sample]));
                    peak = std::max(peak, value);
                    checksum += static_cast<unsigned short>(pcm[sample]);
                }
            }

            std::sort(renderMs.begin(), renderMs.end());
            const double meanMs =
                std::accumulate(renderMs.begin(), renderMs.end(), 0.0) /
                double(renderMs.size());
            const auto percentile = [&renderMs](double q) {
                const size_t index = std::min(
                    renderMs.size() - 1,
                    static_cast<size_t>(std::ceil(q * double(renderMs.size()))) - 1);
                return renderMs[index];
            };
            const double maximumMs = renderMs.back();
            const double maxBudgetPercent = 100.0 * maximumMs / bufferBudgetMs;

            csv << voiceCount << ',' << kAudioRate << ',' << kAudioFrames << ','
                << measuredBlocks << ',' << bufferBudgetMs << ',' << meanMs << ','
                << percentile(0.50) << ',' << percentile(0.95) << ','
                << percentile(0.99) << ',' << maximumMs << ','
                << maxBudgetPercent << ',' << peak << ',' << checksum << '\n';
        }

        csv.flush();
        return csv.good();
    }


    // Measures the complete release path: note-off command handling,
    // recursive damper decay, sympathetic strings and reverb.
    static bool runReleaseTailBenchmark() {
        std::ofstream csv("AudioReleaseTailBenchmark.csv", std::ios::out | std::ios::trunc);
        if (!csv)
            return false;

        constexpr int heldBlocks = 48;       // 0.512 s at 48 kHz / 512 frames
        constexpr int measuredBlocks = 256;  // 2.731 s of released-note tail
        const double bufferBudgetMs =
            1000.0 * double(kAudioFrames) / double(kAudioRate);
        const std::array<int, 7> voiceCounts = {1, 16, 32, 48, 64, 96, 128};

        csv << "voices,sample_rate_hz,frames_per_block,measured_blocks,"
               "buffer_budget_ms,mean_ms,p50_ms,p95_ms,p99_ms,max_ms,"
               "max_budget_percent,peak_pcm16,checksum\n";
        csv << std::fixed << std::setprecision(6);

        for (const int voiceCount : voiceCounts) {
            CommandQueue queue;
            auto benchmarkRenderer = std::make_unique<PianoRenderer>(queue);
            benchmarkRenderer->prepare(kAudioRate);

            std::array<int, 128> notes {};
            std::array<int, 128> channels {};
            for (int voice = 0; voice < voiceCount; ++voice) {
                const int note = 21 + ((voice * 17) % 88);
                const int channel = voice % 16;
                notes[static_cast<size_t>(voice)] = note;
                channels[static_cast<size_t>(voice)] = channel;
                queue.push({kNoteOn, channel, note, 96, 0.0f});
            }

            std::array<short, kAudioFrames * 2> pcm {};
            for (int block = 0; block < heldBlocks; ++block)
                benchmarkRenderer->renderPcm16(pcm.data(), kAudioFrames);

            for (int voice = 0; voice < voiceCount; ++voice) {
                queue.push({kNoteOff, channels[static_cast<size_t>(voice)],
                            notes[static_cast<size_t>(voice)], 0, 0.0f});
            }

            std::vector<double> renderMs;
            renderMs.reserve(measuredBlocks);
            unsigned long long checksum = 14695981039346656037ULL;
            long peak = 0;

            for (int block = 0; block < measuredBlocks; ++block) {
                const auto begin = std::chrono::steady_clock::now();
                benchmarkRenderer->renderPcm16(pcm.data(), kAudioFrames);
                const auto end = std::chrono::steady_clock::now();

                renderMs.push_back(
                    std::chrono::duration<double, std::milli>(end - begin).count());
                for (size_t sample = 0; sample < pcm.size(); ++sample) {
                    const long value = std::labs(static_cast<long>(pcm[sample]));
                    peak = std::max(peak, value);
                    checksum ^= static_cast<unsigned short>(pcm[sample]);
                    checksum *= 1099511628211ULL;
                }
            }

            std::sort(renderMs.begin(), renderMs.end());
            const double meanMs =
                std::accumulate(renderMs.begin(), renderMs.end(), 0.0) /
                double(renderMs.size());
            const auto percentile = [&renderMs](double q) {
                const size_t index = std::min(
                    renderMs.size() - 1,
                    static_cast<size_t>(std::ceil(q * double(renderMs.size()))) - 1);
                return renderMs[index];
            };
            const double maximumMs = renderMs.back();
            const double maxBudgetPercent = 100.0 * maximumMs / bufferBudgetMs;

            csv << voiceCount << ',' << kAudioRate << ',' << kAudioFrames << ','
                << measuredBlocks << ',' << bufferBudgetMs << ',' << meanMs << ','
                << percentile(0.50) << ',' << percentile(0.95) << ','
                << percentile(0.99) << ',' << maximumMs << ','
                << maxBudgetPercent << ',' << peak << ',' << checksum << '\n';
        }

        csv.flush();
        return csv.good();
    }

    static __declspec(noinline) bool runBufferBoundarySelfTest() {
        const std::array<int, 3> sampleRates = {44100, 48000, 96000};
        for (const int sampleRate : sampleRates) {
            std::fprintf(stderr, "[self-test] sample-rate=%d begin\n", sampleRate);
            std::fflush(stderr);
            std::vector<short> referencePcm;
            const int totalFrames = static_cast<int>(sampleRate * 0.75);

            // Every selectable output size is exercised through the exact same
            // renderer entry point. For a fixed sample rate, changing only the
            // host buffer boundaries must not alter one PCM sample.
            for (const int blockFrames : kAudioBufferOptions) {
                std::fprintf(stderr, "[self-test] buffer=%d begin\n", blockFrames);
                std::fflush(stderr);
                CommandQueue queue;
                auto testRenderer = std::make_unique<PianoRenderer>(queue);
                testRenderer->prepare(sampleRate, false);
                queue.push({kNoteOn, 0, 60, 100, 0.0f});

                std::array<short, kMaximumAudioFrames * 2> blockPcm {};
                std::vector<short> renderedPcm(static_cast<size_t>(totalFrames) * 2);
                long peak = 0;
                long earlyPeak = 0;
                long bodyPeak = 0;
                long tailPeak = 0;
                int rendered = 0;
                while (rendered < totalFrames) {
                    const int frames = std::min(blockFrames, totalFrames - rendered);
                    testRenderer->renderPcm16(blockPcm.data(), frames);
                    std::copy_n(blockPcm.data(), static_cast<size_t>(frames) * 2,
                                renderedPcm.data() + static_cast<size_t>(rendered) * 2);
                    for (int i = 0; i < frames * 2; ++i) {
                        const long value = std::labs(static_cast<long>(blockPcm[static_cast<size_t>(i)]));
                        peak = std::max(peak, value);
                        const double seconds = double(rendered + i / 2) / sampleRate;
                        if (seconds < 0.08)
                            earlyPeak = std::max(earlyPeak, value);
                        if (seconds >= 0.26 && seconds < 0.40)
                            bodyPeak = std::max(bodyPeak, value);
                        if (seconds >= 0.50 && seconds < 0.75)
                            tailPeak = std::max(tailPeak, value);
                    }
                    rendered += frames;
                }
                if (peak <= 10 || earlyPeak <= 1 || bodyPeak <= 1 || tailPeak <= 1)
                    return false;

                if (referencePcm.empty()) {
                    referencePcm = std::move(renderedPcm);
                } else if (renderedPcm != referencePcm) {
                    return false;
                }
            }
        }

        return true;
    }

    static __declspec(noinline) bool runParallelVoiceParitySelfTest() {
        // Compare the parallel renderer with its serial reference for dense chords.
        for (const int voiceCount : {16, 64, 128}) {
            std::fprintf(stderr, "[self-test] parallel parity voices=%d begin\n", voiceCount);
            std::fflush(stderr);
            auto serialQueue = std::make_unique<CommandQueue>();
            auto parallelQueue = std::make_unique<CommandQueue>();
            auto serialRenderer = std::make_unique<PianoRenderer>(*serialQueue);
            auto parallelRenderer = std::make_unique<PianoRenderer>(*parallelQueue);
            std::fprintf(stderr, "[self-test] before serial prepare\n");
            std::fflush(stderr);
            serialRenderer->prepare(48000.0, false);
            std::fprintf(stderr, "[self-test] after serial prepare\n");
            std::fflush(stderr);
            std::fprintf(stderr, "[self-test] before parallel prepare\n");
            std::fflush(stderr);
            parallelRenderer->prepare(48000.0, true);
            std::fprintf(stderr, "[self-test] after parallel prepare\n");
            std::fflush(stderr);
            std::fprintf(stderr, "[self-test] workers serial=%u parallel=%u\n",
                         serialRenderer->voiceWorkerCount(), parallelRenderer->voiceWorkerCount());
            std::fflush(stderr);
            serialRenderer->setParallelVoiceRenderingEnabled(false);
            parallelRenderer->setParallelVoiceRenderingEnabled(true);

            std::array<int, 128> notes {};
            std::array<int, 128> channels {};
            for (int voice = 0; voice < voiceCount; ++voice) {
                const int note = 21 + ((voice * 17) % 88);
                const int channel = voice % 16;
                const int velocity = 88 + (voice % 32);
                notes[static_cast<size_t>(voice)] = note;
                channels[static_cast<size_t>(voice)] = channel;
                serialQueue->push({kNoteOn, channel, note, velocity, 0.0f});
                parallelQueue->push({kNoteOn, channel, note, velocity, 0.0f});
            }

            std::array<short, kAudioFrames * 2> serialPcm {};
            std::array<short, kAudioFrames * 2> parallelPcm {};
            for (int block = 0; block < 3; ++block) {
                std::fprintf(stderr, "[self-test] held voices=%d block=%d\n", voiceCount, block);
                std::fflush(stderr);
                serialRenderer->renderPcm16(serialPcm.data(), kAudioFrames);
                parallelRenderer->renderPcm16(parallelPcm.data(), kAudioFrames);
                if (serialPcm != parallelPcm)
                    return false;
            }

            for (int voice = 0; voice < voiceCount; ++voice) {
                const int note = notes[static_cast<size_t>(voice)];
                const int channel = channels[static_cast<size_t>(voice)];
                serialQueue->push({kNoteOff, channel, note, 0, 0.0f});
                parallelQueue->push({kNoteOff, channel, note, 0, 0.0f});
            }
            for (int block = 0; block < 3; ++block) {
                std::fprintf(stderr, "[self-test] release voices=%d block=%d\n", voiceCount, block);
                std::fflush(stderr);
                serialRenderer->renderPcm16(serialPcm.data(), kAudioFrames);
                parallelRenderer->renderPcm16(parallelPcm.data(), kAudioFrames);
                if (serialPcm != parallelPcm)
                    return false;
            }
        }
        return true;
    }

    static bool runSelfTest() {
        std::fprintf(stderr, "[self-test] begin\n");
        std::fflush(stderr);
        if (!runBufferBoundarySelfTest()) {
            std::fprintf(stderr, "[self-test] buffer-boundary phase failed\n");
            std::fflush(stderr);
            return false;
        }
        if (!runParallelVoiceParitySelfTest()) {
            std::fprintf(stderr, "[self-test] serial/parallel PCM phase failed\n");
            std::fflush(stderr);
            return false;
        }
        std::fprintf(stderr, "[self-test] all phases passed\n");
        std::fflush(stderr);
        return true;
    }
private:
    CommandQueue commands;
    std::unique_ptr<PianoRenderer> renderer;
    HWND hwnd = nullptr;
    HWND midiCombo = nullptr;
    HWND audioOutputLabel = nullptr;
    HWND audioBackendCombo = nullptr;
    HWND audioDeviceLabel = nullptr;
    HWND audioDeviceCombo = nullptr;
    HWND audioBufferLabel = nullptr;
    HWND audioBufferCombo = nullptr;
    HWND audioApplyButton = nullptr;
    HWND audioRefreshButton = nullptr;
    HWND fxWindowButton = nullptr;
    HWND fxWindow = nullptr;
    HWND fxPowerCheck = nullptr;
    HWND fxResetButton = nullptr;
    HWND fxWindowStatusLabel = nullptr;
    std::array<HWND, 5> fxEffectTracks {};
    std::array<HWND, 5> fxEffectTitleLabels {};
    std::array<HWND, 5> fxEffectValueLabels {};
    std::array<std::atomic<int>, 5> fxEffectValues {};
    std::atomic<bool> fxEnabled {true};
    std::atomic<bool> fxSoundReady {false};
    std::atomic<bool> fxRuntimeFailed {false};
    std::atomic<std::uint64_t> fxProcessErrorCount {0};
    std::array<int, 5> fxAppliedValues {{-1, -1, -1, -1, -1}};
    bool fxAppliedPower = false;
    std::array<short, kMaximumAudioFrames * 2> fxOutputScratch {};
#if defined(FMVST_HAS_FXSOUND_DSP) && FMVST_HAS_FXSOUND_DSP
    std::unique_ptr<DfxDsp> fxDsp;
#endif
    HWND statusLabel = nullptr;
    HWND midiStatusLabel = nullptr;
    HWND diagnosticButton = nullptr;
    HFONT uiFont = nullptr;
    HFONT uiTitleFont = nullptr;
    HFONT uiSmallFont = nullptr;
    HBRUSH uiBackgroundBrush = nullptr;
    HBRUSH uiControlBrush = nullptr;
    HBRUSH uiCardBrush = nullptr;
    HBRUSH uiRaisedBrush = nullptr;
    HBRUSH uiKeyWhiteBrush = nullptr;
    HBRUSH uiKeyBlackBrush = nullptr;
    HBRUSH uiKeyActiveBrush = nullptr;
    HPEN uiKeyBorderPen = nullptr;
    HBRUSH uiLiveBrush = nullptr;
    HBRUSH uiIdleBrush = nullptr;
    HPEN uiBorderPen = nullptr;
    HPEN uiAccentPen = nullptr;
    UiPage currentPage = UiPage::Play;
    std::array<RECT, 128> keyboardKeyRects {};
    RECT cachedKeyboardArea {};
    int cachedKeyboardClientWidth = 0;
    int cachedKeyboardClientHeight = 0;
    HWND sustainTrack = nullptr;
    HWND sustainLabel = nullptr;
    HWND sustainValueLabel = nullptr;
    HWND softCheck = nullptr;
    HMIDIIN midiInput = nullptr;
    HWAVEOUT waveOut = nullptr;
    AudioBackend audioBackend = kAudioBackendWinMM;
    AudioBackend selectedAudioBackend = kAudioBackendWinMM;
    UINT audioDeviceId = WAVE_MAPPER;
    std::wstring audioDeviceName = L"Default Windows output";
    std::wstring audioEndpointId;
    int audioFramesPerBuffer = kAudioFrames;
    std::vector<UINT> audioDeviceIds;
    std::vector<std::wstring> audioEndpointIds;
    std::vector<std::wstring> audioDeviceNames;
    std::array<AudioBuffer, kAudioBufferCount> audioBuffers {};
    std::array<bool, kAudioBufferCount> audioBufferPrepared {};
    std::array<Slider, 5> sliderData {};
    std::vector<UINT> midiDeviceIds;
    std::array<bool, 128> computerHeldNotes {};
    std::atomic<bool> audioRunning {false};
    std::atomic<bool> audioPrimed {false};
    std::atomic<MMRESULT> audioError {MMSYSERR_NOERROR};
    std::atomic<long> wasapiError {E_PENDING};
    std::atomic<UINT32> wasapiActualBufferFrames {0};
    std::atomic<UINT16> wasapiFormatBits {0};
    std::atomic<bool> wasapiFormatFloat {false};

    std::atomic<HANDLE> audioWakeEvent {nullptr};
    HANDLE wasapiInitEvent = nullptr;
    std::atomic<std::uint32_t> completedBufferMask {0};
    std::array<std::atomic<bool>, kAudioBufferCount> bufferOnDevice {};
    std::array<std::atomic<std::uint64_t>, kAudioBufferCount> lastBufferCompletedTicks {};
    std::atomic<int> queuedBufferCount {0};
    std::atomic<int> minimumQueuedBufferCount {kAudioBufferCount};
    std::mutex waveOutMutex;
    std::thread audioWorker;
    std::thread wasapiWorker;
    win::WasapiLoopbackCapture wasapiLoopback;
    std::vector<short> automaticDiagnosticPcm;
    std::atomic<bool> automaticDiagnosticActive {false};
    std::atomic<bool> automaticDiagnosticLockout {false};
    bool automaticDiagnosticWaitingForLoopback = false;
    bool automaticDiagnosticLoopbackSaved = false;
    std::wstring automaticDiagnosticLoopbackEndpointId;
    std::atomic<bool> automaticDiagnosticFinished {false};
    std::atomic<std::uint32_t> automaticDiagnosticCapturedFrames {0};
    std::vector<AudioTimingSample> automaticDiagnosticRenderTicks;
    std::array<std::uint32_t, kAutomaticDiagnosticTargetFrames.size()>
        automaticDiagnosticEventActualFrames {};
    std::uint32_t automaticDiagnosticNextEvent = 0;
    std::uint32_t automaticDiagnosticBlockIndex = 0; // audio-worker owned while capture is active

    LARGE_INTEGER performanceFrequency {};
    std::array<std::atomic<std::uint64_t>, kAudioDiagnosticSampleCapacity> callbackDurationTicks {};
    std::array<std::uint64_t, kAudioDiagnosticSampleCapacity> workerRenderDurationTicks {};
    std::array<std::uint64_t, kAudioDiagnosticSampleCapacity> refillLatencyTicks {};
    std::atomic<std::uint64_t> callbackCount {0};
    std::atomic<std::uint32_t> callbackDurationSampleCount {0};
    std::atomic<std::uint64_t> callbackDurationOverflowCount {0};
    std::atomic<std::uint64_t> refillLatencyOverPeriodCount {0};
    std::uint32_t workerRenderSampleCount = 0;
    std::uint32_t workerRenderOverflowCount = 0;
    std::uint32_t refillLatencySampleCount = 0;
    std::uint32_t refillLatencyOverflowCount = 0;
    std::atomic<bool> mmcssRegistered {false};
    std::atomic<bool> mmcssPriorityApplied {false};
    bool audioSessionStarted = false;
    bool audioInitializationAttempted = false;
    bool diagnosticsWritten = false;
    int mouseHeldNote = -1;
};

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    const CpuRuntimeFeatures cpu = detectCpuRuntimeFeatures();
    if (!cpu.supportsAvx2Fma3()) {
        const bool automated = wcsstr(GetCommandLineW(), L"--benchmark") != nullptr
                            || wcsstr(GetCommandLineW(), L"--self-test") != nullptr;
        if (!automated) {
            MessageBoxW(nullptr,
                L"This Fmvst Piano build requires a CPU with AVX2 and FMA3, "
                L"plus Windows OS support for the AVX YMM register state. "
                L"The current processor/OS configuration does not meet this requirement.",
                L"Fmvst Piano - CPU feature check failed",
                MB_OK | MB_ICONERROR);
        }
        OutputDebugStringW(L"Fmvst Piano: AVX2/FMA3 runtime check failed.\n");
        return 5;
    }

    if (wcsstr(GetCommandLineW(), L"--benchmark") != nullptr)
        return App::runRenderBenchmark() && App::runReleaseTailBenchmark() ? 0 : 4;
    if (wcsstr(GetCommandLineW(), L"--self-test") != nullptr)
        return App::runSelfTest() ? 0 : 3;

    App app;
    return app.run(instance, showCommand);
}
