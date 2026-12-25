// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The codecs of peer connections on Windows (WEBKIT_WITH_WEBRTC): the transforms of Media Foundation for H.264, and its
// decoder for Opus. (Windows has no encoder for Opus.)

#include "platform/windows/win.hpp"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cstring>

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

struct Foundation
{
    decltype(&MFCreateMediaType) createType = nullptr;
    decltype(&MFCreateSample) createSample = nullptr;
    decltype(&MFCreateMemoryBuffer) createBuffer = nullptr;
    bool ok = false;
};

const Foundation& foundation()
{
    static const Foundation f = [] {
        Foundation out;
        const HMODULE dll = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto load = [&](const char* name, auto& to) {
            to = dll ? reinterpret_cast<std::remove_reference_t<decltype(to)>>(reinterpret_cast<void*>(GetProcAddress(dll, name))) : nullptr;
            return to != nullptr;
        };
        decltype(&MFStartup) startup = nullptr;
        out.ok = load("MFStartup", startup) && load("MFCreateMediaType", out.createType) && load("MFCreateSample", out.createSample) &&
                 load("MFCreateMemoryBuffer", out.createBuffer) && SUCCEEDED(startup(MF_VERSION, MFSTARTUP_FULL));
        return out;
    }();
    return f;
}

UINT64 pair(UINT32 high, UINT32 low) { return UINT64(high) << 32 | low; }

/// A transform that works at the call: input, then output until it wants more.
class Transform
{
public:
    bool make(const GUID& id)
    {
        return foundation().ok && SUCCEEDED(CoCreateInstance(id, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(mft.GetAddressOf())));
    }
    ComPtr<IMFMediaType> type(const GUID& major, const GUID& sub)
    {
        ComPtr<IMFMediaType> t;
        if (SUCCEEDED(foundation().createType(t.GetAddressOf()))) {
            t->SetGUID(MF_MT_MAJOR_TYPE, major);
            t->SetGUID(MF_MT_SUBTYPE, sub);
        }
        return t;
    }
    /// The first output type of this kind that the transform has.
    bool takeOutput(const GUID& sub)
    {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> t;
            GUID s{};
            if (FAILED(mft->GetOutputAvailableType(0, i, t.GetAddressOf())))
                return false;
            if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &s)) && s == sub)
                return SUCCEEDED(mft->SetOutputType(0, t.Get(), 0));
        }
    }
    HRESULT put(const void* data, std::size_t size, double seconds, double duration)
    {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* to = nullptr;
        HRESULT r = foundation().createSample(sample.GetAddressOf());
        if (SUCCEEDED(r))
            r = foundation().createBuffer(DWORD(size), buffer.GetAddressOf());
        if (SUCCEEDED(r))
            r = buffer->Lock(&to, nullptr, nullptr);
        if (FAILED(r))
            return r;
        std::memcpy(to, data, size);
        buffer->Unlock();
        buffer->SetCurrentLength(DWORD(size));
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(LONGLONG(seconds * 1e7));
        sample->SetSampleDuration(LONGLONG(duration * 1e7));
        return mft->ProcessInput(0, sample.Get(), 0);
    }
    /// The next output. S_FALSE: there is none now; MF_E_TRANSFORM_STREAM_CHANGE: set a new output type.
    template <class F>
    HRESULT get(F&& f)
    {
        MFT_OUTPUT_STREAM_INFO info{};
        if (HRESULT r = mft->GetOutputStreamInfo(0, &info); FAILED(r))
            return r;
        MFT_OUTPUT_DATA_BUFFER out{};
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            if (FAILED(foundation().createSample(sample.GetAddressOf())) || FAILED(foundation().createBuffer(std::max<DWORD>(info.cbSize, 1), buffer.GetAddressOf())))
                return E_OUTOFMEMORY;
            sample->AddBuffer(buffer.Get());
            out.pSample = sample.Get();
        }
        DWORD status = 0;
        const HRESULT r = mft->ProcessOutput(0, 1, &out, &status);
        if (out.pEvents)
            out.pEvents->Release();
        if (!sample && out.pSample)
            sample.Attach(out.pSample);
        if (r == MF_E_TRANSFORM_NEED_MORE_INPUT)
            return S_FALSE;
        if (FAILED(r))
            return r;
        BYTE* data = nullptr;
        DWORD size = 0;
        buffer.Reset();
        if (sample && SUCCEEDED(sample->ConvertToContiguousBuffer(buffer.GetAddressOf())) && SUCCEEDED(buffer->Lock(&data, nullptr, &size))) {
            f(data, std::size_t(size));
            buffer->Unlock();
        }
        return S_OK;
    }

    ComPtr<IMFTransform> mft;
};

class Encoder final : public VideoEncoder
{
public:
    bool open(int width, int height, int bitrate)
    {
        if (!t_.make(CLSID_MSH264EncoderMFT) || FAILED(t_.mft.As(&api_)))
            return false;
        set(CODECAPI_AVLowLatencyMode, true);
        set(CODECAPI_AVEncCommonRateControlMode, ULONG(eAVEncCommonRateControlMode_CBR));
        set(CODECAPI_AVEncCommonMeanBitRate, ULONG(bitrate));
        set(CODECAPI_AVEncMPVGOPSize, ULONG(3000));  // (a key picture when the peer asks)
        const ComPtr<IMFMediaType> out = t_.type(MFMediaType_Video, MFVideoFormat_H264), in = t_.type(MFMediaType_Video, MFVideoFormat_NV12);
        if (!out || !in)
            return false;
        out->SetUINT32(MF_MT_AVG_BITRATE, UINT32(bitrate));
        out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_ConstrainedBase);
        for (const auto& type : {out, in}) {
            type->SetUINT64(MF_MT_FRAME_SIZE, pair(UINT32(width), UINT32(height)));
            type->SetUINT64(MF_MT_FRAME_RATE, pair(30, 1));
            type->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, pair(1, 1));
            type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        }
        return SUCCEEDED(t_.mft->SetOutputType(0, out.Get(), 0)) && SUCCEEDED(t_.mft->SetInputType(0, in.Get(), 0)) &&
               SUCCEEDED(t_.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    }
    void setBitrate(int bitsPerSecond) override { set(CODECAPI_AVEncCommonMeanBitRate, ULONG(bitsPerSecond)); }
    bool encode(const VideoFrame& frame, bool key, double seconds, std::string& out) override
    {
        if (key)
            set(CODECAPI_AVEncVideoForceKeyFrame, ULONG(1));
        if (FAILED(t_.put(frame.data.data(), frame.data.size(), seconds, 1.0 / 30)))
            return false;
        HRESULT r = S_OK;
        while ((r = t_.get([&](const BYTE* data, std::size_t size) { out.append(reinterpret_cast<const char*>(data), size); })) == S_OK) {
        }
        return SUCCEEDED(r);
    }

private:
    void set(const GUID& what, ULONG value)
    {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = value;
        api_->SetValue(&what, &v);
    }
    void set(const GUID& what, bool value)
    {
        VARIANT v{};
        v.vt = VT_BOOL;
        v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
        api_->SetValue(&what, &v);
    }
    Com com_;
    Transform t_;
    ComPtr<ICodecAPI> api_;
};

class Decoder final : public VideoDecoder
{
public:
    bool open()
    {
        ComPtr<IMFAttributes> attributes;
        if (!t_.make(CLSID_MSH264DecoderMFT) || FAILED(t_.mft->GetAttributes(attributes.GetAddressOf())))
            return false;
        attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        const ComPtr<IMFMediaType> in = t_.type(MFMediaType_Video, MFVideoFormat_H264);
        return in && SUCCEEDED(t_.mft->SetInputType(0, in.Get(), 0)) && t_.takeOutput(MFVideoFormat_NV12) && look();
    }
    bool decode(const std::string& picture, double seconds, const VideoSink& sink) override
    {
        HRESULT r = t_.put(picture.data(), picture.size(), seconds, 1.0 / 30);
        if (r == MF_E_NOTACCEPTING)
            r = S_OK;
        while (SUCCEEDED(r)) {
            r = t_.get([&](const BYTE* data, std::size_t size) {
                // The rows of Y, then those of U and V; the picture is at the top left.
                if (size < std::size_t(stride_) * rows_ * 3 / 2)
                    return;
                auto frame = std::make_shared<VideoFrame>();
                frame->width = width_, frame->height = height_;
                frame->data.resize(std::size_t(width_) * height_ * 3 / 2);
                for (int y = 0; y < height_ * 3 / 2; ++y)
                    std::memcpy(frame->data.data() + std::size_t(y) * width_, data + std::size_t(y < height_ ? y : y - height_ + rows_) * stride_, std::size_t(width_));
                sink(std::move(frame));
            });
            if (r == MF_E_TRANSFORM_STREAM_CHANGE)
                r = t_.takeOutput(MFVideoFormat_NV12) && look() ? S_OK : E_FAIL;
            if (r == S_FALSE)
                return true;
        }
        return false;
    }

private:
    bool look()
    {
        ComPtr<IMFMediaType> now;
        UINT64 size = 0;
        if (FAILED(t_.mft->GetOutputCurrentType(0, now.GetAddressOf())) || FAILED(now->GetUINT64(MF_MT_FRAME_SIZE, &size)))
            return false;
        width_ = int(size >> 32), rows_ = height_ = int(size & 0xffffffffu);
        UINT32 stride = 0;
        stride_ = SUCCEEDED(now->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && LONG(stride) > 0 ? int(stride) : width_;
        MFVideoArea area{};
        if (SUCCEEDED(now->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) && area.Area.cx > 0 && area.Area.cy > 0) {
            width_ = std::min<int>(width_, area.Area.cx);
            height_ = std::min<int>(height_, area.Area.cy);
        }
        width_ &= ~1, height_ &= ~1;
        return true;
    }
    Com com_;
    Transform t_;
    int width_ = 0, height_ = 0, rows_ = 0, stride_ = 0;
};

class OpusDecoder final : public SoundDecoder
{
public:
    bool open()
    {
        // CLSID_MSOpusDecoder; MFAudioFormat_Opus.
        constexpr GUID kDecoder{0x63e17c10, 0x2d43, 0x4c42, {0x8f, 0xe3, 0x8d, 0x8b, 0x63, 0xe4, 0x6a, 0x6a}};
        if (!t_.make(kDecoder))
            return false;
        const ComPtr<IMFMediaType> in = t_.type(MFMediaType_Audio, MFAudioFormat_Opus);
        if (!in)
            return false;
        in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        return SUCCEEDED(t_.mft->SetInputType(0, in.Get(), 0)) && t_.takeOutput(MFAudioFormat_Float) && look();
    }
    bool decode(const std::string& packet, std::vector<float>& stereo) override
    {
        time_ += 0.02;
        HRESULT r = packet.empty() ? S_FALSE : t_.put(packet.data(), packet.size(), time_, 0.02);
        while (SUCCEEDED(r) && r != S_FALSE) {
            r = t_.get([&](const BYTE* data, std::size_t size) {
                const std::size_t count = size / (4 * std::size_t(channels_));
                for (std::size_t i = 0; i < count; ++i) {
                    float v[2] = {};
                    std::memcpy(v, data + i * 4 * std::size_t(channels_), channels_ > 1 ? 8 : 4);
                    stereo.push_back(v[0]);
                    stereo.push_back(channels_ > 1 ? v[1] : v[0]);
                }
            });
            if (r == MF_E_TRANSFORM_STREAM_CHANGE)
                r = t_.takeOutput(MFAudioFormat_Float) && look() ? S_OK : E_FAIL;
        }
        return SUCCEEDED(r);
    }

private:
    bool look()
    {
        ComPtr<IMFMediaType> now;
        UINT32 rate = 0;
        return SUCCEEDED(t_.mft->GetOutputCurrentType(0, now.GetAddressOf())) && SUCCEEDED(now->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels_)) &&
               SUCCEEDED(now->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) && channels_ > 0 && rate == 48000;
    }
    Com com_;
    Transform t_;
    UINT32 channels_ = 2;
    double time_ = 0;
};

template <class T, class... Args>
std::unique_ptr<T> made(Args... args)
{
    auto out = std::make_unique<T>();
    return out->open(args...) ? std::move(out) : nullptr;
}

}  // namespace

std::unique_ptr<VideoEncoder> createVideoEncoder(int width, int height, int bitsPerSecond) { return made<Encoder>(width, height, bitsPerSecond); }
std::unique_ptr<VideoDecoder> createVideoDecoder() { return made<Decoder>(); }
std::unique_ptr<SoundDecoder> createSoundDecoder() { return made<OpusDecoder>(); }

}  // namespace webkit::platform::win
