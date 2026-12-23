// Shared-mode WASAPI loopback capture for standalone diagnostics.
// Captures the Windows audio-engine mix at the default render endpoint.
#pragma once
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fmvst::win {
template <class T>
class ScopedCom final {
public:
    ~ScopedCom() { reset(); }
    T** put() { reset(); return &value; }
    T* operator->() const { return value; }
private:
    T* value = nullptr;
    void reset() { if (value) { value->Release(); value = nullptr; } }
};

class WasapiLoopbackCapture final {
public:
    ~WasapiLoopbackCapture() { stop(); }
    WasapiLoopbackCapture() = default;
    WasapiLoopbackCapture(const WasapiLoopbackCapture&) = delete;
    WasapiLoopbackCapture& operator=(const WasapiLoopbackCapture&) = delete;

    bool start(double durationSeconds, std::wstring endpointId = {}) {
        stop();
        bytes.clear();
        formatBytes.clear();
        frames.store(0, std::memory_order_relaxed);
        error.store(S_OK, std::memory_order_relaxed);
        captureReady.store(false, std::memory_order_relaxed);
        captureFinished.store(false, std::memory_order_relaxed);
        captureSucceeded.store(false, std::memory_order_relaxed);
        stopRequested.store(false, std::memory_order_release);
        durationSeconds = std::clamp(durationSeconds, 1.0, 30.0);
        try {
            worker = std::thread(&WasapiLoopbackCapture::run, this,
                                 durationSeconds, std::move(endpointId));
            return true;
        } catch (...) {
            error.store(E_OUTOFMEMORY, std::memory_order_release);
            captureFinished.store(true, std::memory_order_release);
            return false;
        }
    }

    void stop() {
        stopRequested.store(true, std::memory_order_release);
        if (worker.joinable())
            worker.join();
    }

    bool ready() const { return captureReady.load(std::memory_order_acquire); }
    bool finished() const { return captureFinished.load(std::memory_order_acquire); }
    bool succeeded() const { return captureSucceeded.load(std::memory_order_acquire); }
    HRESULT result() const { return static_cast<HRESULT>(error.load(std::memory_order_acquire)); }
    std::uint64_t capturedFrames() const { return frames.load(std::memory_order_acquire); }
    const std::vector<std::uint8_t>& capturedBytes() const { return bytes; }
    const std::vector<std::uint8_t>& waveFormatBytes() const { return formatBytes; }

private:
    void finish(HRESULT result, bool succeeded) {
        error.store(result, std::memory_order_release);
        captureSucceeded.store(succeeded, std::memory_order_release);
        captureReady.store(false, std::memory_order_release);
        captureFinished.store(true, std::memory_order_release);
    }

    void run(double durationSeconds, std::wstring endpointId) {
        const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(comResult)) {
            finish(comResult, false);
            return;
        }

        HRESULT result = S_OK;
        bool succeeded = false;
        {
            ScopedCom<IMMDeviceEnumerator> enumerator;
            ScopedCom<IMMDevice> device;
            ScopedCom<IAudioClient> audioClient;
            ScopedCom<IAudioCaptureClient> captureClient;
            WAVEFORMATEX* mixFormat = nullptr;

            result = CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator),
                reinterpret_cast<void**>(enumerator.put()));
            if (SUCCEEDED(result)) {
                result = endpointId.empty()
                    ? enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, device.put())
                    : enumerator->GetDevice(endpointId.c_str(), device.put());
            }
            if (SUCCEEDED(result))
                result = device->Activate(
                    __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(audioClient.put()));
            if (SUCCEEDED(result))
                result = audioClient->GetMixFormat(&mixFormat);
            if (SUCCEEDED(result) && mixFormat == nullptr)
                result = E_POINTER;

            if (SUCCEEDED(result)) {
                if (mixFormat->nSamplesPerSec == 0 || mixFormat->nBlockAlign == 0 ||
                    mixFormat->nChannels == 0 || mixFormat->wBitsPerSample == 0 ||
                    mixFormat->cbSize > 256) {
                    result = AUDCLNT_E_UNSUPPORTED_FORMAT;
                } else {
                    const std::size_t length =
                        sizeof(WAVEFORMATEX) + static_cast<std::size_t>(mixFormat->cbSize);
                    try {
                        formatBytes.resize(length);
                        std::memcpy(formatBytes.data(), mixFormat, length);
                    } catch (...) {
                        result = E_OUTOFMEMORY;
                    }
                }
            }

            const std::uint64_t targetFrames = SUCCEEDED(result)
                ? static_cast<std::uint64_t>(
                    static_cast<double>(mixFormat->nSamplesPerSec) * durationSeconds)
                : 0;

            if (SUCCEEDED(result)) {
                result = audioClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_LOOPBACK,
                    10000000, // one-second shared endpoint buffer
                    0, mixFormat, nullptr);
            }
            if (SUCCEEDED(result))
                result = audioClient->GetService(
                    __uuidof(IAudioCaptureClient),
                    reinterpret_cast<void**>(captureClient.put()));

            std::uint32_t blockAlign = 0;
            if (SUCCEEDED(result)) {
                WAVEFORMATEX copiedFormat {};
                std::memcpy(&copiedFormat, formatBytes.data(), sizeof(copiedFormat));
                blockAlign = copiedFormat.nBlockAlign;
                const std::uint64_t byteCapacity = targetFrames * blockAlign;
                if (byteCapacity > static_cast<std::uint64_t>(SIZE_MAX)) {
                    result = E_OUTOFMEMORY;
                } else {
                    try {
                        bytes.assign(static_cast<std::size_t>(byteCapacity), 0);
                    } catch (...) {
                        result = E_OUTOFMEMORY;
                    }
                }
            }

            if (mixFormat != nullptr) {
                CoTaskMemFree(mixFormat);
                mixFormat = nullptr;
            }
            if (SUCCEEDED(result))
                result = audioClient->Start();

            if (SUCCEEDED(result)) {
                captureReady.store(true, std::memory_order_release);
                std::uint64_t captured = 0;
                while (!stopRequested.load(std::memory_order_acquire) &&
                       captured < targetFrames) {
                    UINT32 packetFrames = 0;
                    result = captureClient->GetNextPacketSize(&packetFrames);
                    if (FAILED(result))
                        break;
                    if (packetFrames == 0) {
                        Sleep(2);
                        continue;
                    }

                    while (packetFrames > 0 &&
                           !stopRequested.load(std::memory_order_acquire) &&
                           captured < targetFrames) {
                        BYTE* packet = nullptr;
                        UINT32 packetFrameCount = 0;
                        DWORD flags = 0;
                        UINT64 devicePosition = 0;
                        UINT64 qpcPosition = 0;
                        result = captureClient->GetBuffer(
                            &packet, &packetFrameCount, &flags,
                            &devicePosition, &qpcPosition);
                        if (FAILED(result))
                            break;

                        const std::uint64_t copyFrames = std::min<std::uint64_t>(
                            packetFrameCount, targetFrames - captured);
                        const std::uint64_t copyBytes = copyFrames * blockAlign;
                        const std::size_t destination =
                            static_cast<std::size_t>(captured * blockAlign);
                        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) {
                            std::memset(bytes.data() + destination, 0,
                                        static_cast<std::size_t>(copyBytes));
                        } else if (packet != nullptr) {
                            std::memcpy(bytes.data() + destination, packet,
                                        static_cast<std::size_t>(copyBytes));
                        } else {
                            result = E_POINTER;
                        }

                        const HRESULT releaseResult =
                            captureClient->ReleaseBuffer(packetFrameCount);
                        if (SUCCEEDED(result) && FAILED(releaseResult))
                            result = releaseResult;
                        if (FAILED(result))
                            break;

                        captured += copyFrames;
                        frames.store(captured, std::memory_order_release);
                        result = captureClient->GetNextPacketSize(&packetFrames);
                        if (FAILED(result))
                            break;
                    }
                    if (FAILED(result))
                        break;
                }

                const HRESULT stopResult = audioClient->Stop();
                if (SUCCEEDED(result) && FAILED(stopResult))
                    result = stopResult;

                if (SUCCEEDED(result) && captured >= targetFrames) {
                    bytes.resize(static_cast<std::size_t>(captured * blockAlign));
                    succeeded = true;
                } else if (SUCCEEDED(result) &&
                           stopRequested.load(std::memory_order_acquire)) {
                    result = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                }
            }
        }
        CoUninitialize();
        finish(result, succeeded);
    }

    std::atomic<bool> stopRequested {false};
    std::atomic<bool> captureReady {false};
    std::atomic<bool> captureFinished {false};
    std::atomic<bool> captureSucceeded {false};
    std::atomic<long> error {S_OK};
    std::atomic<std::uint64_t> frames {0};
    std::thread worker;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> formatBytes;
};
} // namespace fmvst::win
