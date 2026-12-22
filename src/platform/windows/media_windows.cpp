// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Video and audio on Windows: the media engine of Media Foundation plays the file, and in its frame-server mode copies
// the frame of the time into a texture of the device (TransferVideoFrame). The picture stays on the GPU. The bytes of a
// file of http come from the loader of the engine (FetchStream): the media engine makes no request of its own.
// mfplat.dll loads at the first use: the N editions of Windows have no Media Foundation, and a program on the library
// must start there too.

#include "platform/windows/win.hpp"

#include <d3d10.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfmediaengine.h>
#include <oleauto.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <list>
#include <limits>
#include <mutex>
#include <vector>

#undef GetCurrentTime  // (a macro of winbase.h; IMFMediaEngine has a method of that name)

namespace webkit::platform::win {

namespace {

struct MediaFoundation
{
    HRESULT(WINAPI* startup)(ULONG, DWORD) = nullptr;
    HRESULT(WINAPI* createAttributes)(IMFAttributes**, UINT32) = nullptr;
    HRESULT(WINAPI* createDeviceManager)(UINT*, IMFDXGIDeviceManager**) = nullptr;
    HRESULT(WINAPI* createAsyncResult)(IUnknown*, IMFAsyncCallback*, IUnknown*, IMFAsyncResult**) = nullptr;
    HRESULT(WINAPI* invokeCallback)(IMFAsyncResult*) = nullptr;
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
            !load(dll, "MFCreateDXGIDeviceManager", m->createDeviceManager) || !load(dll, "MFCreateAsyncResult", m->createAsyncResult) ||
            !load(dll, "MFInvokeCallback", m->invokeCallback) || FAILED(m->startup(MF_VERSION, MFSTARTUP_FULL)) ||
            FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m->factory.GetAddressOf())))) {
            delete m;
            return nullptr;
        }
        return m;
    }();
    return mf;
}

/// An object with one interface of COM and a count of its references.
template <class I>
class Object : public I
{
public:
    virtual ~Object() = default;
    STDMETHODIMP QueryInterface(REFIID id, void** out) override
    {
        if (id == __uuidof(IUnknown) || id == __uuidof(I)) {
            *out = static_cast<I*>(this);
            this->AddRef();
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

private:
    std::atomic<ULONG> refs_{1};
};

/// The callback that the media engine needs. The player asks the engine for its state, so the events do nothing.
class Notify final : public Object<IMFMediaEngineNotify>
{
public:
    STDMETHODIMP EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }
};

/// The bytes of a file for Media Foundation, which reads them in its own threads. The loader runs on the main thread:
/// it gives parts of kPart bytes, and the stream keeps the last kKept of them (a file has its index, its pictures and
/// its sound at different places). One request at a time.
class FetchStream final : public Object<IMFByteStream>
{
public:
    static constexpr std::uint64_t kPart = 1 << 20;
    static constexpr std::size_t kKept = 4;

    FetchStream(MediaFoundation& mf, RunLoop& loop, MediaFetch fetch, MediaBytes&& first)
        : mf_(mf), loop_(loop), fetch_(std::move(fetch)), total_(first.total)
    {
        // (A server without ranges sends the whole file for each request: ask one time, for all.)
        part_ = first.ranges ? kPart : std::max(total_, std::uint64_t(1));
        if (first.ranges || first.bytes.size() == total_)
            parts_.push_back({0, std::move(first.bytes)});
    }

    /// The player goes away (on the main thread): the reads that wait fail, and nothing more loads.
    void shutdown()
    {
        fetch_ = nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        fail(MF_E_SHUTDOWN);
    }

    STDMETHODIMP GetCapabilities(DWORD* out) override
    {
        *out = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_IS_REMOTE;
        return S_OK;
    }
    STDMETHODIMP GetLength(QWORD* out) override
    {
        *out = total_;
        return S_OK;
    }
    STDMETHODIMP SetLength(QWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentPosition(QWORD* out) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        *out = position_;
        return S_OK;
    }
    STDMETHODIMP SetCurrentPosition(QWORD position) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        position_ = std::min<std::uint64_t>(position, total_);
        return S_OK;
    }
    STDMETHODIMP IsEndOfStream(BOOL* out) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        *out = position_ >= total_;
        return S_OK;
    }
    STDMETHODIMP Seek(MFBYTESTREAM_SEEK_ORIGIN origin, LONGLONG offset, DWORD, QWORD* out) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const LONGLONG at = (origin == msoCurrent ? LONGLONG(position_) : 0) + offset;
        if (at < 0)
            return E_INVALIDARG;
        position_ = std::min<std::uint64_t>(std::uint64_t(at), total_);
        if (out)
            *out = position_;
        return S_OK;
    }
    STDMETHODIMP Read(BYTE* to, ULONG size, ULONG* read) override
    {
        const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        Reading reading;
        reading.done = done;
        start(reading, to, size);
        WaitForSingleObject(done, INFINITE);
        CloseHandle(done);
        *read = reading.result;
        return reading.status;
    }
    STDMETHODIMP BeginRead(BYTE* to, ULONG size, IMFAsyncCallback* callback, IUnknown* state) override
    {
        ComPtr<Reading> reading;
        reading.Attach(new Reading());
        const HRESULT hr = mf_.createAsyncResult(reading.Get(), callback, state, reading->async.GetAddressOf());
        if (SUCCEEDED(hr))
            start(*reading.Get(), to, size);
        return hr;
    }
    STDMETHODIMP EndRead(IMFAsyncResult* async, ULONG* read) override
    {
        ComPtr<IUnknown> object;
        const HRESULT hr = async->GetObject(object.GetAddressOf());
        if (FAILED(hr))
            return hr;
        const auto* reading = static_cast<const Reading*>(object.Get());
        *read = reading->result;
        return reading->status;
    }
    STDMETHODIMP Write(const BYTE*, ULONG, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP BeginWrite(const BYTE*, ULONG, IMFAsyncCallback*, IUnknown*) override { return E_NOTIMPL; }
    STDMETHODIMP EndWrite(IMFAsyncResult*, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP Flush() override { return S_OK; }
    STDMETHODIMP Close() override { return S_OK; }

private:
    /// One read: the bytes go to `to` as the parts come.
    struct Reading final : Object<IUnknown>
    {
        BYTE* to = nullptr;
        std::uint64_t from = 0;
        ULONG size = 0, result = 0;
        HRESULT status = S_OK;
        HANDLE done = nullptr;          ///< of Read
        ComPtr<IMFAsyncResult> async;  ///< of BeginRead
    };
    struct Part
    {
        std::uint64_t from;
        std::string bytes;
    };

    void start(Reading& reading, BYTE* to, ULONG size)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reading.to = to;
        reading.from = position_;
        reading.size = ULONG(std::min<std::uint64_t>(size, total_ - position_));
        position_ += reading.size;
        reading.AddRef();
        readings_.push_back(&reading);
        if (FAILED(status_))
            fail(status_);
        else
            serve();
    }

    void finish(Reading* reading, HRESULT status)
    {
        reading->status = status;
        if (const ComPtr<IMFAsyncResult> async = std::move(reading->async)) {  // (the result holds the reading)
            async->SetStatus(status);
            mf_.invokeCallback(async.Get());
            reading->Release();
        } else {
            reading->Release();
            SetEvent(reading->done);  // (last: the reading is on the stack of Read)
        }
    }

    void fail(HRESULT status)
    {
        status_ = status;
        for (Reading* reading : std::exchange(readings_, {}))
            finish(reading, status);
    }

    /// Copies what is there, and asks for the part that a read waits for, or for the part after the last read.
    void serve()
    {
        std::uint64_t next = 0;
        bool waits = false;
        for (auto it = readings_.begin(); it != readings_.end();) {
            Reading& r = **it;
            while (r.result < r.size && copyPart(r)) {
            }
            next = waits ? next : r.from + r.result;
            if (r.result < r.size) {
                waits = true;
                ++it;
            } else {
                it = readings_.erase(it);
                finish(&r, S_OK);
            }
        }
        if (!waits)
            next = (position_ / part_ + 1) * part_;
        const std::uint64_t from = next / part_ * part_;
        const bool have = std::any_of(parts_.begin(), parts_.end(), [&](const Part& p) { return p.from == from; });
        if (loading_ || have || from >= total_)
            return;
        loading_ = true;
        loop_.post([self = ComPtr<FetchStream>(this), from] { self->load(from); });
    }

    bool copyPart(Reading& r)
    {
        const std::uint64_t at = r.from + r.result;
        for (auto p = parts_.begin(); p != parts_.end(); ++p) {
            if (at < p->from || at >= p->from + p->bytes.size())
                continue;
            const std::size_t n = std::size_t(std::min<std::uint64_t>(p->from + p->bytes.size() - at, r.size - r.result));
            std::memcpy(r.to + r.result, p->bytes.data() + (at - p->from), n);
            r.result += ULONG(n);
            parts_.splice(parts_.end(), parts_, p);  // (the last one in use is at the end)
            return true;
        }
        return false;
    }

    void load(std::uint64_t from)  // (on the main thread)
    {
        if (!fetch_)
            return;
        const std::uint64_t size = std::min(part_, total_ - from);
        fetch_(from, from + size - 1, [self = ComPtr<FetchStream>(this), from, size](MediaBytes&& b) {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->loading_ = false;
            if (FAILED(self->status_))
                return;
            if (!b.ok || b.bytes.size() != size) {
                self->fail(MF_E_NET_READ);
                return;
            }
            if (self->parts_.size() >= kKept)
                self->parts_.pop_front();
            self->parts_.push_back({from, std::move(b.bytes)});
            self->serve();
        });
    }

    MediaFoundation& mf_;
    RunLoop& loop_;
    MediaFetch fetch_;  ///< of the main thread
    const std::uint64_t total_;
    std::uint64_t part_ = kPart;
    std::mutex mutex_;
    std::uint64_t position_ = 0;
    std::list<Part> parts_;
    std::vector<Reading*> readings_;
    bool loading_ = false;
    HRESULT status_ = S_OK;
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
    bool open(MediaFoundation& mf, RunLoop& loop, const std::string& url, MediaFetch fetch)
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
        if (!fetch)
            return setSource(url);
        // The first part gives the size of the file and its kind. The calls until then keep their effect.
        opening_ = true;
        fetch(0, FetchStream::kPart - 1, [this, alive = std::weak_ptr<bool>(alive_), &mf, &loop, url, fetch](MediaBytes&& b) {
            if (alive.expired())
                return;
            opening_ = false;
            if (b.ok) {
                const std::string address = "media" + extensionOf(b.mimeType, url);
                stream_.Attach(new FetchStream(mf, loop, fetch, std::move(b)));
                failed_ = !setSource(address);
            } else {
                failed_ = true;
            }
            engine_->SetPlaybackRate(rate_);
            if (playing_)
                engine_->Play();
        });
        return true;
    }

    ~WinMediaPlayer() override
    {
        if (stream_)
            stream_->shutdown();  // (first: a thread of the media engine can wait for bytes)
        if (engine_)
            engine_->Shutdown();
    }

    MediaState state() override
    {
        MediaState s;
        if (opening_ || failed_) {
            s.failed = failed_;
            return s;
        }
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

    void play() override
    {
        playing_ = true;
        if (!opening_)
            engine_->Play();
    }
    void pause() override
    {
        playing_ = false;
        engine_->Pause();
    }
    void seek(double seconds) override { engine_->SetCurrentTime(seconds); }
    void setVolume(float volume, bool muted) override
    {
        engine_->SetVolume(volume);
        engine_->SetMuted(muted);
    }
    void setRate(double rate) override
    {
        rate_ = rate;
        engine_->SetPlaybackRate(rate);
    }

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
    /// The media engine finds the kind of a file by its bytes and by the end of its name.
    static std::string extensionOf(const std::string& mimeType, const std::string& url)
    {
        static constexpr std::pair<std::string_view, const char*> kKinds[] = {
            {"video/mp4", ".mp4"}, {"audio/mp4", ".m4a"},  {"audio/mpeg", ".mp3"}, {"audio/aac", ".aac"},
            {"audio/wav", ".wav"}, {"video/webm", ".webm"}, {"audio/webm", ".webm"}, {"video/quicktime", ".mov"}};
        for (const auto& [mime, extension] : kKinds)
            if (mimeType == mime)
                return extension;
        const std::string path = url.substr(0, url.find_first_of("?#"));
        const std::size_t dot = path.find_last_of("./");
        return dot != std::string::npos && path[dot] == '.' ? path.substr(dot) : "";
    }

    /// The file of the address, or the bytes of stream_ with the address as a name.
    bool setSource(const std::string& url)
    {
        const std::wstring wide = widen(url);
        BSTR source = SysAllocStringLen(wide.data(), UINT(wide.size()));
        ComPtr<IMFMediaEngineEx> engine;
        const HRESULT hr = !stream_ ? engine_->SetSource(source) : SUCCEEDED(engine_.As(&engine)) ? engine->SetSourceFromByteStream(stream_.Get(), source) : E_FAIL;
        SysFreeString(source);
        return SUCCEEDED(hr);
    }

    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    ComPtr<FetchStream> stream_;
    bool opening_ = false, failed_ = false, playing_ = false;
    double rate_ = 1;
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

std::unique_ptr<MediaPlayer> createMediaPlayer(const std::string& url, MediaFetch fetch, RunLoop& loop)
{
    MediaFoundation* mf = mediaFoundation();
    if (!mf)
        return nullptr;
    auto player = std::make_unique<WinMediaPlayer>();
    if (!player->open(*mf, loop, url, std::move(fetch)))
        return nullptr;
    return player;
}

std::string canPlayMedia(std::string_view type)
{
    // (HLS: the system loads the parts of a playlist itself, past the loader of the engine.)
    if (type.find("mpegurl") != std::string_view::npos || type.find("mpegURL") != std::string_view::npos)
        return {};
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
