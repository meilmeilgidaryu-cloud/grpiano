// Event-driven WASAPI render stream for the native Windows standalone app.
// The renderer remains PCM16 internally; this class converts to the selected
// endpoint's accepted 48 kHz stereo PCM/float format.
#pragma once

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <ksmedia.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>

namespace fmvst::win {

template <class T>
class WasapiComPtr final {
public:
    WasapiComPtr() = default;
    ~WasapiComPtr() { reset(); }
    WasapiComPtr(const WasapiComPtr&) = delete;
    WasapiComPtr& operator=(const WasapiComPtr&) = delete;
    T** put() { reset(); return &value_; }
    T* get() const { return value_; }
    T* operator->() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }
    void reset() {
        if (value_ != nullptr) {
            value_->Release();
            value_ = nullptr;
        }
    }
private:
    T* value_ = nullptr;
};

class WasapiRenderOutput final {
public:
    WasapiRenderOutput() = default;
    ~WasapiRenderOutput() { close(); }
    WasapiRenderOutput(const WasapiRenderOutput&) = delete;
    WasapiRenderOutput& operator=(const WasapiRenderOutput&) = delete;

    HRESULT open(const std::wstring& endpointId, bool exclusive,
                 UINT32 requestedFrames, UINT32 sampleRate = 48000) {
        close();
        exclusive_ = exclusive;
        sampleRate_ = sampleRate;

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
            CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(enumerator_.put()));
        if (FAILED(hr))
            return lastError_ = hr;

        if (endpointId.empty()) {
            hr = enumerator_->GetDefaultAudioEndpoint(eRender, eMultimedia, device_.put());
        } else {
            hr = enumerator_->GetDevice(endpointId.c_str(), device_.put());
        }
        if (FAILED(hr))
            return lastError_ = hr;

        hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(audioClient_.put()));
        if (FAILED(hr))
            return lastError_ = hr;

        hr = chooseFormat(sampleRate);
        if (FAILED(hr))
            return lastError_ = hr;

        REFERENCE_TIME requestedDuration = std::max<REFERENCE_TIME>(
            10000, static_cast<REFERENCE_TIME>(
                (10000000.0 * static_cast<double>(requestedFrames) / sampleRate) *
                (exclusive ? 1.0 : 2.0)));
        const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (exclusive) {
            hr = audioClient_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, flags,
                requestedDuration, requestedDuration, format(), nullptr);
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                // Exclusive event-driven streams can require a hardware-aligned
                // packet size. Query the aligned frame count from the failed
                // client, release it, then initialize a fresh IAudioClient.
                UINT32 alignedFrames = 0;
                const HRESULT sizeResult = audioClient_->GetBufferSize(&alignedFrames);
                if (FAILED(sizeResult) || alignedFrames == 0)
                    return lastError_ = FAILED(sizeResult)
                        ? sizeResult : AUDCLNT_E_BUFFER_SIZE_ERROR;
                audioClient_.reset();
                hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(audioClient_.put()));
                if (FAILED(hr))
                    return lastError_ = hr;
                requestedDuration = static_cast<REFERENCE_TIME>(
                    (10000000.0 * static_cast<double>(alignedFrames) / sampleRate) + 0.5);
                hr = audioClient_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, flags,
                    requestedDuration, requestedDuration, format(), nullptr);
            }
        } else {
            // Event-driven shared-mode clients must request the engine-managed
            // minimum buffer with both duration arguments set to zero. The
            // actual endpoint packet size is read back with GetBufferSize().
            hr = audioClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                0, 0, format(), nullptr);
        }
        if (FAILED(hr))
            return lastError_ = hr;

        hr = audioClient_->GetBufferSize(&bufferFrames_);
        if (FAILED(hr) || bufferFrames_ == 0)
            return lastError_ = FAILED(hr) ? hr : AUDCLNT_E_BUFFER_SIZE_ERROR;

        hr = audioClient_->GetService(__uuidof(IAudioRenderClient),
            reinterpret_cast<void**>(renderClient_.put()));
        if (FAILED(hr))
            return lastError_ = hr;

        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event_ == nullptr)
            return lastError_ = HRESULT_FROM_WIN32(GetLastError());

        hr = audioClient_->SetEventHandle(event_);
        if (FAILED(hr)) {
            close();
            return lastError_ = hr;
        }

        lastError_ = S_OK;
        return S_OK;
    }

    HRESULT start() {
        if (!audioClient_)
            return lastError_ = E_UNEXPECTED;
        const HRESULT hr = audioClient_->Start();
        if (FAILED(hr))
            return lastError_ = hr;
        started_ = true;
        return lastError_ = S_OK;
    }

    HRESULT stop() {
        if (!audioClient_ || !started_)
            return S_OK;
        started_ = false;
        const HRESULT hr = audioClient_->Stop();
        if (FAILED(hr))
            lastError_ = hr;
        return hr;
    }

    void close() {
        stop();
        renderClient_.reset();
        audioClient_.reset();
        device_.reset();
        enumerator_.reset();
        if (event_ != nullptr) {
            CloseHandle(event_);
            event_ = nullptr;
        }
        bufferFrames_ = 0;
    }

    HRESULT wait(DWORD timeoutMs = 2000) const {
        if (event_ == nullptr)
            return E_HANDLE;
        const DWORD result = WaitForSingleObject(event_, timeoutMs);
        if (result == WAIT_OBJECT_0)
            return S_OK;
        if (result == WAIT_TIMEOUT)
            return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        return HRESULT_FROM_WIN32(GetLastError());
    }

    HRESULT currentPadding(UINT32& padding) const {
        padding = 0;
        if (!audioClient_)
            return E_UNEXPECTED;
        return audioClient_->GetCurrentPadding(&padding);
    }

    HRESULT getBuffer(UINT32 frames, BYTE** data) {
        if (!renderClient_)
            return E_UNEXPECTED;
        return renderClient_->GetBuffer(frames, data);
    }

    HRESULT releaseBuffer(UINT32 frames, DWORD flags = 0) {
        if (!renderClient_)
            return E_UNEXPECTED;
        return renderClient_->ReleaseBuffer(frames, flags);
    }

    HANDLE eventHandle() const { return event_; }
    UINT32 bufferFrames() const { return bufferFrames_; }
    UINT32 sampleRate() const { return sampleRate_; }
    UINT16 channels() const { return format_ != nullptr ? format_->nChannels : 0; }
    UINT16 bitsPerSample() const { return format_ != nullptr ? format_->wBitsPerSample : 0; }
    UINT16 blockAlign() const { return format_ != nullptr ? format_->nBlockAlign : 0; }
    bool exclusive() const { return exclusive_; }
    bool isFloat() const { return isFloat_; }
    HRESULT lastError() const { return lastError_; }
    const WAVEFORMATEX* format() const {
        return reinterpret_cast<const WAVEFORMATEX*>(&formatStorage_);
    }

    bool convertPcm16(const short* source, UINT32 frames, BYTE* destination,
                      size_t destinationBytes) const {
        if (source == nullptr || destination == nullptr || format_ == nullptr ||
            channels() != 2 || blockAlign() == 0 ||
            destinationBytes < static_cast<size_t>(frames) * blockAlign())
            return false;

        const UINT16 bits = bitsPerSample();
        if (isFloat_) {
            if (bits != 32 || blockAlign() != 8)
                return false;
            auto* output = reinterpret_cast<float*>(destination);
            for (size_t i = 0; i < static_cast<size_t>(frames) * 2; ++i)
                output[i] = static_cast<float>(source[i]) * (1.0f / 32768.0f);
            return true;
        }

        if (bits == 16 && blockAlign() == 4) {
            std::memcpy(destination, source,
                        static_cast<size_t>(frames) * 2 * sizeof(short));
            return true;
        }

        if (bits == 24 && blockAlign() == 6) {
            for (size_t i = 0; i < static_cast<size_t>(frames) * 2; ++i) {
                const std::int32_t value = static_cast<std::int32_t>(source[i]) * 256;
                destination[i * 3] = static_cast<BYTE>(value & 0xff);
                destination[i * 3 + 1] = static_cast<BYTE>((value >> 8) & 0xff);
                destination[i * 3 + 2] = static_cast<BYTE>((value >> 16) & 0xff);
            }
            return true;
        }

        if (bits == 32 && blockAlign() == 8) {
            auto* output = reinterpret_cast<std::int32_t*>(destination);
            for (size_t i = 0; i < static_cast<size_t>(frames) * 2; ++i)
                output[i] = static_cast<std::int32_t>(source[i]) * 65536;
            return true;
        }
        return false;
    }

private:
    static bool isConvertibleFormat(const WAVEFORMATEX* candidate) {
        if (candidate == nullptr || candidate->nChannels != 2)
            return false;

        bool integerPcm = candidate->wFormatTag == WAVE_FORMAT_PCM;
        bool floatingPoint = candidate->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        if (candidate->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            if (candidate->cbSize <
                sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
                return false;
            const auto* extended =
                reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(candidate);
            integerPcm = IsEqualGUID(
                extended->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) != FALSE;
            floatingPoint = IsEqualGUID(
                extended->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
            if (!integerPcm && !floatingPoint)
                return false;
            if (extended->Samples.wValidBitsPerSample != candidate->wBitsPerSample)
                return false;
        }

        if (floatingPoint)
            return candidate->wBitsPerSample == 32 && candidate->nBlockAlign == 8;
        if (!integerPcm ||
            (candidate->wBitsPerSample != 16 &&
             candidate->wBitsPerSample != 24 &&
             candidate->wBitsPerSample != 32))
            return false;

        const WORD expectedBlockAlign =
            static_cast<WORD>(2 * (candidate->wBitsPerSample / 8));
        return candidate->nBlockAlign == expectedBlockAlign;
    }

    HRESULT chooseFormat(UINT32 sampleRate) {
        formatStorage_ = {};
        format_ = nullptr;
        isFloat_ = false;

        const auto tryExact = [this](const WAVEFORMATEX* candidate) -> HRESULT {
            WAVEFORMATEX* closest = nullptr;
            const HRESULT result = audioClient_->IsFormatSupported(
                exclusive_ ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED,
                candidate, exclusive_ ? nullptr : &closest);
            if (closest != nullptr)
                CoTaskMemFree(closest);
            if (result == S_OK) {
                std::memcpy(&formatStorage_, candidate,
                    std::min<size_t>(sizeof(formatStorage_), sizeof(WAVEFORMATEX) + candidate->cbSize));
                format_ = reinterpret_cast<WAVEFORMATEX*>(&formatStorage_);
                isFloat_ = candidate->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
                if (candidate->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                    candidate->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
                    const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(candidate);
                    isFloat_ = IsEqualGUID(extended->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
                }
            }
            return result;
        };

        // The classic 16-bit PCM format is still the most widely accepted
        // shared/exclusive endpoint format; probe it before extensible formats.
        WAVEFORMATEX pcm16 {};
        pcm16.wFormatTag = WAVE_FORMAT_PCM;
        pcm16.nChannels = 2;
        pcm16.nSamplesPerSec = sampleRate;
        pcm16.wBitsPerSample = 16;
        pcm16.nBlockAlign = 4;
        pcm16.nAvgBytesPerSec = sampleRate * pcm16.nBlockAlign;
        pcm16.cbSize = 0;
        if (tryExact(&pcm16) == S_OK)
            return S_OK;

        const std::array<UINT16, 4> bitDepths = {16, 24, 32, 32};
        for (size_t i = 0; i < bitDepths.size(); ++i) {
            WAVEFORMATEXTENSIBLE candidate {};
            candidate.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            candidate.Format.nChannels = 2;
            candidate.Format.nSamplesPerSec = sampleRate;
            candidate.Format.wBitsPerSample = bitDepths[i];
            candidate.Format.nBlockAlign = static_cast<WORD>(2 * (bitDepths[i] / 8));
            candidate.Format.nAvgBytesPerSec =
                candidate.Format.nSamplesPerSec * candidate.Format.nBlockAlign;
            candidate.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            candidate.Samples.wValidBitsPerSample = bitDepths[i];
            candidate.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            candidate.SubFormat = (i == 3)
                ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
            const HRESULT result = tryExact(&candidate.Format);
            if (result == S_OK)
                return S_OK;
        }

        if (!exclusive_) {
            WAVEFORMATEX* mix = nullptr;
            const HRESULT result = audioClient_->GetMixFormat(&mix);
            if (FAILED(result))
                return result;
            HRESULT selected = AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (mix != nullptr && mix->nSamplesPerSec == sampleRate &&
                isConvertibleFormat(mix) &&
                mix->cbSize <= sizeof(formatStorage_) - sizeof(WAVEFORMATEX)) {
                selected = tryExact(mix);
            }
            if (mix != nullptr)
                CoTaskMemFree(mix);
            if (selected == S_OK)
                return S_OK;
        }
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    WasapiComPtr<IMMDeviceEnumerator> enumerator_;
    WasapiComPtr<IMMDevice> device_;
    WasapiComPtr<IAudioClient> audioClient_;
    WasapiComPtr<IAudioRenderClient> renderClient_;
    HANDLE event_ = nullptr;
    WAVEFORMATEXTENSIBLE formatStorage_ {};
    WAVEFORMATEX* format_ = nullptr;
    UINT32 bufferFrames_ = 0;
    UINT32 sampleRate_ = 48000;
    bool exclusive_ = false;
    bool isFloat_ = false;
    bool started_ = false;
    HRESULT lastError_ = S_OK;
};

} // namespace fmvst::win
