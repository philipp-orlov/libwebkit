// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Cameras and microphones on Windows (WEBKIT_WITH_MEDIA_CAPTURE): the source reader of Media Foundation has the cameras,
// WASAPI the microphones. A content process of a browser has no access to them: its main process opens them.

#include "platform/windows/win.hpp"

#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>

#include "media/stream.hpp"

namespace webkit::platform::win {

namespace {

struct Com
{
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Com()
    {
        if (SUCCEEDED(result))
            CoUninitialize();
    }
};

struct CoString
{
    LPWSTR text = nullptr;
    ~CoString() { CoTaskMemFree(text); }
    std::string str() const { return text ? narrow(text) : std::string(); }
};

/// The functions of Media Foundation: the N editions of Windows have no DLLs for it.
struct Foundation
{
    decltype(&MFCreateAttributes) createAttributes = nullptr;
    decltype(&MFCreateMediaType) createType = nullptr;
    decltype(&MFEnumDeviceSources) enumSources = nullptr;
    decltype(&MFCreateSourceReaderFromMediaSource) createReader = nullptr;
    bool ok = false;
};

const Foundation& foundation()
{
    static const Foundation f = [] {
        Foundation out;
        const auto load = [](const wchar_t* dll, const char* name, auto& to) {
            const HMODULE module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            to = module ? reinterpret_cast<std::remove_reference_t<decltype(to)>>(reinterpret_cast<void*>(GetProcAddress(module, name))) : nullptr;
            return to != nullptr;
        };
        decltype(&MFStartup) startup = nullptr;
        out.ok = load(L"mfplat.dll", "MFStartup", startup) && load(L"mfplat.dll", "MFCreateAttributes", out.createAttributes) &&
                 load(L"mfplat.dll", "MFCreateMediaType", out.createType) && load(L"mf.dll", "MFEnumDeviceSources", out.enumSources) &&
                 load(L"mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", out.createReader) && SUCCEEDED(startup(MF_VERSION, MFSTARTUP_FULL));
        return out;
    }();
    return f;
}

/// The cameras, as objects that make the source.
std::vector<ComPtr<IMFActivate>> cameras()
{
    std::vector<ComPtr<IMFActivate>> out;
    const Foundation& mf = foundation();
    ComPtr<IMFAttributes> wish;
    IMFActivate** list = nullptr;
    UINT32 count = 0;
    if (!mf.ok || FAILED(mf.createAttributes(wish.GetAddressOf(), 1)) ||
        FAILED(wish->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(mf.enumSources(wish.Get(), &list, &count)))
        return out;
    for (UINT32 i = 0; i < count; ++i) {
        out.emplace_back();
        out.back().Attach(list[i]);
    }
    CoTaskMemFree(list);
    return out;
}

std::string textOf(IMFActivate* device, const GUID& what)
{
    CoString text;
    UINT32 size = 0;
    return SUCCEEDED(device->GetAllocatedString(what, &text.text, &size)) ? text.str() : std::string();
}

class Camera final : public Capture
{
public:
    static std::unique_ptr<Capture> open(const std::string& id, int width, int height, double rate, VideoSink sink)
    {
        const Com com;
        const Foundation& mf = foundation();
        auto camera = std::unique_ptr<Camera>(new Camera());
        for (const ComPtr<IMFActivate>& device : cameras()) {
            if (!id.empty() && textOf(device.Get(), MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK) != id)
                continue;
            ComPtr<IMFAttributes> options;
            ComPtr<IMFMediaType> type;
            if (FAILED(device->ActivateObject(IID_PPV_ARGS(camera->source_.GetAddressOf()))) || FAILED(mf.createAttributes(options.GetAddressOf(), 1)) ||
                FAILED(options->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE)) ||
                FAILED(mf.createReader(camera->source_.Get(), options.Get(), camera->reader_.GetAddressOf())))
                return nullptr;
            if (!camera->choose(width, height, rate))
                return nullptr;
            camera->sink_ = std::move(sink);
            camera->thread_ = std::thread([c = camera.get()] { c->run(); });
            return camera;
        }
        return nullptr;
    }
    ~Camera() override
    {
        stop_ = true;
        if (thread_.joinable())
            thread_.join();
        reader_.Reset();
        if (source_)
            source_->Shutdown();
    }

private:
    static constexpr DWORD kStream = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

    /// The format of the device that is the nearest to the wish, then NV12 from it.
    bool choose(int width, int height, double rate)
    {
        ComPtr<IMFMediaType> best;
        double cost = 1e300;
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            UINT32 w = 0, h = 0, n = 0, d = 0;
            if (FAILED(reader_->GetNativeMediaType(kStream, i, type.GetAddressOf())))
                break;
            if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w < 2 || h < 2)
                continue;
            MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &n, &d);
            const double frames = d ? double(n) / d : 30;
            const double c = std::abs(std::log(double(w) / width)) + std::abs(std::log(double(h) / height)) + std::max(0.0, 1 - frames / rate);
            if (c < cost)
                cost = c, best = type;
        }
        ComPtr<IMFMediaType> nv12;
        if (!best || FAILED(reader_->SetCurrentMediaType(kStream, nullptr, best.Get())) || FAILED(foundation().createType(nv12.GetAddressOf())) ||
            FAILED(nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) || FAILED(nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)) ||
            FAILED(reader_->SetCurrentMediaType(kStream, nullptr, nv12.Get())))
            return false;
        return look();
    }

    /// The size of the pictures that come.
    bool look()
    {
        ComPtr<IMFMediaType> now;
        UINT32 w = 0, h = 0;
        if (FAILED(reader_->GetCurrentMediaType(kStream, now.GetAddressOf())) || FAILED(MFGetAttributeSize(now.Get(), MF_MT_FRAME_SIZE, &w, &h)))
            return false;
        UINT32 stride = 0;
        width_ = int(w), height_ = int(h);
        stride_ = SUCCEEDED(now->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && LONG(stride) > 0 ? int(stride) : int(w);
        return width_ > 1 && height_ > 1;
    }

    void run()
    {
        const Com com;
        while (!stop_) {
            DWORD flags = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(reader_->ReadSample(kStream, 0, nullptr, &flags, nullptr, sample.GetAddressOf())) ||
                (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) || ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !look())) {
                if (!stop_)
                    sink_(nullptr);
                return;
            }
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* data = nullptr;
            DWORD size = 0;
            if (!sample || FAILED(sample->ConvertToContiguousBuffer(buffer.GetAddressOf())) || FAILED(buffer->Lock(&data, nullptr, &size)))
                continue;
            if (std::size_t(size) >= std::size_t(stride_) * height_ * 3 / 2) {
                auto frame = std::make_shared<VideoFrame>();
                frame->width = width_ & ~1, frame->height = height_ & ~1;
                frame->data.resize(std::size_t(frame->width) * frame->height * 3 / 2);
                for (int y = 0; y < frame->height * 3 / 2; ++y) {
                    const int from = y < frame->height ? y : y - frame->height + height_;
                    std::memcpy(frame->data.data() + std::size_t(y) * frame->width, data + std::size_t(from) * stride_, std::size_t(frame->width));
                }
                sink_(std::move(frame));
            }
            buffer->Unlock();
        }
    }

    ComPtr<IMFMediaSource> source_;
    ComPtr<IMFSourceReader> reader_;
    int width_ = 0, height_ = 0, stride_ = 0;
    VideoSink sink_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

class Microphone final : public Capture
{
public:
    static std::unique_ptr<Capture> open(const std::string& id, SoundSink sink)
    {
        auto m = std::unique_ptr<Microphone>(new Microphone());
        m->sink_ = std::move(sink);
        m->ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m->thread_ = std::thread([p = m.get(), id] { p->run(id); });
        WaitForSingleObject(m->ready_, INFINITE);
        return m->open_ ? std::move(m) : nullptr;
    }
    ~Microphone() override
    {
        stop_ = true;
        thread_.join();
        CloseHandle(ready_);
    }

private:
    void run(const std::string& id)
    {
        const Com com;
        ComPtr<IMMDeviceEnumerator> all;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient2> client;
        ComPtr<IAudioCaptureClient> capture;
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = 2;
        format.nSamplesPerSec = 48000;
        format.wBitsPerSample = 32;
        format.nBlockAlign = 8;
        format.nAvgBytesPerSec = 48000 * 8;
        constexpr DWORD kFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        AudioClientProperties call{};
        call.cbSize = sizeof call;
        call.eCategory = AudioCategory_Communications;  // (the system takes the echo out, where the device can)
        open_ = SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(all.GetAddressOf()))) &&
                SUCCEEDED(id.empty() ? all->GetDefaultAudioEndpoint(eCapture, eCommunications, device.GetAddressOf())
                                     : all->GetDevice(widen(id).c_str(), device.GetAddressOf())) &&
                SUCCEEDED(device->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))) &&
                SUCCEEDED(client->SetClientProperties(&call)) &&
                SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, kFlags, 200000, 0, &format, nullptr)) &&
                SUCCEEDED(client->SetEventHandle(event)) && SUCCEEDED(client->GetService(IID_PPV_ARGS(capture.GetAddressOf()))) && SUCCEEDED(client->Start());
        const bool opened = open_;
        SetEvent(ready_);
        std::vector<float> silence;
        while (opened && !stop_) {
            WaitForSingleObject(event, 100);
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            HRESULT result;
            while ((result = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr)) == S_OK) {
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    silence.assign(std::size_t(frames) * 2, 0);
                    sink_(silence.data(), int(frames));
                } else {
                    sink_(reinterpret_cast<const float*>(data), int(frames));
                }
                capture->ReleaseBuffer(frames);
            }
            if (FAILED(result)) {
                if (!stop_)
                    sink_(nullptr, 0);
                break;
            }
        }
        if (opened)
            client->Stop();
        CloseHandle(event);
    }

    SoundSink sink_;
    HANDLE ready_ = nullptr;
    std::atomic<bool> open_{false}, stop_{false};
    std::thread thread_;
};

}  // namespace

std::vector<CaptureDevice> captureDevices()
{
    const Com com;
    std::vector<CaptureDevice> out;
    ComPtr<IMMDeviceEnumerator> all;
    ComPtr<IMMDeviceCollection> list;
    ComPtr<IMMDevice> preferred;
    UINT count = 0;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(all.GetAddressOf()))) &&
        SUCCEEDED(all->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, list.GetAddressOf())) && SUCCEEDED(list->GetCount(&count))) {
        CoString first;
        if (SUCCEEDED(all->GetDefaultAudioEndpoint(eCapture, eCommunications, preferred.GetAddressOf())))
            preferred->GetId(&first.text);
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> device;
            ComPtr<IPropertyStore> properties;
            CoString id;
            if (FAILED(list->Item(i, device.GetAddressOf())) || FAILED(device->GetId(&id.text)))
                continue;
            CaptureDevice d{false, id.str(), std::string()};
            // PKEY_Device_FriendlyName
            constexpr PROPERTYKEY kName{{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
            PROPVARIANT name{};
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.GetAddressOf())) && SUCCEEDED(properties->GetValue(kName, &name)) && name.vt == VT_LPWSTR)
                d.name = narrow(name.pwszVal);
            PropVariantClear(&name);
            // (The one that the user prefers is the first.)
            out.insert(d.id == first.str() ? out.begin() : out.end(), std::move(d));
        }
    }
    for (const ComPtr<IMFActivate>& device : cameras())
        out.push_back({true, textOf(device.Get(), MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK), textOf(device.Get(), MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME)});
    return out;
}

std::unique_ptr<Capture> openCamera(const std::string& id, int width, int height, double rate, VideoSink sink)
{
    return Camera::open(id, width, height, rate, std::move(sink));
}

std::unique_ptr<Capture> openMicrophone(const std::string& id, SoundSink sink) { return Microphone::open(id, std::move(sink)); }

std::shared_ptr<Image> createImage(const VideoFrame& frame)
{
    std::vector<std::uint8_t> pixels(std::size_t(frame.width) * frame.height * 4);
    media::toRgba(frame, pixels.data(), true);
    return std::make_shared<WinImage>(frame.width, frame.height, std::move(pixels), nullptr);
}

}  // namespace webkit::platform::win
