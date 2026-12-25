// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The native side of js/webrtc.js (WEBKIT_WITH_WEBRTC): the object __webrtc. The script has a number for each peer.

#include <algorithm>
#include <cstring>

#include "js/bindings_internal.hpp"
#include "js/media_stream.hpp"
#include "rtc/peer.hpp"
#include "webkit/platform.hpp"

namespace webkit {

extern const char kWebRtcScript[];
extern const std::size_t kWebRtcScriptSize;

namespace {

rtc::Bytes fromHex(const std::string& text)
{
    rtc::Bytes out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2)
        out.push_back(std::uint8_t(std::strtoul(text.substr(i, 2).c_str(), nullptr, 16)));
    return out;
}

std::string toHex(rtc::View bytes)
{
    std::string out;
    for (const std::uint8_t b : bytes) {
        if (!out.empty())
            out += ':';
        out += "0123456789ABCDEF"[b >> 4];
        out += "0123456789ABCDEF"[b & 15];
    }
    return out;
}

template <class F>
void each(const Value& list, F&& f)
{
    for (std::uint32_t i = 0, count = std::uint32_t(list.get("length").toDouble()); i < count; ++i)
        f(list.get(i));
}

}  // namespace

/// A peer of the script; it goes at close() or with the page.
struct Bindings::Impl::ScriptPeer
{
    Value heard;
    std::shared_ptr<const rtc::Certificate> certificate;
    std::unique_ptr<rtc::Peer> peer;
};

void Bindings::Impl::closePeers() { peers.clear(); }

void Bindings::Impl::installWebRtc()
{
    Value native = ctx.object();
    if (streamTools.isObject())
        native.set("streams", streamTools);
    const auto peerOf = [this](const Value& id) -> ScriptPeer& {
        const auto it = peers.find(std::uint64_t(id.toDouble()));
        if (it == peers.end())
            throwDom("InvalidStateError", "The RTCPeerConnection is closed.");
        return *it->second;
    };
    const auto credentials = [this](const rtc::Peer::Credentials& c) {
        Value out = ctx.array();
        out.push(str(c.userFragment));
        out.push(str(c.password));
        return out;
    };
    method(native, "opus", [this](CallInfo&) {
        static const bool has = host.platform().createSoundDecoder() != nullptr;
        return Value(has);
    }, 0);
    method(native, "track", [this](CallInfo& c) {
        return wrapTrack(ctx, std::make_shared<media::Track>(std::make_shared<media::Feed>(), c.arg(0).toBool()));
    }, 1);
    // create(heard): heard(kind, values...)
    method(native, "create", [this](CallInfo& c) {
        const std::shared_ptr<DatagramNetwork> network = host.datagramNetwork();
        auto made = std::make_shared<ScriptPeer>();
        made->heard = c.arg(0);
        made->certificate = rtc::makeCertificate();
        if (!network || !made->certificate)
            throwDom("NotSupportedError", "This page has no peer connections.");
        const std::uint64_t id = ++lastPeer;
        // From the thread of the peer to the script. `values` makes the arguments, on the thread of the script.
        const auto tell = [this, live = alive, &loop = host.platform().runLoop(), id](const char* kind, std::function<std::vector<Value>()> values) {
            loop.post([this, live, id, kind, values = std::move(values)] {
                if (!*live)
                    return;
                const auto it = peers.find(id);
                if (it == peers.end())
                    return;
                const std::shared_ptr<ScriptPeer> peer = it->second;  // (the script can close it)
                const Here here(*this);
                enter();
                guarded([&] {
                    std::vector<Value> all{str(kind)};
                    for (Value& v : values())
                        all.push_back(std::move(v));
                    peer->heard.call(all);
                });
                leave();
                if (scriptDepth == 0)
                    microtaskCheckpoint();
            });
        };
        const auto number = [](double v) { return Value(v); };
        rtc::Peer::Events e;
        e.candidate = [this, tell](const rtc::Candidate& c, const std::string& name) {
            tell("candidate", [this, c, name] {
                return std::vector<Value>{str(c.type), str(c.address.ip), Value(double(c.address.port)), Value(double(c.priority)), str(c.foundation),
                                          str(c.related.ip), Value(double(c.related.port)), str(name)};
            });
        };
        e.gathered = [tell] { tell("gathered", [] { return std::vector<Value>(); }); };
        e.ice = [tell, number](rtc::Ice::State s) { tell("ice", [number, s] { return std::vector<Value>{number(int(s))}; }); };
        e.dtls = [tell, number](rtc::Dtls::State s) { tell("dtls", [number, s] { return std::vector<Value>{number(int(s))}; }); };
        e.dataReady = [tell] { tell("data", [] { return std::vector<Value>(); }); };
        e.channelOpened = [this, tell](std::uint16_t stream, const rtc::Sctp::Channel& c) {
            tell("opened", [this, stream, c] {
                return std::vector<Value>{Value(double(stream)), str(c.label), str(c.protocol), Value(c.ordered), Value(c.lifetime ? double(*c.lifetime) : -1.0),
                                          Value(c.retransmits ? double(*c.retransmits) : -1.0)};
            });
        };
        e.channelAccepted = [](std::uint16_t) {};
        e.channelClosed = [tell, number](std::uint16_t stream) { tell("closed", [number, stream] { return std::vector<Value>{number(stream)}; }); };
        e.message = [this, tell](std::uint16_t stream, bool text, rtc::Bytes data) {
            tell("message", [this, stream, text, data = std::move(data)] {
                Value buffer = ctx.newArrayBuffer(data.size());
                if (!data.empty())
                    std::memcpy(buffer.bytes().data, data.data(), data.size());
                return std::vector<Value>{Value(double(stream)), Value(text), buffer};
            });
        };
        e.sent = [tell, number](std::uint16_t stream, std::size_t bytes) {
            if (bytes > 0)
                tell("sent", [number, stream, bytes] { return std::vector<Value>{number(stream), number(double(bytes))}; });
        };
        e.unmuted = [this, tell](const std::string& mid) { tell("unmuted", [this, mid] { return std::vector<Value>{str(mid)}; }); };
        made->peer = std::make_unique<rtc::Peer>(host.platform(), network, made->certificate, std::move(e));
        peers[id] = std::move(made);
        return Value(double(id));
    }, 1);
    method(native, "close", [this](CallInfo& c) {
        peers.erase(std::uint64_t(c.arg(0).toDouble()));
        return Value::undefined();
    }, 1);
    method(native, "credentials", [peerOf, credentials](CallInfo& c) { return credentials(peerOf(c.arg(0)).peer->credentials()); }, 1);
    method(native, "restartIce", [peerOf, credentials](CallInfo& c) { return credentials(peerOf(c.arg(0)).peer->restartIce()); }, 1);
    method(native, "fingerprint", [this, peerOf](CallInfo& c) { return str(toHex(peerOf(c.arg(0)).certificate->fingerprint)); }, 1);
    // gather(peer, servers, relayOnly)
    method(native, "gather", [peerOf](CallInfo& c) {
        std::vector<rtc::Peer::Server> servers;
        each(c.arg(1), [&](const Value& s) {
            if (servers.size() < 16)
                servers.push_back({s.get("host").toString(), std::uint16_t(s.get("port").toInt()), s.get("turn").toBool(), s.get("username").toString(), s.get("credential").toString()});
        });
        peerOf(c.arg(0)).peer->gather(std::move(servers), c.arg(2).toBool());
        return Value::undefined();
    }, 3);
    // setRemote(peer, fragment, password, fingerprint, client, controlling, data)
    method(native, "setRemote", [peerOf](CallInfo& c) {
        peerOf(c.arg(0)).peer->setRemote({c.arg(1).toString(), c.arg(2).toString()}, fromHex(c.arg(3).toString()), c.arg(4).toBool(), c.arg(5).toBool(), c.arg(6).toBool());
        return Value::undefined();
    }, 7);
    // addCandidate(peer, type, address, port, priority)
    method(native, "addCandidate", [peerOf](CallInfo& c) {
        rtc::Candidate candidate;
        candidate.type = c.arg(1).toString();
        candidate.address = {c.arg(2).toString(), std::uint16_t(c.arg(3).toInt())};
        candidate.priority = std::uint32_t(c.arg(4).toDouble());
        peerOf(c.arg(0)).peer->addCandidate(std::move(candidate));
        return Value::undefined();
    }, 5);
    method(native, "setLines", [peerOf](CallInfo& c) {
        std::vector<rtc::MediaLine> lines;
        each(c.arg(1), [&](const Value& v) {
            rtc::MediaLine l;
            l.mid = v.get("mid").toString();
            l.video = v.get("video").toBool();
            if (const Value track = v.get("track"); track.isObject())
                l.track = trackOf(track);
            l.codec = rtc::Codec(v.get("codec").toInt());
            l.payload = v.get("payload").toInt() & 127;
            l.ssrc = std::uint32_t(v.get("ssrc").toDouble());
            l.midExtension = v.get("extension").toInt();
            l.bitrate = int(std::clamp(v.get("bitrate").toDouble(), 0.0, 1e8));
            if (const Value feed = v.get("feed"); feed.isObject())
                l.feed = trackOf(feed)->feed;
            const Value payloads = v.get("payloads");
            for (std::uint32_t i = 0, count = std::uint32_t(payloads.get("length").toDouble()); i + 1 < count; i += 2)
                l.payloads[payloads.get(i).toInt() & 127] = rtc::Codec(payloads.get(i + 1).toInt());
            each(v.get("ssrcs"), [&](const Value& s) { l.remoteSsrcs.push_back(std::uint32_t(s.toDouble())); });
            lines.push_back(std::move(l));
        });
        peerOf(c.arg(0)).peer->setLines(std::move(lines));
        return Value::undefined();
    }, 2);
    // openChannel(peer, stream, label, protocol, ordered, lifetime, retransmits, announced)
    method(native, "openChannel", [peerOf](CallInfo& c) {
        rtc::Sctp::Channel channel;
        channel.label = c.arg(2).toString(), channel.protocol = c.arg(3).toString();
        channel.ordered = c.arg(4).toBool();
        if (const double v = c.arg(5).toDouble(); v >= 0)
            channel.lifetime = std::uint32_t(v);
        if (const double v = c.arg(6).toDouble(); v >= 0)
            channel.retransmits = std::uint32_t(v);
        peerOf(c.arg(0)).peer->openChannel(std::uint16_t(c.arg(1).toInt()), std::move(channel), c.arg(7).toBool());
        return Value::undefined();
    }, 8);
    method(native, "write", [peerOf](CallInfo& c) {
        const auto b = c.arg(3).bytes();
        const auto* data = reinterpret_cast<const std::uint8_t*>(b.data);
        peerOf(c.arg(0)).peer->write(std::uint16_t(c.arg(1).toInt()), c.arg(2).toBool(), rtc::Bytes(data, data + b.size));
        return Value::undefined();
    }, 4);
    method(native, "closeChannel", [peerOf](CallInfo& c) {
        peerOf(c.arg(0)).peer->closeChannel(std::uint16_t(c.arg(1).toInt()));
        return Value::undefined();
    }, 2);
    // [lines, null or [relayed, round trip]]
    method(native, "stats", [this, peerOf](CallInfo& c) {
        const rtc::PeerStats stats = peerOf(c.arg(0)).peer->stats();
        Value lines = ctx.array(), out = ctx.array();
        for (const rtc::LineStats& l : stats.lines) {
            Value line = ctx.array();
            line.push(str(l.mid));
            line.push(Value(l.video));
            for (const std::uint64_t v : {l.packetsSent, l.bytesSent, l.packetsReceived, l.bytesReceived, l.packetsLost, l.framesSent, l.framesReceived})
                line.push(Value(double(v)));
            lines.push(line);
        }
        out.push(lines);
        Value path = Value::null();
        if (stats.path) {
            path = ctx.array();
            path.push(Value(stats.path->relayed));
            path.push(Value(stats.path->roundTrip));
        }
        out.push(path);
        return out;
    }, 1);
    global.defineProperty("__webrtc", native, script::PropertyFlags::Configurable);
    static EmbeddedScript code;
    runEmbedded(code, std::string_view(kWebRtcScript, kWebRtcScriptSize), "webkit:webrtc");
}

}  // namespace webkit
