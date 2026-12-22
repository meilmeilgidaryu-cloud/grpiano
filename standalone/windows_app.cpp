// Native Windows standalone piano with WinMM audio/MIDI and a built-in piano keyboard.
// No third-party runtime or audio SDK is required.
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <commctrl.h>

#include "src/engine/Piano.h"
#include "src/dsp/Effects.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <cstdint>
#include <fstream>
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

constexpr wchar_t kWindowClass[] = L"FmvstPianoStandaloneWindow";
constexpr wchar_t kWindowTitle[] = L"Fmvst Piano";


constexpr int kAudioRate = 48000;
constexpr int kAudioFrames = 512;
constexpr int kAudioBufferCount = 3;
constexpr int kVoiceCount = 64;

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
        if (next == readIndex)
            readIndex = (readIndex + 1) % commands.size();
        commands[writeIndex] = command;
        writeIndex = next;
        LeaveCriticalSection(&lock);
    }

    bool pop(Command& command) {
        EnterCriticalSection(&lock);
        if (readIndex == writeIndex) {
            LeaveCriticalSection(&lock);
            return false;
        }
        command = commands[readIndex];
        readIndex = (readIndex + 1) % commands.size();
        LeaveCriticalSection(&lock);
        return true;
    }

private:
    CRITICAL_SECTION lock {};
    std::array<Command, 512> commands {};
    size_t readIndex = 0;
    size_t writeIndex = 0;
};

class PianoRenderer {
public:
    explicit PianoRenderer(CommandQueue& queue) : commandQueue(queue) {}

    void prepare(double sampleRate) {
        rate = sampleRate;
        for (auto& voice : voices)
            voice.prepare(rate);
        strings.prepare(rate, 1.7);
        reverb.prepare(rate, 2.4, 4200.0);
        sustain.fill(0.f);
        softPedal.fill(0.0f);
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
            // 64 voices separately for each of the 88 strings.
            float globalPedalLift = 0.f;
            for (float pedal : sustain)
                globalPedalLift = std::max(globalPedalLift, pedal);
            std::array<float, Sympathetic::kStrings> sympatheticLift {};
            sympatheticLift.fill(globalPedalLift);
            std::array<bool, Sympathetic::kStrings> sympatheticHeld {};

            for (auto& voice : voices) {
                if (!voice.active)
                    continue;
                float voiceLeft[kChunk] {};
                float voiceRight[kChunk] {};
                voice.render(voiceLeft, voiceRight, count);
                for (int i = 0; i < count; ++i) {
                    left[i] += voiceLeft[i] * 0.20f;
                    right[i] += voiceRight[i] * 0.20f;
                }

                // A voice may finish its tail during render(); only currently
                // active voices contribute, matching the former post-render scan.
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
    std::array<PianoVoice, kVoiceCount> voices {};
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
    std::array<short, kAudioFrames * 2> samples {};
};

struct Slider {
    int controlId = 0;
    int parameterId = 0;
    const wchar_t* title = L"";
    HWND track = nullptr;
    HWND valueLabel = nullptr;
    int defaultValue = 50;
};

class App {
public:
    App() : renderer(std::make_unique<PianoRenderer>(commands)) {
        sliderData = {{
            {2001, kBrightness, L"Brightness", nullptr, nullptr, 50},
            {2002, kWarmth, L"Warmth", nullptr, nullptr, 65},
            {2003, kResonance, L"String Resonance", nullptr, nullptr, 50},
            {2004, kRoom, L"Room", nullptr, nullptr, 45},
            {2005, kOutput, L"Output", nullptr, nullptr, 80}
        }};
    }

    ~App() {
        stopMidi();
        stopAudio();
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

        hwnd = CreateWindowExW(
            0, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, 1160, 740,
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

private:
    LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
            case WM_CREATE:
                initializeUi();
                renderer->prepare(kAudioRate);
                startAudio();
                refreshMidiDevices();
                SetTimer(hwnd, 1, 250, nullptr);
                return 0;

            case WM_ERASEBKGND:
                return 1;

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
                handleMouseDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;

            case WM_LBUTTONUP:
                handleMouseUp();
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
                if (audioError.load() != MMSYSERR_NOERROR) {
                    setStatus(L"Audio output stopped. Close and reopen the app.");
                } else if (audioPrimed.exchange(false)) {
                    setStatus(L"Audio ready  |  Windows waveOut 48 kHz stereo");
                }
                return 0;

            case WM_GETMINMAXINFO: {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                info->ptMinTrackSize.x = 980;
                info->ptMinTrackSize.y = 730;
                return 0;
            }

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

    void initializeUi() {
        INITCOMMONCONTROLSEX controls {};
        controls.dwSize = sizeof(controls);
        controls.dwICC = ICC_BAR_CLASSES;
        InitCommonControlsEx(&controls);

        HFONT font = reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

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

        makeChild(0, L"STATIC", L"MIDI INPUT", SS_LEFT, 24, 28, 105, 24, 2100);
        midiCombo = makeChild(0, WC_COMBOBOXW, L"",
            CBS_DROPDOWNLIST | CBS_HASSTRINGS | WS_VSCROLL,
            130, 22, 330, 220, 2101);
        statusLabel = makeChild(0, L"STATIC", L"Starting audio output...",
            SS_LEFT, 485, 27, 590, 24, 2102);

        for (size_t i = 0; i < sliderData.size(); ++i) {
            Slider& slider = sliderData[i];
            const int y = 190 + static_cast<int>(i) * 53;
            slider.valueLabel = makeChild(0, L"STATIC", L"",
                SS_RIGHT, 1000, y, 70, 22, slider.controlId + 100);
            makeChild(0, L"STATIC", slider.title, SS_LEFT, 690, y, 285, 22,
                slider.controlId + 200);
            slider.track = makeChild(0, TRACKBAR_CLASSW, L"",
                TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
                690, y + 22, 380, 29, slider.controlId);
            SendMessageW(slider.track, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(slider.track, TBM_SETPOS, TRUE, slider.defaultValue);
            SendMessageW(slider.track, TBM_SETLINESIZE, 0, 1);
            SendMessageW(slider.track, TBM_SETPAGESIZE, 0, 10);
            updateSliderLabel(slider);
            commands.push({kSetParameter, 0, slider.parameterId, 0,
                           slider.defaultValue / 100.0f});
        }

        makeChild(0, L"STATIC", L"Sustain depth", SS_LEFT,
            690, 463, 150, 22, 2204);
        sustainValueLabel = makeChild(0, L"STATIC", L"0%",
            SS_RIGHT, 890, 463, 50, 22, 2205);
        sustainTrack = makeChild(0, TRACKBAR_CLASSW, L"",
            TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
            690, 484, 195, 28, 2201);
        SendMessageW(sustainTrack, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(sustainTrack, TBM_SETPOS, TRUE, 0);
        SendMessageW(sustainTrack, TBM_SETLINESIZE, 0, 1);
        SendMessageW(sustainTrack, TBM_SETPAGESIZE, 0, 10);
        softCheck = makeChild(0, L"BUTTON", L"Soft pedal",
            BS_AUTOCHECKBOX | WS_TABSTOP, 955, 466, 130, 28, 2202);

        SetFocus(hwnd);
    }

    void setStatus(const wchar_t* text) {
        if (statusLabel != nullptr)
            SetWindowTextW(statusLabel, text);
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

    void setSustainDepth(int depth) {
        const int value = std::clamp(depth, 0, 100);
        if (sustainTrack != nullptr)
            SendMessageW(sustainTrack, TBM_SETPOS, TRUE, value);
        updateSustainLabel();
        commands.push({kControlChange, 0, 64,
                       static_cast<int>(std::lround(value * 127.0 / 100.0)), 0.0f});
    }

    void handleSlider(HWND track) {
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
        if (id == 2101 && notification == CBN_SELCHANGE) {
            changeMidiDevice();
        } else if (id == 2202 && notification == BN_CLICKED) {
            const bool down = SendMessageW(softCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
            commands.push({kControlChange, 0, 67, down ? 127 : 0, 0.0f});
        }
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
            setStatus(L"Audio ready  |  No MIDI input device found");
        }
    }

    void changeMidiDevice() {
        stopMidi();
        const LRESULT selection = SendMessageW(midiCombo, CB_GETCURSEL, 0, 0);
        if (selection <= 0) {
            setStatus(L"Audio ready  |  Use the on-screen or computer keyboard");
            return;
        }

        const DWORD_PTR device = static_cast<DWORD_PTR>(
            SendMessageW(midiCombo, CB_GETITEMDATA, static_cast<WPARAM>(selection), 0));
        const MMRESULT openResult = midiInOpen(&midiInput, static_cast<UINT>(device),
            reinterpret_cast<DWORD_PTR>(midiCallback), reinterpret_cast<DWORD_PTR>(this),
            CALLBACK_FUNCTION);
        if (openResult != MMSYSERR_NOERROR) {
            midiInput = nullptr;
            setStatus(L"Could not open the selected MIDI input");
            return;
        }
        const MMRESULT startResult = midiInStart(midiInput);
        if (startResult != MMSYSERR_NOERROR) {
            midiInClose(midiInput);
            midiInput = nullptr;
            setStatus(L"Could not start the selected MIDI input");
            return;
        }
        setStatus(L"Audio ready  |  MIDI input connected");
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
        if (self == nullptr)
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

    void startAudio() {
        audioWakeEvent.store(CreateEventW(nullptr, FALSE, FALSE, nullptr),
                             std::memory_order_release);
        if (audioWakeEvent.load(std::memory_order_acquire) == nullptr) {
            audioError.store(MMSYSERR_NOMEM);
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

        const MMRESULT openResult = waveOutOpen(&waveOut, WAVE_MAPPER, &format,
            reinterpret_cast<DWORD_PTR>(waveOutCallback),
            reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION);
        if (openResult != MMSYSERR_NOERROR) {
            waveOut = nullptr;
            audioError.store(openResult);
            stopAudio();
            setStatus(L"Could not open Windows audio output");
            return;
        }

        audioBufferPrepared.fill(false);
        completedBufferMask.store(0, std::memory_order_release);
        audioPrimed.store(false, std::memory_order_release);

        for (size_t i = 0; i < audioBuffers.size(); ++i) {
            auto& buffer = audioBuffers[i];
            buffer.header = {};
            buffer.header.lpData = reinterpret_cast<LPSTR>(buffer.samples.data());
            buffer.header.dwBufferLength = static_cast<DWORD>(sizeof(buffer.samples));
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
        setStatus(L"Audio starting  |  Windows waveOut 48 kHz stereo");
    }

    static void CALLBACK waveOutCallback(HWAVEOUT, UINT message, DWORD_PTR instance,
                                         DWORD_PTR parameter1, DWORD_PTR) {
        if (message != WOM_DONE)
            return;
        auto* self = reinterpret_cast<App*>(instance);
        if (self != nullptr)
            self->onAudioBufferDone(reinterpret_cast<WAVEHDR*>(parameter1));
    }

    void onAudioBufferDone(WAVEHDR* header) {
        if (!audioRunning.load(std::memory_order_acquire) || header == nullptr)
            return;

        for (size_t i = 0; i < audioBuffers.size(); ++i) {
            if (&audioBuffers[i].header != header)
                continue;

            completedBufferMask.fetch_or(
                static_cast<std::uint32_t>(1u << i), std::memory_order_release);
            HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
            if (wakeEvent != nullptr)
                SetEvent(wakeEvent);
            return;
        }
    }

    bool queueAudioBuffer(AudioBuffer& buffer) {
        std::lock_guard<std::mutex> lock(waveOutMutex);
        if (!audioRunning.load(std::memory_order_acquire) || waveOut == nullptr)
            return false;

        const MMRESULT result = waveOutWrite(waveOut, &buffer.header, sizeof(buffer.header));
        if (result != MMSYSERR_NOERROR) {
            audioError.store(result, std::memory_order_release);
            audioRunning.store(false, std::memory_order_release);
            HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
            if (wakeEvent != nullptr)
                SetEvent(wakeEvent);
            return false;
        }
        return true;
    }

    void audioRenderWorker() {
        // Prime every buffer before starting playback. This prevents the first
        // buffer from reaching the device while the other buffers are rendered.
        for (auto& buffer : audioBuffers) {
            if (!audioRunning.load(std::memory_order_acquire))
                return;
            renderer->renderPcm16(buffer.samples.data(), kAudioFrames);
        }

        for (auto& buffer : audioBuffers) {
            if (!audioRunning.load(std::memory_order_acquire))
                return;
            if (!queueAudioBuffer(buffer))
                return;
        }
        audioPrimed.store(true, std::memory_order_release);

        while (audioRunning.load(std::memory_order_acquire)) {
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
                auto& buffer = audioBuffers[index];
                renderer->renderPcm16(buffer.samples.data(), kAudioFrames);
                if (!audioRunning.load(std::memory_order_acquire))
                    break;
                if (!queueAudioBuffer(buffer))
                    return;
            }
        }
    }

    void stopAudio() {
        audioRunning.store(false, std::memory_order_release);
        audioPrimed.store(false, std::memory_order_release);

        HANDLE wakeEvent = audioWakeEvent.load(std::memory_order_acquire);
        if (wakeEvent != nullptr)
            SetEvent(wakeEvent);

        // Serialize device reset/close against the worker's short waveOutWrite
        // section, but never hold this lock while rendering audio.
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

        {
            std::lock_guard<std::mutex> lock(waveOutMutex);
            if (waveOut != nullptr) {
                bool allHeadersUnprepared = true;
                for (size_t i = 0; i < audioBuffers.size(); ++i) {
                    if (!audioBufferPrepared[i])
                        continue;
                    const MMRESULT result = waveOutUnprepareHeader(
                        waveOut, &audioBuffers[i].header, sizeof(WAVEHDR));
                    if (result == MMSYSERR_NOERROR) {
                        audioBufferPrepared[i] = false;
                    } else {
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

        // Keep the event alive until the waveOut handle has closed; a callback
        // already in flight may have loaded the event immediately before stop.
        if (waveOut == nullptr) {
            HANDLE eventToClose = audioWakeEvent.exchange(nullptr, std::memory_order_acq_rel);
            if (eventToClose != nullptr)
                CloseHandle(eventToClose);
        }
        completedBufferMask.store(0, std::memory_order_release);
    }

    void paint() {
        PAINTSTRUCT ps {};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client {};
        GetClientRect(hwnd, &client);

        HBRUSH background = CreateSolidBrush(RGB(22, 25, 31));
        FillRect(dc, &client, background);
        DeleteObject(background);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(238, 241, 245));

        RECT heading {24, 78, 640, 116};
        HFONT large = CreateFontW(30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, large);
        DrawTextW(dc, L"Fmvst Piano", -1, &heading, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldFont);
        DeleteObject(large);

        SetTextColor(dc, RGB(165, 176, 190));
        RECT tagline {24, 113, 635, 151};
        DrawTextW(dc, L"Measured piano engine  |  88-key range  |  48 kHz stereo",
                  -1, &tagline, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        RECT instructions {24, 145, 640, 178};
        DrawTextW(dc, L"Click keys or use MIDI / computer keyboard. Space = full sustain.",
                  -1, &instructions, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        drawPianoKeyboard(dc, client);
        EndPaint(hwnd, &ps);
    }

    static bool isWhiteKey(int note) {
        const int pitchClass = note % 12;
        return pitchClass == 0 || pitchClass == 2 || pitchClass == 4 ||
               pitchClass == 5 || pitchClass == 7 || pitchClass == 9 ||
               pitchClass == 11;
    }

    int whiteKeyCount() const {
        int count = 0;
        for (int note = 21; note <= 108; ++note)
            if (isWhiteKey(note))
                ++count;
        return count;
    }

    RECT keyboardArea(const RECT& client) const {
        const LONG bottom = client.bottom - 16;
        return RECT{24, bottom - 140, client.right - 24, bottom};
    }

    RECT noteRect(int note, const RECT& keyboard) const {
        const int totalWhite = whiteKeyCount();
        const double whiteWidth = static_cast<double>(keyboard.right - keyboard.left) / totalWhite;
        int whiteBefore = 0;
        if (isWhiteKey(note)) {
            for (int n = 21; n < note; ++n)
                if (isWhiteKey(n))
                    ++whiteBefore;
            const LONG left = keyboard.left + static_cast<LONG>(whiteBefore * whiteWidth);
            const LONG right = keyboard.left + static_cast<LONG>((whiteBefore + 1) * whiteWidth);
            return RECT{left, keyboard.top, right, keyboard.bottom};
        }

        for (int n = 21; n < note; ++n)
            if (isWhiteKey(n))
                ++whiteBefore;
        const double center = keyboard.left + (whiteBefore - 0.02) * whiteWidth;
        const LONG width = static_cast<LONG>(whiteWidth * 0.62);
        const LONG left = static_cast<LONG>(center - width * 0.5);
        const LONG right = left + width;
        return RECT{left, keyboard.top, right, keyboard.top +
                    static_cast<LONG>((keyboard.bottom - keyboard.top) * 0.62)};
    }

    void drawPianoKeyboard(HDC dc, const RECT& client) {
        const RECT keyboard = keyboardArea(client);
        HBRUSH whiteBrush = CreateSolidBrush(RGB(242, 243, 245));
        HBRUSH blackBrush = CreateSolidBrush(RGB(30, 33, 39));
        HBRUSH activeBrush = CreateSolidBrush(RGB(120, 176, 225));
        HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(110, 119, 130));
        HGDIOBJ oldPen = SelectObject(dc, borderPen);

        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            FillRect(dc, &rect, computerHeldNotes[static_cast<size_t>(note)] ||
                mouseHeldNote == note ? activeBrush : whiteBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }
        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            FillRect(dc, &rect, computerHeldNotes[static_cast<size_t>(note)] ||
                mouseHeldNote == note ? activeBrush : blackBrush);
            Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
        }

        SelectObject(dc, oldPen);
        DeleteObject(borderPen);
        DeleteObject(whiteBrush);
        DeleteObject(blackBrush);
        DeleteObject(activeBrush);

        SetTextColor(dc, RGB(167, 178, 192));
        RECT label {keyboard.left, keyboard.bottom + 7, keyboard.right, keyboard.bottom + 28};
        DrawTextW(dc, L"A0                                              C4                                               C8",
                  -1, &label, DT_LEFT | DT_SINGLELINE);
    }

    int hitTestPiano(int x, int y) const {
        RECT client {};
        GetClientRect(hwnd, &client);
        const RECT keyboard = keyboardArea(client);
        if (x < keyboard.left || x >= keyboard.right ||
            y < keyboard.top || y >= keyboard.bottom)
            return -1;

        for (int note = 21; note <= 108; ++note) {
            if (isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            if (PtInRect(&rect, POINT{x, y}))
                return note;
        }
        for (int note = 21; note <= 108; ++note) {
            if (!isWhiteKey(note))
                continue;
            const RECT rect = noteRect(note, keyboard);
            if (PtInRect(&rect, POINT{x, y}))
                return note;
        }
        return -1;
    }

    void handleMouseDown(int x, int y) {
        const int note = hitTestPiano(x, y);
        if (note < 0)
            return;
        SetCapture(hwnd);
        mouseHeldNote = note;
        commands.push({kNoteOn, 0, note, 100, 0.0f});
        InvalidateRect(hwnd, nullptr, FALSE);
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
            if (hwnd != nullptr)
                InvalidateRect(hwnd, nullptr, FALSE);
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
        if (key == VK_SPACE && (flags & (1LL << 30)) == 0) {
            setSustainDepth(100);
            return;
        }
        const int note = computerKeyNote(key);
        if (note < 21 || note > 108 || computerHeldNotes[static_cast<size_t>(note)])
            return;
        computerHeldNotes[static_cast<size_t>(note)] = true;
        commands.push({kNoteOn, 0, note, 92, 0.0f});
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void handleKeyUp(WPARAM key) {
        if (key == VK_SPACE) {
            setSustainDepth(0);
            return;
        }
        const int note = computerKeyNote(key);
        if (note < 21 || note > 108 || !computerHeldNotes[static_cast<size_t>(note)])
            return;
        computerHeldNotes[static_cast<size_t>(note)] = false;
        commands.push({kNoteOff, 0, note, 0, 0.0f});
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void releaseComputerKeys() {
        for (int note = 21; note <= 108; ++note) {
            if (computerHeldNotes[static_cast<size_t>(note)]) {
                computerHeldNotes[static_cast<size_t>(note)] = false;
                commands.push({kNoteOff, 0, note, 0, 0.0f});
            }
        }
        setSustainDepth(0);
        InvalidateRect(hwnd, nullptr, FALSE);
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

        constexpr int warmupBlocks = 4;
        constexpr int measuredBlocks = 24;
        const double bufferBudgetMs =
            1000.0 * double(kAudioFrames) / double(kAudioRate);
        const std::array<int, 5> voiceCounts = {1, 16, 32, 48, 64};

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

    static bool runSelfTest() {
        const std::array<int, 3> sampleRates = {44100, 48000, 96000};
        for (const int sampleRate : sampleRates) {
            CommandQueue queue;
            auto testRenderer = std::make_unique<PianoRenderer>(queue);
            testRenderer->prepare(sampleRate);
            queue.push({kNoteOn, 0, 60, 100, 0.0f});

            std::array<short, 256 * 2> pcm {};
            long peak = 0;
            long earlyPeak = 0;
            long bodyPeak = 0;
            long tailPeak = 0;
            const int totalFrames = static_cast<int>(sampleRate * 0.75);
            int rendered = 0;
            while (rendered < totalFrames) {
                const int frames = std::min<int>(256, totalFrames - rendered);
                testRenderer->renderPcm16(pcm.data(), frames);
                for (int i = 0; i < frames * 2; ++i) {
                    const long value = std::labs(static_cast<long>(pcm[static_cast<size_t>(i)]));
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
        }
        return true;
    }
private:
    CommandQueue commands;
    std::unique_ptr<PianoRenderer> renderer;
    HWND hwnd = nullptr;
    HWND midiCombo = nullptr;
    HWND statusLabel = nullptr;
    HWND sustainTrack = nullptr;
    HWND sustainValueLabel = nullptr;
    HWND softCheck = nullptr;
    HMIDIIN midiInput = nullptr;
    HWAVEOUT waveOut = nullptr;
    std::array<AudioBuffer, kAudioBufferCount> audioBuffers {};
    std::array<bool, kAudioBufferCount> audioBufferPrepared {};
    std::array<Slider, 5> sliderData {};
    std::vector<UINT> midiDeviceIds;
    std::array<bool, 128> computerHeldNotes {};
    std::atomic<bool> audioRunning {false};
    std::atomic<bool> audioPrimed {false};
    std::atomic<MMRESULT> audioError {MMSYSERR_NOERROR};
    std::atomic<HANDLE> audioWakeEvent {nullptr};
    std::atomic<std::uint32_t> completedBufferMask {0};
    std::mutex waveOutMutex;
    std::thread audioWorker;
    int mouseHeldNote = -1;
};

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    if (wcsstr(GetCommandLineW(), L"--benchmark") != nullptr)
        return App::runRenderBenchmark() ? 0 : 4;
    if (wcsstr(GetCommandLineW(), L"--self-test") != nullptr)
        return App::runSelfTest() ? 0 : 3;

    App app;
    return app.run(instance, showCommand);
}
