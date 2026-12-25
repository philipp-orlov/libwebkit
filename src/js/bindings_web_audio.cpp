// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The native side of js/web_audio.js (WEBKIT_WITH_WEB_AUDIO): the object __webAudio, with handles for the contexts, the
// nodes and the buffers of audio/graph.hpp.

#include "js/bindings_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

#include "audio/graph.hpp"
#include "webkit/platform.hpp"
#if WEBKIT_WITH_MEDIA_CAPTURE
#include "js/media_stream.hpp"
#endif

namespace webkit {

extern const char kWebAudioScript[];
extern const std::size_t kWebAudioScriptSize;

using namespace audio;

/// The sound of one AudioContext of the page.
struct SoundContext
{
    int id = 0;
    std::shared_ptr<Graph> graph;
    std::unique_ptr<Player> player;
    std::shared_ptr<AudioSamples> rendered;  ///< of an offline context
    bool loud = false;
};

namespace {

const char kSoundKey = 0;
const char kSoundNodeKey = 0;
const char kSamplesKey = 0;

struct ContextRef
{
    std::shared_ptr<SoundContext> context;
};
struct NodeRef
{
    std::shared_ptr<SoundContext> context;
    SoundNode* node;
};
struct BufferRef
{
    std::shared_ptr<AudioSamples> samples;
};
using Lock = std::lock_guard<std::recursive_mutex>;

template <class T>
T& refOf(const Value& v, const void* key)
{
    auto* ref = static_cast<T*>(v.nativeHandle(key));
    if (!ref)
        throw script::Error(script::ErrorCode::TypeError, "Illegal invocation");
    return *ref;
}

std::vector<float> floatsOf(const Value& v)
{
    const Value::Bytes b = v.isObject() ? v.bytes() : Value::Bytes();
    std::vector<float> out(b.size / 4);
    if (!out.empty())
        std::memcpy(out.data(), b.data, out.size() * 4);
    return out;
}

/// The numbers of a node that are no AudioParam (the order is that of web_audio.js).
double* numberOf(SoundNode& n, int at)
{
    switch (n.kind) {
    case NodeKind::Delay: return &static_cast<DelayNode&>(n).longest;
    case NodeKind::Buffer: {
        auto& b = static_cast<BufferNode&>(n);
        return at == 1 ? &b.loopStart : at == 2 ? &b.loopEnd : nullptr;
    }
    case NodeKind::Panner: {
        auto& p = static_cast<PannerNode&>(n);
        double* const all[] = {&p.refDistance, &p.maxDistance, &p.rolloff, &p.coneInner, &p.coneOuter, &p.coneOuterGain};
        return at >= 0 && at < 6 ? all[at] : nullptr;
    }
    case NodeKind::Analyser: {
        auto& a = static_cast<AnalyserNode&>(n);
        return at == 1 ? &a.low : at == 2 ? &a.high : at == 3 ? &a.smoothing : nullptr;
    }
    default: return nullptr;
    }
}

}  // namespace

void Bindings::Impl::installWebAudio()
{
    Value native = ctx.object();
    const auto contextOf = [](CallInfo& c) -> SoundContext& { return *refOf<ContextRef>(c.arg(0), &kSoundKey).context; };
    const auto wrapNode = [this](const std::shared_ptr<SoundContext>& context, SoundNode* node) {
        auto* ref = new NodeRef{context, node};
        return ctx.native(&kSoundNodeKey, ref, [](void* p) {
            auto* r = static_cast<NodeRef*>(p);
            {
                const Lock lock(r->context->graph->mutex);
                r->node->held = false;
            }
            delete r;
        }, ref);
    };
    const auto wrapBuffer = [this](std::shared_ptr<AudioSamples> samples) {
        auto* ref = new BufferRef{std::move(samples)};
        return ctx.native(&kSamplesKey, ref, [](void* p) { delete static_cast<BufferRef*>(p); }, ref);
    };
    // A method with a node: it runs with the lock of the graph.
    const auto onNode = [this, &native](const char* name, int arity, auto call) {
        method(native, name, [call](CallInfo& c) {
            NodeRef& ref = refOf<NodeRef>(c.arg(0), &kSoundNodeKey);
            const Lock lock(ref.context->graph->mutex);
            return Value(call(ref, c));
        }, arity);
    };
    const auto onParam = [this, &native](const char* name, int arity, auto call) {
        method(native, name, [call](CallInfo& c) {
            NodeRef& ref = refOf<NodeRef>(c.arg(0), &kSoundNodeKey);
            const Lock lock(ref.context->graph->mutex);
            const std::size_t i = std::size_t(c.arg(1).toInt());
            if (i >= ref.node->params.size())
                return Value::undefined();
            return Value(call(ref.node->params[i], ref.context->graph->time(), c));
        }, arity);
    };

    method(native, "active", [this](CallInfo&) { return Value(host.userActive()); }, 0);
    method(native, "setHook", [this](CallInfo& c) {
        audioHook = c.arg(0);
        return Value::undefined();
    }, 1);
    method(native, "open", [this](CallInfo& c) {
        auto context = std::make_shared<SoundContext>();
        context->id = ++lastSound;
        context->graph = std::make_shared<Graph>(c.arg(0).toDouble(), c.arg(1).toInt());
        // (The audio thread calls it: the rest is for the main thread.)
        context->graph->notify = [this, live = alive, &loop = host.platform().runLoop(), weak = std::weak_ptr<SoundContext>(context)](GraphEvent&& event) {
            loop.post([this, live, weak, event = std::move(event)]() mutable {
                if (const std::shared_ptr<SoundContext> context = weak.lock(); *live && context)
                    soundEvent(*context, event);
            });
        };
        sounds.push_back(context);
        auto* ref = new ContextRef{std::move(context)};
        return ctx.native(&kSoundKey, ref, [](void* p) { delete static_cast<ContextRef*>(p); }, ref);
    }, 2);
    method(native, "id", [contextOf](CallInfo& c) { return Value(double(contextOf(c).id)); }, 1);
    method(native, "time", [contextOf](CallInfo& c) { return Value(contextOf(c).graph->time()); }, 1);
    method(native, "latency", [contextOf](CallInfo& c) {
        const SoundContext& s = contextOf(c);
        return Value(s.player && s.player->hasDevice() ? 0.02 : 0.0);
    }, 1);
    method(native, "run", [this, contextOf](CallInfo& c) {
        SoundContext& s = contextOf(c);
        if (c.arg(1).toBool()) {
            // (Each one has a thread.)
            if (!s.player && std::count_if(sounds.begin(), sounds.end(), [](const auto& w) { const auto k = w.lock(); return k && k->player; }) >= 16)
                return Value(false);
            if (!s.player)
                s.player = std::make_unique<Player>(host.platform(), s.graph);
        } else {
            s.player.reset();
            s.loud = false;
            soundChanged();
        }
        return Value(true);
    }, 2);
    // Renders for at most 20 ms. The frames that are done; -1: no memory.
    method(native, "render", [this, contextOf](CallInfo& c) {
        SoundContext& s = contextOf(c);
        Graph& g = *s.graph;
        const std::size_t length = std::size_t(c.arg(1).toDouble());
        const double stop = c.arg(2).toDouble();
        if (!s.rendered) {
            const std::size_t count = std::size_t(g.destination->channelCount);
            if (length * count > (std::size_t(1) << 28))
                return Value(-1.0);
            s.rendered = std::make_shared<AudioSamples>();
            s.rendered->rate = g.rate;
            s.rendered->channels.assign(count, std::vector<float>(length));
            g.runScript = [this, &s](int node, double time, std::vector<float>&& input) { return callScript(s, node, time, input); };
        }
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        std::size_t at = std::size_t(g.frame());
        while (at < length && double(at) < stop && std::chrono::steady_clock::now() < end) {
            const Bus& bus = g.renderBlock();
            for (std::size_t k = 0; k < s.rendered->channels.size() && int(k) < bus.channels; ++k)
                std::copy_n(bus.at(int(k)), std::min<std::size_t>(kBlock, length - at), s.rendered->channels[k].begin() + std::ptrdiff_t(at));
            at += kBlock;
        }
        return Value(double(at));
    }, 3);
    method(native, "rendered", [contextOf, wrapBuffer](CallInfo& c) { return wrapBuffer(std::exchange(contextOf(c).rendered, nullptr)); }, 1);

    // Buffers.
    method(native, "buffer", [this, wrapBuffer](CallInfo& c) {
        const double channels = c.arg(0).toDouble(), frames = c.arg(1).toDouble();
        if (channels * frames > double(1u << 28))
            throwDom("NotSupportedError", "The buffer is too large.");
        auto samples = std::make_shared<AudioSamples>();
        samples->rate = c.arg(2).toDouble();
        samples->channels.assign(std::size_t(channels), std::vector<float>(std::size_t(frames)));
        return wrapBuffer(std::move(samples));
    }, 3);
    method(native, "bufferInfo", [this](CallInfo& c) {
        const AudioSamples& s = *refOf<BufferRef>(c.arg(0), &kSamplesKey).samples;
        Value out = ctx.array();
        for (double v : {double(s.channels.size()), double(s.frames()), s.rate})
            out.push(Value(v));
        return out;
    }, 1);
    method(native, "bufferRead", [this](CallInfo& c) {
        const std::vector<float>& s = refOf<BufferRef>(c.arg(0), &kSamplesKey).samples->channels.at(std::size_t(c.arg(1).toInt()));
        Value buffer = ctx.newArrayBuffer(s.size() * 4);
        if (!s.empty())
            std::memcpy(buffer.bytes().data, s.data(), s.size() * 4);
        return buffer;
    }, 2);
    // The channels that the script has seen, after the count. A graph can have the samples: a change goes to a copy.
    method(native, "bufferWrite", [](CallInfo& c) {
        std::shared_ptr<AudioSamples>& samples = refOf<BufferRef>(c.arg(0), &kSamplesKey).samples;
        const Value list = c.arg(1);
        bool own = samples.use_count() == 1;
        for (std::size_t i = 0; i < samples->channels.size(); ++i) {
            const Value v = list.get(std::uint32_t(i + 1));
            const Value::Bytes b = v.isObject() ? v.bytes() : Value::Bytes();
            if (b.size == 0 || b.size != samples->frames() * 4 || std::memcmp(b.data, samples->channels[i].data(), b.size) == 0)
                continue;
            if (!own)
                samples = std::make_shared<AudioSamples>(*samples), own = true;
            std::memcpy(samples->channels[i].data(), b.data, b.size);
        }
        return Value::undefined();
    }, 2);
    method(native, "decode", [this, contextOf, wrapBuffer](CallInfo& c) {
        const Value::Bytes b = c.arg(1).bytes();
        std::string bytes(reinterpret_cast<const char*>(b.data), b.size);
        const std::uint64_t id = ++lastDecode;
        decodes[id] = c.arg(2);
        platform::Platform& platform = host.platform();
        std::thread([this, live = alive, &platform, id, rate = contextOf(c).graph->rate, bytes = std::move(bytes), wrapBuffer] {
            std::shared_ptr<AudioSamples> samples = readWav(bytes);
            if (!samples)
                samples = platform.decodeAudio(bytes);
            samples = resample(std::move(samples), rate);
            if (samples && samples->frames() == 0)
                samples.reset();
            platform.runLoop().post([this, live, id, samples = std::move(samples), wrapBuffer] {
                if (!*live)
                    return;
                const Value done = decodes[id];
                decodes.erase(id);
                const Here here(*this);
                enter();
                guarded([&] { done.call({samples ? wrapBuffer(samples) : Value::null()}); });
                leave();
                if (scriptDepth == 0)
                    microtaskCheckpoint();
            });
        }).detach();
        return Value::undefined();
    }, 3);

    // Nodes.
    method(native, "node", [wrapNode](CallInfo& c) {
        const std::shared_ptr<SoundContext>& context = refOf<ContextRef>(c.arg(0), &kSoundKey).context;
        const Lock lock(context->graph->mutex);
        return wrapNode(context, context->graph->add(NodeKind(c.arg(1).toInt()), c.arg(2).toInt(), c.arg(3).toInt()));
    }, 4);
    for (const bool listener : {false, true})
        method(native, listener ? "listener" : "destination", [wrapNode, listener](CallInfo& c) {
            const std::shared_ptr<SoundContext>& context = refOf<ContextRef>(c.arg(0), &kSoundKey).context;
            return wrapNode(context, listener ? context->graph->listener : context->graph->destination);
        }, 1);
    onNode("setChannels", 4, [](NodeRef& n, CallInfo& c) {
        n.node->channelCount = std::clamp(c.arg(1).toInt(), 1, kMaxChannels);
        n.node->channelMode = c.arg(2).toInt();
        n.node->speakers = c.arg(3).toBool();
        return Value::undefined();
    });
    onNode("connect", 4, [](NodeRef& n, CallInfo& c) {
        n.context->graph->connect(n.node, c.arg(1).toInt(), refOf<NodeRef>(c.arg(2), &kSoundNodeKey).node, c.arg(3).toInt());
        return Value::undefined();
    });
    onNode("connectParam", 4, [](NodeRef& n, CallInfo& c) {
        NodeRef& to = refOf<NodeRef>(c.arg(2), &kSoundNodeKey);
        if (to.context != n.context)
            return Value(false);
        n.context->graph->connect(n.node, c.arg(1).toInt(), to.node->params.at(std::size_t(c.arg(3).toInt())));
        return Value(true);
    });
    onNode("disconnect", 5, [](NodeRef& n, CallInfo& c) {
        SoundNode* to = c.arg(2).isObject() ? refOf<NodeRef>(c.arg(2), &kSoundNodeKey).node : nullptr;
        return Value(n.context->graph->disconnect(n.node, c.arg(1).toInt(), to, c.arg(3).toInt(), c.arg(4).toInt()));
    });
    onNode("get", 2, [](NodeRef& n, CallInfo& c) {
        const int at = c.arg(1).toInt();
        if (const double* v = numberOf(*n.node, at))
            return Value(*v);
        switch (n.node->kind) {
        case NodeKind::Buffer: return Value(static_cast<BufferNode*>(n.node)->loop ? 1.0 : 0.0);
        case NodeKind::Biquad: return Value(double(static_cast<BiquadNode*>(n.node)->type));
        case NodeKind::Panner: return Value(double(static_cast<PannerNode*>(n.node)->distanceModel));
        case NodeKind::Analyser: return Value(double(static_cast<AnalyserNode*>(n.node)->size));
        case NodeKind::Compressor: return Value(double(static_cast<CompressorNode*>(n.node)->reduction));
        default: return Value(0.0);
        }
    });
    onNode("set", 3, [](NodeRef& n, CallInfo& c) {
        const int at = c.arg(1).toInt();
        const double value = c.arg(2).toDouble();
        if (double* v = numberOf(*n.node, at)) {
            *v = value;
            if (n.node->kind == NodeKind::Delay)
                n.node->params[0].high = float(value);
            return Value::undefined();
        }
        switch (n.node->kind) {
        case NodeKind::Buffer: static_cast<BufferNode*>(n.node)->loop = value != 0; break;
        case NodeKind::Biquad: static_cast<BiquadNode*>(n.node)->type = int(value); break;
        case NodeKind::Panner: static_cast<PannerNode*>(n.node)->distanceModel = int(value); break;
        case NodeKind::Analyser: static_cast<AnalyserNode*>(n.node)->size = int(value); break;
        default: break;
        }
        return Value::undefined();
    });
    onNode("start", 4, [](NodeRef& n, CallInfo& c) {
        auto& s = static_cast<Source&>(*n.node);
        s.startTime = c.arg(1).toDouble();
        if (s.kind == NodeKind::Buffer) {
            auto& b = static_cast<BufferNode&>(s);
            b.offset = c.arg(2).toDouble();
            b.duration = c.arg(3).toDouble() < 0 ? 1e300 : c.arg(3).toDouble();
        }
        return Value(double(s.id));
    });
    onNode("stop", 2, [](NodeRef& n, CallInfo& c) {
        static_cast<Source&>(*n.node).stopTime = c.arg(1).toDouble();
        return Value::undefined();
    });
    method(native, "wave", [](CallInfo& c) {
        NodeRef& ref = refOf<NodeRef>(c.arg(0), &kSoundNodeKey);
        std::shared_ptr<const Wave> wave =
            c.arg(1).isObject() ? Wave::make(floatsOf(c.arg(1)), floatsOf(c.arg(2)), c.arg(3).toBool()) : Wave::standard(c.arg(1).toInt());
        const Lock lock(ref.context->graph->mutex);
        static_cast<OscillatorNode*>(ref.node)->wave = std::move(wave);
        return Value::undefined();
    }, 4);
    method(native, "setBuffer", [](CallInfo& c) {
        NodeRef& ref = refOf<NodeRef>(c.arg(0), &kSoundNodeKey);
        const SamplesRef samples = c.arg(1).isObject() ? SamplesRef(refOf<BufferRef>(c.arg(1), &kSamplesKey).samples) : nullptr;
        if (ref.node->kind == NodeKind::Convolver) {
            ConvolverNode made;
            made.set(samples.get(), c.arg(2).toBool(), ref.context->graph->rate);
            const Lock lock(ref.context->graph->mutex);
            auto& node = static_cast<ConvolverNode&>(*ref.node);
            node.parts.swap(made.parts);
            node.responseChannels = made.responseChannels;
            node.tail = made.tail;
            return Value::undefined();
        }
        const Lock lock(ref.context->graph->mutex);
        static_cast<BufferNode*>(ref.node)->buffer = samples;
        return Value::undefined();
    }, 3);
    onNode("curve", 2, [](NodeRef& n, CallInfo& c) {
        static_cast<ShaperNode*>(n.node)->curve = floatsOf(c.arg(1));
        return Value::undefined();
    });
    onNode("iir", 3, [](NodeRef& n, CallInfo& c) {
        auto& f = static_cast<IirNode&>(*n.node);
        for (int i = 0; i < 2; ++i) {
            const Value::Bytes b = c.arg(std::size_t(1 + i)).bytes();
            std::vector<double>& to = i ? f.back : f.forward;
            to.resize(b.size / 8);
            std::memcpy(to.data(), b.data, to.size() * 8);
        }
        return Value::undefined();
    });
    onNode("response", 4, [](NodeRef& n, CallInfo& c) {
        const Value::Bytes hertz = c.arg(1).bytes(), magnitude = c.arg(2).bytes(), phase = c.arg(3).bytes();
        static_cast<BiquadNode*>(n.node)->response(reinterpret_cast<const float*>(hertz.data), reinterpret_cast<float*>(magnitude.data),
                                                   reinterpret_cast<float*>(phase.data), int(hertz.size / 4), n.context->graph->rate);
        return Value::undefined();
    });
    onNode("script", 4, [](NodeRef& n, CallInfo& c) {
        auto& s = static_cast<ScriptNode&>(*n.node);
        s.size = c.arg(1).toInt(), s.inChannels = c.arg(2).toInt(), s.outChannels = c.arg(3).toInt();
        return Value(double(s.id));
    });
    onNode("analyse", 3, [](NodeRef& n, CallInfo& c) {
        auto& a = static_cast<AnalyserNode&>(*n.node);
        const int what = c.arg(1).toInt();
        const Value::Bytes to = c.arg(2).bytes();
        std::vector<float> values;
        if (what < 2) {
            values.resize(std::size_t(a.size));
            a.wave(values.data(), a.size);
        } else {
            a.spectrum(values);
        }
        if (what % 2 == 0) {
            std::memcpy(to.data, values.data(), std::min(to.size, values.size() * 4));
            return Value::undefined();
        }
        for (std::size_t i = 0; i < std::min(to.size, values.size()); ++i) {
            const double v = what == 1 ? 128 * (1 + double(values[i])) : 255 / (a.high - a.low) * (double(values[i]) - a.low);
            to.data[i] = static_cast<std::uint8_t>(v > 255 ? 255 : v > 0 ? v : 0);
        }
        return Value::undefined();
    });

#if WEBKIT_WITH_MEDIA_CAPTURE
    if (streamTools.isObject())
        native.set("streams", streamTools);
    method(native, "streamSource", [](CallInfo& c) {
        NodeRef& ref = refOf<NodeRef>(c.arg(0), &kSoundNodeKey);
        const auto queue = std::make_shared<SoundQueue>();
        // (The queue has what listens: both go with the node.)
        queue->from = media::Track::listen(trackOf(c.arg(1)), [weak = std::weak_ptr<SoundQueue>(queue)](const float* stereo, int frames) {
            if (const auto q = weak.lock())
                q->push(stereo, frames);
        });
        const Lock lock(ref.context->graph->mutex);
        static_cast<StreamNode*>(ref.node)->queue = queue;
        return Value::undefined();
    }, 2);
    method(native, "streamTap", [this](CallInfo& c) {
        NodeRef& ref = refOf<NodeRef>(c.arg(0), &kSoundNodeKey);
        const auto feed = std::make_shared<media::Feed>();
        auto track = std::make_shared<media::Track>(feed, false);
        const Lock lock(ref.context->graph->mutex);
        // (A graph with another rate: the last frame again, or one left out.)
        static_cast<TapNode*>(ref.node)->feed = feed;
        static_cast<TapNode*>(ref.node)->sink = [weak = std::weak_ptr<media::Feed>(feed), rate = ref.context->graph->rate, at = 0.0](const float* stereo, int frames) mutable {
            const auto f = weak.lock();
            if (!f)
                return;
            if (rate == 48000)
                return f->push(stereo, frames);
            std::vector<float> out;
            for (; at < frames; at += rate / 48000)
                out.insert(out.end(), {stereo[2 * int(at)], stereo[2 * int(at) + 1]});
            at -= frames;
            f->push(out.data(), int(out.size() / 2));
        };
        return wrapTrack(ctx, std::move(track));
    }, 1);
#endif

    // AudioParams.
    onParam("param", 2, [](Param& p, double, CallInfo&) { return Value(double(std::clamp(p.value, p.low, p.high))); });
    onParam("setParam", 3, [](Param& p, double now, CallInfo& c) {
        p.set(float(c.arg(2).toDouble()), now);
        return Value::undefined();
    });
    onParam("paramRange", 2, [this](Param& p, double, CallInfo& c) {
        const NodeKind kind = refOf<NodeRef>(c.arg(0), &kSoundNodeKey).node->kind;
        Value out = ctx.array();
        for (float v : {p.value, p.low, p.high})
            out.push(Value(double(v)));
        out.push(Value(p.audioRate));
        out.push(Value(kind == NodeKind::Buffer || kind == NodeKind::Compressor));
        return out;
    });
    onParam("paramRate", 3, [](Param& p, double, CallInfo& c) {
        p.audioRate = c.arg(2).toBool();
        return Value::undefined();
    });
    onParam("paramEvent", 7, [](Param& p, double now, CallInfo& c) {
        Param::Event e{Param::Kind(c.arg(2).toInt()), c.arg(4).toDouble()};
        e.value = float(c.arg(3).toDouble());
        e.constant = c.arg(5).toDouble();
        e.curve = floatsOf(c.arg(6));
        p.insert(std::move(e), now);
        return Value::undefined();
    });
    onParam("paramCancel", 4, [](Param& p, double now, CallInfo& c) {
        if (c.arg(3).toBool())
            p.hold(c.arg(2).toDouble(), now);
        else
            p.cancel(c.arg(2).toDouble());
        return Value::undefined();
    });

    global.defineProperty("__webAudio", native, script::PropertyFlags::Configurable);
    static EmbeddedScript code;
    runEmbedded(code, std::string_view(kWebAudioScript, kWebAudioScriptSize), "webkit:web-audio");
}

/// The script of a ScriptProcessorNode takes a block and gives one.
std::vector<float> Bindings::Impl::callScript(SoundContext& s, int node, double time, const std::vector<float>& input)
{
    std::vector<float> out;
    if (!audioHook.isFunction())
        return out;
    const Here here(*this);
    enter();
    guarded([&] {
        Value buffer = ctx.newArrayBuffer(input.size() * 4);
        if (!input.empty())
            std::memcpy(buffer.bytes().data, input.data(), input.size() * 4);
        out = floatsOf(audioHook.call({Value(double(s.id)), str("script"), Value(double(node)), Value(time), buffer}));
    });
    leave();
    if (scriptDepth == 0)
        microtaskCheckpoint();
    return out;
}

void Bindings::Impl::soundEvent(SoundContext& s, GraphEvent& event)
{
    if (event.kind == GraphEvent::Sound) {
        s.loud = event.on && s.player;
        soundChanged();
    } else if (event.kind == GraphEvent::Script) {
        const std::shared_ptr<Graph> graph = s.graph;
        std::vector<float> out = callScript(s, event.node, event.time, event.samples);
        const Lock lock(graph->mutex);
        if (const auto it = graph->nodes.find(event.node); it != graph->nodes.end())
            if (auto& ready = static_cast<ScriptNode&>(*it->second).ready; ready.size() < 4 && !out.empty())
                ready.push_back(std::move(out));
    } else if (audioHook.isFunction()) {
        const Here here(*this);
        enter();
        guarded([&] { audioHook.call({Value(double(s.id)), str("ended"), Value(double(event.node))}); });
        leave();
        if (scriptDepth == 0)
            microtaskCheckpoint();
    }
}

void Bindings::Impl::soundChanged()
{
    std::erase_if(sounds, [](const auto& w) { return w.expired(); });
    host.scriptSound(std::any_of(sounds.begin(), sounds.end(), [](const auto& w) { const auto s = w.lock(); return s && s->loud; }));
}

/// The document goes: no more sound.
void Bindings::Impl::stopSounds()
{
    for (const auto& w : sounds)
        if (const auto s = w.lock())
            s->player.reset();
}

}  // namespace webkit
