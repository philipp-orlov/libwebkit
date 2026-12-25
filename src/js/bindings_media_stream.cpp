// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The native side of js/media_stream.js (WEBKIT_WITH_MEDIA_CAPTURE): the object __mediaStream. The script has a handle for
// each track.

#include <algorithm>
#include <atomic>
#include <optional>

#include "js/bindings_internal.hpp"
#include "js/media_stream.hpp"
#include "webkit/platform.hpp"

namespace webkit {

extern const char kMediaStreamScript[];
extern const std::size_t kMediaStreamScriptSize;

namespace {

const char kTrackKey = 0;


}  // namespace

Value wrapTrack(script::Context& ctx, std::shared_ptr<media::Track> track)
{
    auto* ref = new std::shared_ptr<media::Track>(std::move(track));
    return ctx.native(&kTrackKey, ref, [](void* p) { delete static_cast<std::shared_ptr<media::Track>*>(p); }, ref);
}

const std::shared_ptr<media::Track>& trackOf(const Value& v)
{
    auto* ref = static_cast<std::shared_ptr<media::Track>*>(v.nativeHandle(&kTrackKey));
    if (!ref)
        throw script::Error(script::ErrorCode::TypeError, "The value is not a MediaStreamTrack.");
    return *ref;
}

void Bindings::Impl::installMediaStream()
{
    Value native = ctx.object();
    // A function of the script, in a later task.
    const auto later = [this](const Value& f, auto args) {
        // (The caller can go on another thread: the function stays here.)
        const std::uint64_t id = ++lastStreamCall;
        streamCalls[id] = f;
        return [this, live = alive, &loop = host.platform().runLoop(), id, args](auto... values) {
            loop.post([this, live, id, args, values...] {
                if (!*live)
                    return;
                const Value f = streamCalls[id];
                streamCalls.erase(id);
                const Here here(*this);
                enter();
                guarded([&] { f.call(args(values...)); });
                leave();
                if (scriptDepth == 0)
                    microtaskCheckpoint();
            });
        };
    };
    method(native, "allowed", [this](CallInfo& c) { return Value(host.mediaCapture(c.arg(0).toBool(), c.arg(1).toBool()) != nullptr); }, 2);
    // devices(done): done([video, id, name, video, id, name...])
    method(native, "devices", [this, later](CallInfo& c) {
        const std::shared_ptr<MediaCapture> capture = host.mediaCapture(false, false);
        const auto done = later(c.arg(0), [this](const std::vector<MediaCapture::Device>& all) {
            Value out = ctx.array();
            for (const MediaCapture::Device& d : all) {
                out.push(Value(d.video));
                out.push(str(d.id));
                out.push(str(d.name));
            }
            return std::vector<Value>{out};
        });
        if (capture)
            capture->devices(originUrl().origin(), done);
        else
            done(std::vector<MediaCapture::Device>());
        return Value::undefined();
    }, 1);
    // open(audio, video, audioDevice, videoDevice, width, height, rate, done): done(error, track, id, name, track, id, name)
    method(native, "open", [this, later](CallInfo& c) {
        MediaCapture::Request request;
        request.origin = originUrl().origin();
        request.audio = c.arg(0).toBool(), request.video = c.arg(1).toBool();
        request.audioDevice = c.arg(2).toString(), request.videoDevice = c.arg(3).toString();
        request.width = std::clamp(c.arg(4).toInt(), 2, 4096), request.height = std::clamp(c.arg(5).toInt(), 2, 4096);
        request.frameRate = std::clamp(c.arg(6).toDouble(), 1.0, 60.0);
        const std::shared_ptr<MediaCapture> capture = host.mediaCapture(request.video, request.audio);
        if (!capture)
            throwDom("NotAllowedError", "Permission denied");
        static std::atomic<std::uint64_t> last{0};
        const std::uint64_t id = ++last;
        std::shared_ptr<media::Track> tracks[2];
        std::weak_ptr<media::Feed> feeds[2];
        for (const bool video : {false, true})
            if (video ? request.video : request.audio) {
                tracks[video] = std::make_shared<media::Track>(std::make_shared<media::Feed>([capture, id, video] { capture->stop(id, video); }), video);
                feeds[video] = tracks[video]->feed;
            }
        MediaCapture::Events events;
        events.opened = later(c.arg(7), [this, tracks0 = tracks[0], tracks1 = tracks[1]](const std::string& error, const MediaCapture::Device& audio,
                                                                                       const MediaCapture::Device& video) {
            std::vector<Value> out{str(error)};
            if (error.empty())
                for (const auto& [track, device] : {std::pair(tracks0, audio), std::pair(tracks1, video)}) {
                    out.push_back(track ? wrapTrack(ctx, track) : Value::null());
                    out.push_back(str(device.id));
                    out.push_back(str(device.name));
                }
            return out;
        });
        events.video = [feed = feeds[1]](std::shared_ptr<const platform::VideoFrame> frame) {
            if (const auto f = feed.lock())
                frame ? f->push(std::move(frame)) : f->end();
        };
        events.sound = [feed = feeds[0]](const float* stereo, int frames) {
            if (const auto f = feed.lock())
                stereo ? f->push(stereo, frames) : f->end();
        };
        capture->open(id, request, std::move(events));
        return Value::undefined();
    }, 8);
    // Tracks.
    method(native, "clone", [this](CallInfo& c) {
        const std::shared_ptr<media::Track>& from = trackOf(c.arg(0));
        auto track = std::make_shared<media::Track>(from->feed, from->video);
        track->enabled = from->enabled.load();
        if (!from->live())
            track->stop();
        return wrapTrack(ctx, std::move(track));
    }, 1);
    method(native, "stop", [](CallInfo& c) {
        trackOf(c.arg(0))->stop();
        return Value::undefined();
    }, 1);
    method(native, "live", [](CallInfo& c) { return Value(trackOf(c.arg(0))->live()); }, 1);
    method(native, "enable", [](CallInfo& c) {
        trackOf(c.arg(0))->enabled = c.arg(1).toBool();
        return Value::undefined();
    }, 2);
    method(native, "whenEnded", [later](CallInfo& c) {
        trackOf(c.arg(0))->feed->whenEnded(later(c.arg(1), [] { return std::vector<Value>(); }));
        return Value::undefined();
    }, 2);
    method(native, "size", [this](CallInfo& c) {
        const std::shared_ptr<const media::VideoFrame> frame = trackOf(c.arg(0))->feed->last();
        Value out = ctx.array();
        out.push(Value(double(frame ? frame->width : 0)));
        out.push(Value(double(frame ? frame->height : 0)));
        return out;
    }, 1);
    // attach(element, tracks): what the element plays; null: its src again.
    method(native, "attach", [this](CallInfo& c) {
        Node* n = nodeOf(c.arg(0));
        if (!n || !n->isElement())
            return Value::undefined();
        std::optional<media::Tracks> tracks;
        if (const Value list = c.arg(1); list.isObject()) {
            tracks.emplace();
            for (std::uint32_t i = 0, count = std::uint32_t(list.get("length").toDouble()); i < count; ++i)
                tracks->push_back(trackOf(list.get(i)));
        }
        host.mediaSetStream(*static_cast<Element*>(n), std::move(tracks));
        return Value::undefined();
    }, 2);
    // What the scripts that install later take from this one.
    method(native, "setTools", [this](CallInfo& c) {
        streamTools = c.arg(0);
        return Value::undefined();
    }, 1);
    global.defineProperty("__mediaStream", native, script::PropertyFlags::Configurable);
    static EmbeddedScript code;
    runEmbedded(code, std::string_view(kMediaStreamScript, kMediaStreamScriptSize), "webkit:media-stream");
}

}  // namespace webkit
