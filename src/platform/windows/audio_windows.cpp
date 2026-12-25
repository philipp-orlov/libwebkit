// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Sound for Web Audio on Windows (WEBKIT_WITH_WEB_AUDIO): WASAPI plays it, and the source reader of Media Foundation
// reads the files. The DLLs of Media Foundation load at the first use (the N editions of Windows have none).

#include "platform/windows/win.hpp"

#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <shlwapi.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace webkit::platform::win {

namespace {

/// COM on a thread of the engine.
struct Com
{
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Com()
    {
        if (SUCCEEDED(result))
            CoUninitialize();
    }
};

class WasapiDevice final : public AudioDevice
{
public:
    static std::unique_ptr<AudioDevice> open(double rate)
    {
        auto d = std::unique_ptr<WasapiDevice>(new WasapiDevice());
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = 2;
        format.nSamplesPerSec = DWORD(rate);
        format.wBitsPerSample = 32;
        format.nBlockAlign = 8;
        format.nAvgBytesPerSec = format.nSamplesPerSec * 8;
        // (The system changes the rate and the channels for the device.)
        constexpr DWORD kFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        d->event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ComPtr<IMMDevice> device;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(d->devices_.GetAddressOf()))) ||
            FAILED(d->devices_->GetDefaultAudioEndpoint(eRender, eMultimedia, device.GetAddressOf())) ||
            FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(d->client_.GetAddressOf()))) ||
            FAILED(d->client_->Initialize(AUDCLNT_SHAREMODE_SHARED, kFlags, 200000, 0, &format, nullptr)) ||
            FAILED(d->client_->SetEventHandle(d->event_)) || FAILED(d->client_->GetBufferSize(&d->size_)) ||
            FAILED(d->client_->GetService(IID_PPV_ARGS(d->render_.GetAddressOf()))) || FAILED(d->client_->Start()))
            return nullptr;
        d->name_ = nameOf(device.Get());
        return d;
    }
    ~WasapiDevice() override
    {
        if (client_)
            client_->Stop();
        if (event_)
            CloseHandle(event_);
    }

    int wait() override
    {
        WaitForSingleObject(event_, 30);
        // The user can take another device for the sound: look one time in a second.
        if (const auto now = std::chrono::steady_clock::now(); now - looked_ > std::chrono::seconds(1)) {
            looked_ = now;
            ComPtr<IMMDevice> device;
            if (FAILED(devices_->GetDefaultAudioEndpoint(eRender, eMultimedia, device.GetAddressOf())) || nameOf(device.Get()) != name_)
                return -1;
        }
        UINT32 waiting = 0;
        if (FAILED(client_->GetCurrentPadding(&waiting)))
            return -1;
        return int(size_ - std::min(waiting, size_));
    }

    void write(const float* stereo, int frames) override
    {
        BYTE* to = nullptr;
        if (FAILED(render_->GetBuffer(UINT32(frames), &to)))
            return;  // (wait() finds what is wrong)
        std::memcpy(to, stereo, std::size_t(frames) * 8);
        render_->ReleaseBuffer(UINT32(frames), 0);
    }

private:
    WasapiDevice() = default;
    static std::wstring nameOf(IMMDevice* device)
    {
        LPWSTR id = nullptr;
        if (FAILED(device->GetId(&id)))
            return {};
        std::wstring out(id);
        CoTaskMemFree(id);
        return out;
    }

    Com com_;  // (first: the others go before it)
    ComPtr<IMMDeviceEnumerator> devices_;
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> render_;
    HANDLE event_ = nullptr;
    UINT32 size_ = 0;
    std::wstring name_;
    std::chrono::steady_clock::time_point looked_ = std::chrono::steady_clock::now();
};

struct Reader
{
    decltype(&MFCreateMediaType) createType = nullptr;
    decltype(&MFCreateMFByteStreamOnStream) createStream = nullptr;
    decltype(&MFCreateSourceReaderFromByteStream) createReader = nullptr;
    bool ok = false;
};

const Reader& reader()
{
    static const Reader r = [] {
        Reader out;
        const HMODULE platform = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const HMODULE read = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!platform || !read)
            return out;
        const auto load = [](HMODULE dll, const char* name, auto& f) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
            return f != nullptr;
        };
        decltype(&MFStartup) startup = nullptr;
        out.ok = load(platform, "MFStartup", startup) && load(platform, "MFCreateMediaType", out.createType) &&
                 load(platform, "MFCreateMFByteStreamOnStream", out.createStream) &&
                 load(read, "MFCreateSourceReaderFromByteStream", out.createReader) && SUCCEEDED(startup(MF_VERSION, MFSTARTUP_FULL));
        return out;
    }();
    return r;
}

}  // namespace

std::unique_ptr<AudioDevice> openAudio(double rate) { return WasapiDevice::open(rate); }

std::shared_ptr<AudioSamples> decodeAudio(const std::string& bytes)
{
    const Com com;
    const Reader& mf = reader();
    if (!mf.ok || bytes.empty() || bytes.size() > 0x7FFFFFFFu)
        return nullptr;
    ComPtr<IStream> memory;
    memory.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), UINT(bytes.size())));
    ComPtr<IMFByteStream> stream;
    ComPtr<IMFSourceReader> source;
    ComPtr<IMFMediaType> type, real;
    constexpr DWORD kStream = DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    UINT32 channels = 0, rate = 0;
    if (!memory || FAILED(mf.createStream(memory.Get(), stream.GetAddressOf())) ||
        FAILED(mf.createReader(stream.Get(), nullptr, source.GetAddressOf())) || FAILED(source->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE)) ||
        FAILED(source->SetStreamSelection(kStream, TRUE)) || FAILED(mf.createType(type.GetAddressOf())) ||
        FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)) || FAILED(type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float)) ||
        FAILED(source->SetCurrentMediaType(kStream, nullptr, type.Get())) || FAILED(source->GetCurrentMediaType(kStream, real.GetAddressOf())) ||
        FAILED(real->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) || FAILED(real->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) ||
        channels == 0 || channels > 32 || rate == 0)
        return nullptr;
    auto out = std::make_shared<AudioSamples>();
    out->rate = rate;
    out->channels.resize(channels);
    for (;;) {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(source->ReadSample(kStream, 0, nullptr, &flags, nullptr, sample.GetAddressOf())))
            return nullptr;
        if (sample) {
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* data = nullptr;
            DWORD size = 0;
            if (FAILED(sample->ConvertToContiguousBuffer(buffer.GetAddressOf())) || FAILED(buffer->Lock(&data, nullptr, &size)))
                return nullptr;
            const std::size_t from = out->frames(), count = size / (4 * channels);
            for (std::size_t c = 0; c < channels; ++c) {
                std::vector<float>& to = out->channels[c];
                to.resize(from + count);
                for (std::size_t i = 0; i < count; ++i)
                    std::memcpy(&to[from + i], data + 4 * (i * channels + c), 4);
            }
            buffer->Unlock();
            // (A small file can hold hours of sound.)
            if (out->frames() * channels > (std::size_t(1) << 28))
                return nullptr;
        }
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR))
            break;
    }
    return out;
}

}  // namespace webkit::platform::win
