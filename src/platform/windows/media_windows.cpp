// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Video and audio on Windows: the media engine of Media Foundation loads and plays the file, and in its frame-server
// mode copies the frame of the time into a texture of the device (TransferVideoFrame). The picture stays on the GPU.
// mfplat.dll loads at the first use: the N editions of Windows have no Media Foundation, and a program on the library
// must start there too.

#include "platform/windows/win.hpp"

#include <d3d10.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <oleauto.h>

#include <atomic>
#include <cmath>
#include <limits>

#undef GetCurrentTime  // (a macro of winbase.h; IMFMediaEngine has a method of that name)

namespace webkit::platform::win {

namespace {

struct MediaFoundation
{
    HRESULT(WINAPI* startup)(ULONG, DWORD) = nullptr;
    HRESULT(WINAPI* createAttributes)(IMFAttributes**, UINT32) = nullptr;
    HRESULT(WINAPI* createDeviceManager)(UINT*, IMFDXGIDeviceManager**) = nullptr;
    ComPtr<IMFMediaEngineClassFactory> factory;
};

template <class F>
bool load(HMODULE dll, const char* name, F& f)
{
    f = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
    return f != nullptr;
}

/// Media Foundation, started at the first call. Null when the system has none.
MediaFoundation* mediaFoundation()
{
    static MediaFoundation* mf = []() -> MediaFoundation* {
        HMODULE dll = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll)
            return nullptr;
        auto* m = new MediaFoundation();
        if (!load(dll, "MFStartup", m->startup) || !load(dll, "MFCreateAttributes", m->createAttributes) ||
            !load(dll, "MFCreateDXGIDeviceManager", m->createDeviceManager) || FAILED(m->startup(MF_VERSION, MFSTARTUP_FULL)) ||
            FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m->factory.GetAddressOf())))) {
            delete m;
            return nullptr;
        }
        return m;
    }();
    return mf;
}

/// The callback that the media engine needs. The player asks the engine for its state, so the events do nothing.
class Notify final : public IMFMediaEngineNotify
{
public:
    STDMETHODIMP QueryInterface(REFIID id, void** out) override
    {
        if (id == __uuidof(IUnknown) || id == __uuidof(IMFMediaEngineNotify)) {
            *out = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG n = --refs_;
        if (n == 0)
            delete this;
        return n;
    }
    STDMETHODIMP EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
};

ComPtr<IMFMediaEngine> createEngine(MediaFoundation& mf, IMFDXGIDeviceManager* manager)
{
    ComPtr<IMFAttributes> attributes;
    if (FAILED(mf.createAttributes(attributes.GetAddressOf(), 3)))
        return nullptr;
    ComPtr<Notify> notify;
    notify.Attach(new Notify());
    attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (manager)
        attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, manager);
    ComPtr<IMFMediaEngine> engine;
    if (FAILED(mf.factory->CreateInstance(0, attributes.Get(), engine.GetAddressOf())))
        return nullptr;
    return engine;
}

/// Media Foundation decodes on the device from its own threads: the device then takes one thread at a time.
void protect(ID3D11Device* device)
{
    ComPtr<ID3D10Multithread> multithread;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(multithread.GetAddressOf()))))
        multithread->SetMultithreadProtected(TRUE);
}

class WinMediaPlayer final : public MediaPlayer
{
public:
    bool open(MediaFoundation& mf, const std::string& url)
    {
        Graphics& g = graphics();
        if (!g.d3d || FAILED(mf.createDeviceManager(&token_, manager_.GetAddressOf())))
            return false;
        protect(g.d3d.Get());
        if (FAILED(manager_->ResetDevice(g.d3d.Get(), token_)))
            return false;
        generation_ = g.generation;
        engine_ = createEngine(mf, manager_.Get());
        if (!engine_)
            return false;
        engine_->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
        const std::wstring wide = widen(url);
        BSTR source = SysAllocStringLen(wide.data(), UINT(wide.size()));
        const HRESULT hr = engine_->SetSource(source);
        SysFreeString(source);
        return SUCCEEDED(hr);
    }

    ~WinMediaPlayer() override
    {
        if (engine_)
            engine_->Shutdown();
    }

    MediaState state() override
    {
        MediaState s;
        ComPtr<IMFMediaError> error;
        s.failed = SUCCEEDED(engine_->GetError(error.GetAddressOf())) && error && error->GetErrorCode() != MF_MEDIA_ENGINE_ERR_NOERROR;
        const USHORT ready = engine_->GetReadyState();
        s.ready = !s.failed && ready >= MF_MEDIA_ENGINE_READY_HAVE_METADATA;
        s.ended = engine_->IsEnded();
        s.stalled = !s.failed && !s.ended && !engine_->IsPaused() && ready < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA;
        const double time = engine_->GetCurrentTime();
        s.time = std::isfinite(time) ? time : 0;
        if (s.ready) {
            const double duration = engine_->GetDuration();
            s.duration = std::isnan(duration) ? 0 : duration;  // (infinite: a live stream)
            DWORD w = 0, h = 0;
            if (engine_->HasVideo() && SUCCEEDED(engine_->GetNativeVideoSize(&w, &h))) {
                s.width = int(w);
                s.height = int(h);
            }
        }
        ComPtr<IMFMediaTimeRange> ranges;
        if (SUCCEEDED(engine_->GetBuffered(ranges.GetAddressOf())) && ranges)
            for (DWORD i = 0, n = ranges->GetLength(); i < n; ++i) {
                double start = 0, end = 0;
                if (SUCCEEDED(ranges->GetStart(i, &start)) && SUCCEEDED(ranges->GetEnd(i, &end)) && start <= s.time && s.time <= end)
                    s.buffered = end;
            }
        return s;
    }

    void play() override { engine_->Play(); }
    void pause() override { engine_->Pause(); }
    void seek(double seconds) override { engine_->SetCurrentTime(seconds); }
    void setVolume(float volume, bool muted) override
    {
        engine_->SetVolume(volume);
        engine_->SetMuted(muted);
    }
    void setRate(double rate) override { engine_->SetPlaybackRate(rate); }

    std::shared_ptr<Image> frame() override
    {
        Graphics& g = graphics();
        if (generation_ != g.generation) {
            // (A new device after a loss: the engine decodes on it, and the old texture is gone.)
            texture_.Reset();
            bitmap_.Reset();
            image_.reset();
            if (g.d3d) {
                protect(g.d3d.Get());
                manager_->ResetDevice(g.d3d.Get(), token_);
            }
            generation_ = g.generation;
        }
        LONGLONG presentation = 0;
        if (engine_->OnVideoStreamTick(&presentation) != S_OK)
            return image_;  // (no new frame)
        DWORD w = 0, h = 0;
        if (FAILED(engine_->GetNativeVideoSize(&w, &h)) || w == 0 || h == 0 || !g.d3d)
            return image_;
        if (!texture_ || w != width_ || h != height_) {
            texture_.Reset();
            bitmap_.Reset();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = w;
            desc.Height = h;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            ComPtr<IDXGISurface> surface;
            if (!context_)
                context_ = g.createContext();
            const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED}, 96, 96, D2D1_BITMAP_OPTIONS_NONE, nullptr};
            if (!context_ || FAILED(g.d3d->CreateTexture2D(&desc, nullptr, texture_.GetAddressOf())) || FAILED(texture_.As(&surface)) ||
                FAILED(context_->CreateBitmapFromDxgiSurface(surface.Get(), properties, bitmap_.GetAddressOf()))) {
                texture_.Reset();
                bitmap_.Reset();
                return image_;
            }
            width_ = w;
            height_ = h;
        }
        const RECT target{0, 0, LONG(w), LONG(h)};
        const MFARGB black{0, 0, 0, 255};
        if (FAILED(engine_->TransferVideoFrame(texture_.Get(), nullptr, &target, &black)))
            return image_;
        // A new image for each frame: the engine sees that the picture changed.
        auto image = std::make_shared<WinImage>(int(w), int(h), bitmap_);
        image->transient = true;
        image_ = std::move(image);
        return image_;
    }

private:
    ComPtr<IMFDXGIDeviceManager> manager_;
    UINT token_ = 0;
    ComPtr<IMFMediaEngine> engine_;
    ComPtr<ID2D1DeviceContext> context_;
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID2D1Bitmap1> bitmap_;
    DWORD width_ = 0, height_ = 0;
    std::shared_ptr<Image> image_;
    std::uint64_t generation_ = 0;
};

}  // namespace

std::unique_ptr<MediaPlayer> createMediaPlayer(const std::string& url)
{
    MediaFoundation* mf = mediaFoundation();
    if (!mf)
        return nullptr;
    auto player = std::make_unique<WinMediaPlayer>();
    if (!player->open(*mf, url))
        return nullptr;
    return player;
}

std::string canPlayMedia(std::string_view type)
{
    MediaFoundation* mf = mediaFoundation();
    // (An engine without a source answers the questions; it stays for the next ones.)
    static IMFMediaEngine* probe = mf ? createEngine(*mf, nullptr).Detach() : nullptr;
    if (!probe)
        return {};
    const std::wstring wide = widen(type);
    BSTR text = SysAllocStringLen(wide.data(), UINT(wide.size()));
    MF_MEDIA_ENGINE_CANPLAY answer = MF_MEDIA_ENGINE_CANPLAY_NOT_SUPPORTED;
    const HRESULT hr = probe->CanPlayType(text, &answer);
    SysFreeString(text);
    if (FAILED(hr))
        return {};
    return answer == MF_MEDIA_ENGINE_CANPLAY_PROBABLY ? "probably" : answer == MF_MEDIA_ENGINE_CANPLAY_MAYBE ? "maybe" : "";
}

}  // namespace webkit::platform::win
