// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/peer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>

#include "crypt/random.hpp"

namespace webkit::rtc {

namespace {

double milliseconds() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::uint64_t newId()
{
    static std::atomic<std::uint64_t> last{0};
    return ++last;
}

/// The seconds since 1900, in units of 2^-32 s.
std::uint64_t networkTime()
{
    const double s = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count() + 2208988800.0;
    return std::uint64_t(s) << 32 | std::uint64_t((s - double(std::uint64_t(s))) * 4294967296.0);
}

enum Control : std::uint8_t { SenderReport = 200, ReceiverReport = 201, Description = 202, Goodbye = 203, TransportFeedback = 205, PayloadFeedback = 206 };

}  // namespace

/// A media line with what it does now.
struct Peer::Line
{
    MediaLine d;
    LineStats stats;

    // Out.
    std::shared_ptr<media::SoundSink> listening;
    struct Sound
    {
        std::mutex mutex;
        std::vector<float> stereo;
    };
    std::shared_ptr<Sound> sound;
    Downsampler down;
    std::vector<float> mono;
    std::unique_ptr<platform::VideoEncoder> encoder;
    int width = 0, height = 0, bitrate = 800000, encoderBitrate = 0;
    std::uint64_t shown = ~std::uint64_t(0);
    double lastFrame = 0, begun = 0;
    bool wantsKey = true, brokenEncoder = false;
    std::uint16_t sequence = 0;
    std::uint32_t timeBase = 0, soundTime = 0, lastTime = 0;
    std::map<std::uint16_t, Bytes> history;  ///< the sealed packets of the last pictures
    std::deque<std::uint16_t> historyOrder;

    // In.
    std::uint32_t remote = 0;  ///< the source of now
    bool heard = false;
    std::int64_t highest = -1, first = -1;
    std::uint64_t count = 0, countBefore = 0;
    std::int64_t expectedBefore = 0;
    double jitter = 0, transitBefore = 0, reportCame = 0;
    std::uint32_t reportTime = 0;
    VideoQueue video;
    SoundOrder order;
    Upsampler up;
    std::unique_ptr<platform::VideoDecoder> videoDecoder;
    std::unique_ptr<platform::SoundDecoder> soundDecoder;
    std::uint32_t source() const { return d.ssrc; }
};

Peer::Peer(platform::Platform& platform, std::shared_ptr<DatagramNetwork> network, std::shared_ptr<const Certificate> certificate, Events events)
    : platform_(platform), network_(std::move(network)), certificate_(std::move(certificate)), events_(std::move(events)), id_(newId()), self_(std::make_shared<Peer*>(this))
{
    std::uint8_t name[8];
    crypto::randomBytes(name, sizeof name);
    for (const std::uint8_t b : name)
        cname_ += char('a' + b % 26);
    Ice::Events e;
    e.send = [this](const Address& to, Bytes d) { network_->send(id_, to.ip, to.port, std::string(textOf(d))); };
    e.candidate = [this](const Candidate& c) {
        const auto name = std::find_if(names_.begin(), names_.end(), [&](const auto& n) { return n.second == c.address; });
        events_.candidate(c, name == names_.end() ? std::string() : name->first);
    };
    e.gathered = [this] { events_.gathered(); };
    e.state = [this](Ice::State s) { events_.ice(s); };
    e.data = [this](View d) { transport(d, milliseconds()); };
    ice_ = std::make_unique<Ice>(std::move(e));
    thread_ = std::thread([this] { run(); });
}

Peer::~Peer()
{
    {
        const std::lock_guard<std::mutex> lock(*selfMutex_);
        *self_ = nullptr;
    }
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
    if (dtls_)
        dtls_->close();
    network_->close(id_);
}

// ------------------------------------------------------------------------------------------------ thread ---

void Peer::post(std::function<void()> task)
{
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        tasks_.push_back(std::move(task));
    }
    wake_.notify_all();
}

template <class T>
T Peer::ask(std::function<T()> f)
{
    std::promise<T> promise;
    post([&] { promise.set_value(f()); });
    return promise.get_future().get();
}

void Peer::run()
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        const auto ready = [&] { return stop_ || !tasks_.empty(); };
        if (active_)
            wake_.wait_for(lock, std::chrono::milliseconds(10), ready);
        else
            wake_.wait(lock, ready);
        while (!tasks_.empty() && !stop_) {
            const std::function<void()> task = std::move(tasks_.front());
            tasks_.pop_front();
            lock.unlock();
            task();
            lock.lock();
        }
        if (stop_)
            break;
        lock.unlock();
        tick(milliseconds());
        lock.lock();
    }
    lock.unlock();
    for (const auto& l : lines_)  // (what comes from other threads ends)
        l->listening.reset();
}

Peer::Credentials Peer::credentials()
{
    return ask<Credentials>([this] { return Credentials{ice_->userFragment(), ice_->password()}; });
}

Peer::Credentials Peer::restartIce()
{
    return ask<Credentials>([this] {
        ice_->restart();
        return Credentials{ice_->userFragment(), ice_->password()};
    });
}

void Peer::gather(std::vector<Server> servers, bool relayOnly)
{
    post([this, servers = std::move(servers), relayOnly] {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            active_ = true;
        }
        // The names of the servers first, and the port of this side.
        struct Pending
        {
            std::vector<Ice::Server> servers;
            std::vector<DatagramNetwork::Local> locals;
            std::size_t waits = 1;
        };
        const auto pending = std::make_shared<Pending>();
        const auto ready = [this, pending, relayOnly] {
            if (--pending->waits > 0)
                return;
            std::vector<Address> hosts;
            bool families[2] = {};
            for (const DatagramNetwork::Local& l : pending->locals) {
                hosts.push_back({l.ip, l.port});
                names_.emplace_back(l.name, hosts.back());
                families[l.ip.find(':') != std::string::npos] = true;
            }
            std::erase_if(pending->servers, [&](const Ice::Server& s) { return !families[s.address.ip.find(':') != std::string::npos]; });
            open_ = true;
            ice_->gather(hosts, pending->servers, relayOnly, milliseconds());
            for (const auto& f : std::exchange(whenOpen_, {}))
                f();
        };
        // (A callback of the network can come when this is gone.)
        const auto here = [self = self_, mutex = selfMutex_](auto f) {
            const std::lock_guard<std::mutex> lock(*mutex);
            if (*self)
                (*self)->post(std::move(f));
        };
        DatagramNetwork::Events e;
        e.opened = [here, pending, ready](std::vector<DatagramNetwork::Local> locals) {
            here([pending, ready, locals = std::move(locals)]() mutable {
                pending->locals = std::move(locals);
                ready();
            });
        };
        e.received = [this, here](const std::string& ip, std::uint16_t port, std::string bytes) {
            here([this, from = Address{ip, port}, bytes = std::move(bytes)]() mutable { datagram(from, std::move(bytes), milliseconds()); });
        };
        for (const Server& s : servers) {
            ++pending->waits;
            network_->resolve(s.host, [here, pending, ready, s](std::vector<std::string> ips) {
                here([pending, ready, s, ips = std::move(ips)] {
                    // (One address of each family.)
                    bool families[2] = {};
                    for (const std::string& ip : ips)
                        if (!std::exchange(families[ip.find(':') != std::string::npos], true))
                            pending->servers.push_back({{ip, s.port}, s.turn, s.username, s.credential});
                    ready();
                });
            });
        }
        network_->open(id_, std::move(e));
    });
}

void Peer::setRemote(Credentials c, Bytes fingerprint, bool client, bool controlling, bool data)
{
    post([this, c = std::move(c), fingerprint = std::move(fingerprint), client, controlling, data] {
        const double now = milliseconds();
        wantsData_ = wantsData_ || data;
        if (!dtls_) {
            ice_->setControlling(controlling);
            Dtls::Events e;
            e.send = [this](Bytes d) { ice_->send(d); };
            e.data = [this](View d) {
                if (sctp_)
                    sctp_->receive(d, milliseconds());
            };
            e.connected = [this] {
                const Bytes keys = dtls_->srtpKeys();
                const View k(keys);
                const bool client = dtls_->isClient();
                out_ = std::make_unique<Srtp>(k.subspan(client ? 0 : 16, 16), k.subspan(client ? 32 : 46, 14));
                in_ = std::make_unique<Srtp>(k.subspan(client ? 16 : 0, 16), k.subspan(client ? 46 : 32, 14));
                events_.dtls(Dtls::State::Connected);
                begin(milliseconds());
            };
            e.closed = [this] { events_.dtls(dtls_->state()); };
            dtls_ = std::make_unique<Dtls>(client, certificate_, fingerprint, std::move(e));
        }
        ice_->setRemote(c.userFragment, c.password);
        begin(now);
    });
}

/// SCTP begins when DTLS is there and the description has data.
void Peer::begin(double now)
{
    if (!wantsData_ || !dtls_ || dtls_->state() != Dtls::State::Connected)
        return;
    if (!sctp_) {
        Sctp::Events e;
        e.send = [this](Bytes d) { dtls_->write(d); };
        e.connected = [this] { events_.dataReady(); };
        e.opened = events_.channelOpened;
        e.accepted = events_.channelAccepted;
        e.message = events_.message;
        e.closed = events_.channelClosed;
        e.sent = events_.sent;
        e.aborted = [this] { events_.dtls(Dtls::State::Closed); };
        sctp_ = std::make_unique<Sctp>(std::move(e));
        sctp_->start(now);
    }
}

void Peer::addCandidate(Candidate c)
{
    post([this, c = std::move(c)]() mutable {
        const auto add = [this](const Candidate& c) {
            if (open_)
                ice_->addRemote(c);
            else
                whenOpen_.push_back([this, c] { ice_->addRemote(c); });
        };
        if (!ipBytes(c.address.ip).empty())
            return add(c);
        const std::string host = c.address.ip;
        if (host.empty() || host.size() > 255)
            return;
        network_->resolve(host, [self = self_, mutex = selfMutex_, add, c](std::vector<std::string> ips) {
            const std::lock_guard<std::mutex> lock(*mutex);
            if (*self)
                (*self)->post([add, c, ips = std::move(ips)]() mutable {
                    for (std::size_t i = 0; i < std::min<std::size_t>(ips.size(), 4); ++i) {
                        c.address.ip = ips[i];
                        add(c);
                    }
                });
        });
    });
}

void Peer::setLines(std::vector<MediaLine> lines)
{
    post([this, lines = std::move(lines)] {
        std::vector<std::unique_ptr<Line>> before = std::move(lines_);
        lines_.clear();
        for (const MediaLine& d : lines) {
            const auto old = std::find_if(before.begin(), before.end(), [&](const auto& l) { return l && l->d.mid == d.mid; });
            std::unique_ptr<Line> line = old == before.end() ? std::make_unique<Line>() : std::move(*old);
            Line& l = *line;
            if (l.sequence == 0) {
                crypto::randomBytes(&l.sequence, sizeof l.sequence);
                l.sequence = std::uint16_t(l.sequence & 0x7fff) | 1;
                crypto::randomBytes(&l.timeBase, sizeof l.timeBase);
                l.soundTime = l.timeBase;
            }
            if (l.d.track != d.track || !l.listening) {
                l.listening.reset();
                l.shown = ~std::uint64_t(0);
                l.wantsKey = true;
                if (d.track && !d.video) {
                    if (!l.sound)
                        l.sound = std::make_shared<Line::Sound>();
                    l.listening = media::Track::listen(d.track, [sound = l.sound](const float* stereo, int frames) {
                        const std::lock_guard<std::mutex> lock(sound->mutex);
                        if (sound->stereo.size() < 48000)  // (0.5 s, before the connection is there)
                            sound->stereo.insert(sound->stereo.end(), stereo, stereo + 2 * frames);
                    });
                }
            }
            l.d = d;
            l.stats.mid = d.mid;
            l.stats.video = d.video;
            lines_.push_back(std::move(line));
        }
    });
}

void Peer::openChannel(std::uint16_t stream, Sctp::Channel channel, bool announced)
{
    post([this, stream, channel = std::move(channel), announced] {
        if (sctp_)
            sctp_->open(stream, channel, announced, milliseconds());
    });
}

void Peer::write(std::uint16_t stream, bool text, Bytes data)
{
    post([this, stream, text, data = std::move(data)] {
        if (sctp_)
            sctp_->write(stream, text, data, milliseconds());
    });
}

void Peer::closeChannel(std::uint16_t stream)
{
    post([this, stream] {
        if (sctp_)
            sctp_->close(stream, milliseconds());
    });
}

PeerStats Peer::stats()
{
    return ask<PeerStats>([this] {
        PeerStats out;
        for (const auto& l : lines_)
            out.lines.push_back(l->stats);
        out.path = ice_->selected();
        return out;
    });
}

// ----------------------------------------------------------------------------------------------- packets ---

void Peer::datagram(const Address& from, std::string bytes, double now) { ice_->receive(from, viewOf(bytes), now); }

/// What came through ICE: the first byte says what it is (RFC 7983).
void Peer::transport(View d, double now)
{
    if (d[0] >= 20 && d[0] <= 63) {
        if (dtls_)
            dtls_->receive(d, now);
    } else if (d[0] >= 128 && d[0] <= 191 && in_ && d.size() > 12) {
        Bytes plain;
        if (d[1] >= 192 && d[1] <= 223) {
            if (in_->openControl(d, plain))
                control(plain, now);
        } else if (in_->open(d, plain)) {
            media(plain, now);
        }
    }
}

void Peer::tick(double now)
{
    ice_->tick(now);
    if (dtls_ && !dtlsStarted_ && ice_->state() == Ice::State::Connected) {
        dtlsStarted_ = true;
        dtls_->start(now);
    }
    if (dtls_)
        dtls_->tick(now);
    if (sctp_)
        sctp_->tick(now);
    if (!out_ || dtls_->state() != Dtls::State::Connected)
        return;
    for (const auto& line : lines_) {
        Line& l = *line;
        sendLine(l, now);
        if (!l.d.video || !l.heard)
            continue;
        // Pictures that are complete, and what is missing.
        while (std::optional<VideoQueue::Picture> p = l.video.next(now)) {
            if (!l.videoDecoder)
                l.videoDecoder = platform_.createVideoDecoder();
            const auto show = [&](std::shared_ptr<const platform::VideoFrame> frame) {
                ++l.stats.framesReceived;
                if (l.d.feed)
                    l.d.feed->push(std::move(frame));
            };
            if (!l.videoDecoder || !l.videoDecoder->decode(p->data, now / 1000, show))
                l.video.broken();
        }
        if (const std::vector<std::uint16_t> missing = l.video.missing(now); !missing.empty()) {
            Writer w;
            w.u8(0x81).u8(TransportFeedback).u16(2 + missing.size()).u32(l.source()).u32(l.remote);
            for (const std::uint16_t n : missing)
                w.u16(n).u16(0);
            sendControl(w.out);
        }
        if (l.video.needsKey(now)) {
            Writer w;
            w.u8(0x81).u8(PayloadFeedback).u16(2).u32(l.source()).u32(l.remote);
            sendControl(w.out);
        }
    }
    if (now >= reportAt_) {
        reportAt_ = now + 1000;
        report(now);
    }
}

// --------------------------------------------------------------------------------------------------- out ---

void Peer::sendRtp(Line& l, Packet p)
{
    p.payload = std::uint8_t(l.d.payload);
    p.ssrc = l.d.ssrc;
    p.sequence = l.sequence++;
    p.mid = l.d.mid;
    l.lastTime = p.time;
    Bytes sealed = out_->protect(makeRtp(p, l.d.midExtension));
    ++l.stats.packetsSent;
    l.stats.bytesSent += p.data.size();
    ice_->send(sealed);
    if (l.d.video) {
        l.history[p.sequence] = std::move(sealed);
        l.historyOrder.push_back(p.sequence);
        if (l.historyOrder.size() > 600) {
            l.history.erase(l.historyOrder.front());
            l.historyOrder.pop_front();
        }
    }
}

void Peer::sendLine(Line& l, double now)
{
    if (!l.d.track || l.d.codec == Codec::None)
        return;
    if (!l.d.video) {
        std::vector<float> stereo;
        {
            const std::lock_guard<std::mutex> lock(l.sound->mutex);
            stereo.swap(l.sound->stereo);
        }
        l.down.add(stereo.data(), int(stereo.size() / 2), l.mono);
        std::size_t at = 0;
        for (; at + 160 <= l.mono.size(); at += 160) {  // (20 ms)
            Packet p;
            p.time = l.soundTime;
            for (std::size_t i = 0; i < 160; ++i)
                p.data.push_back(toMuLaw(l.mono[at + i]));
            l.soundTime += 160;
            sendRtp(l, std::move(p));
        }
        l.mono.erase(l.mono.begin(), l.mono.begin() + std::ptrdiff_t(at));
        return;
    }
    if (now - l.lastFrame < 28 || l.brokenEncoder)
        return;
    std::uint64_t count = 0;
    const std::shared_ptr<const platform::VideoFrame> frame = l.d.track->picture(&count);
    // (A picture that stays goes again one time in a second, and when the peer needs a key picture.)
    if (!frame || (count == l.shown && !l.wantsKey && now - l.lastFrame < 1000))
        return;
    const int most = std::clamp(frame->width * frame->height * 5, 300000, 4000000);
    l.bitrate = std::min(l.bitrate, l.d.bitrate > 0 ? std::min(most, l.d.bitrate) : most);
    if (!l.encoder || l.width != frame->width || l.height != frame->height) {
        l.encoder = platform_.createVideoEncoder(frame->width, frame->height, l.bitrate);
        l.width = frame->width, l.height = frame->height;
        l.encoderBitrate = l.bitrate;
        l.wantsKey = true;
        if (!l.encoder) {
            l.brokenEncoder = true;
            return;
        }
    }
    if (std::abs(l.bitrate - l.encoderBitrate) > l.encoderBitrate / 8) {
        l.encoder->setBitrate(l.bitrate);
        l.encoderBitrate = l.bitrate;
    }
    if (l.begun == 0)
        l.begun = now;
    std::string picture;
    if (!l.encoder->encode(*frame, l.wantsKey, now / 1000, picture)) {
        l.encoder.reset();
        l.brokenEncoder = l.stats.framesSent == 0;
        return;
    }
    l.shown = count;
    l.lastFrame = now;
    if (picture.empty())
        return;
    l.wantsKey = false;
    ++l.stats.framesSent;
    std::vector<Bytes> parts = splitH264(picture);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        Packet p;
        p.time = l.timeBase + std::uint32_t(std::int64_t((now - l.begun) * 90));
        p.marker = i + 1 == parts.size();
        p.data = std::move(parts[i]);
        sendRtp(l, std::move(p));
    }
}

void Peer::sendControl(const Bytes& packet)
{
    // (A packet of RTCP begins with a report.)
    Writer w;
    if (packet[1] != SenderReport && packet[1] != ReceiverReport)
        w.u8(0x80).u8(ReceiverReport).u16(1).add(View(packet).subspan(4, 4));
    w.add(packet);
    ice_->send(out_->protectControl(w.out));
}

/// The reports of all lines, each second.
void Peer::report(double now)
{
    for (const auto& line : lines_) {
        Line& l = *line;
        const bool sends = l.d.track && l.stats.packetsSent > 0;
        if (!sends && !l.heard)
            continue;
        Writer w;
        w.u8(0x80 | (l.heard ? 1 : 0)).u8(sends ? SenderReport : ReceiverReport).u16(0).u32(l.source());
        if (sends)
            w.number(networkTime(), 8).u32(l.d.video ? l.timeBase + std::uint32_t(std::int64_t((now - l.begun) * 90)) : l.lastTime).u32(l.stats.packetsSent).u32(l.stats.bytesSent);
        if (l.heard) {
            const std::int64_t expected = l.highest - l.first + 1;
            const std::int64_t lost = std::max<std::int64_t>(0, expected - std::int64_t(l.count));
            const std::int64_t expectedNow = expected - l.expectedBefore, lostNow = std::max<std::int64_t>(0, expectedNow - std::int64_t(l.count - l.countBefore));
            l.expectedBefore = expected, l.countBefore = l.count;
            l.stats.packetsLost = std::uint64_t(lost);
            w.u32(l.remote).u8(expectedNow > 0 ? std::min<std::int64_t>(255, lostNow * 256 / expectedNow) : 0).number(std::uint64_t(std::min<std::int64_t>(lost, 0x7fffff)), 3);
            w.u32(std::uint64_t(l.highest - 65536)).u32(std::uint64_t(l.jitter)).u32(l.reportTime);
            w.u32(l.reportCame > 0 ? std::uint64_t((now - l.reportCame) * 65.536) : 0);
        }
        w.patch(2, w.out.size() / 4 - 1, 2);
        // The name of the source.
        const std::size_t at = w.out.size();
        w.u8(0x81).u8(Description).u16(0).u32(l.source()).u8(1).u8(cname_.size()).add(cname_).u8(0);
        while (w.out.size() % 4)
            w.u8(0);
        w.patch(at + 2, (w.out.size() - at) / 4 - 1, 2);
        sendControl(w.out);
    }
}

// ---------------------------------------------------------------------------------------------------- in ---

Peer::Line* Peer::lineOf(const Packet& p)
{
    if (!p.mid.empty())
        for (const auto& l : lines_)
            if (l->d.mid == p.mid)
                return l.get();
    for (const auto& l : lines_)
        if ((l->heard && l->remote == p.ssrc) || std::find(l->d.remoteSsrcs.begin(), l->d.remoteSsrcs.end(), p.ssrc) != l->d.remoteSsrcs.end())
            return l.get();
    Line* only = nullptr;
    for (const auto& l : lines_)
        if (l->d.feed && l->d.payloads.count(p.payload)) {
            if (only)
                return nullptr;
            only = l.get();
        }
    return only;
}

void Peer::media(View bytes, double now)
{
    const int extension = lines_.empty() ? 0 : lines_[0]->d.midExtension;
    std::optional<Packet> p = parseRtp(bytes, extension);
    Line* l = p ? lineOf(*p) : nullptr;
    if (!l || !l->d.feed)
        return;
    const auto codec = l->d.payloads.find(p->payload);
    if (codec == l->d.payloads.end())
        return;
    if (!l->heard || l->remote != p->ssrc) {
        const bool first = !l->heard;
        l->heard = true;
        l->remote = p->ssrc;
        l->highest = l->first = unwrap(p->sequence, -1);
        l->count = l->countBefore = 0;
        l->expectedBefore = 0;
        l->video = VideoQueue();
        l->order = SoundOrder();
        if (first)
            events_.unmuted(l->d.mid);
    }
    l->highest = std::max(l->highest, unwrap(p->sequence, l->highest));
    ++l->count;
    ++l->stats.packetsReceived;
    l->stats.bytesReceived += p->data.size();
    // The change of the time on the way (RFC 3550, A.8).
    const double rate = codec->second == Codec::H264 ? 90 : codec->second == Codec::Opus ? 48 : 8;
    const double transit = now * rate - p->time;
    if (l->transitBefore != 0)
        l->jitter += (std::min(std::abs(transit - l->transitBefore), 1e6) - l->jitter) / 16;
    l->transitBefore = transit;
    if (codec->second == Codec::H264) {
        l->video.add(std::move(*p), now);
        return;
    }
    l->order.add(std::move(*p), [&](const Packet& packet) {
        std::vector<float> stereo;
        const auto kind = l->d.payloads.find(packet.payload);
        if (kind != l->d.payloads.end() && kind->second == Codec::Opus) {
            if (!l->soundDecoder)
                l->soundDecoder = platform_.createSoundDecoder();
            if (!l->soundDecoder || !l->soundDecoder->decode(std::string(textOf(packet.data)), stereo))
                return;
        } else {
            std::vector<float> mono;
            for (const std::uint8_t b : packet.data)
                mono.push_back(fromMuLaw(b));
            l->up.add(mono, stereo);
        }
        l->d.feed->push(stereo.data(), int(stereo.size() / 2));
    });
}

void Peer::control(View all, double now)
{
    Reader r(all);
    const auto sender = [&](std::uint32_t ssrc) -> Line* {
        for (const auto& l : lines_)
            if (l->d.track && l->d.ssrc == ssrc)
                return l.get();
        return nullptr;
    };
    while (r.left.size() >= 8) {
        const std::uint8_t head = r.u8(), type = r.u8();
        Reader b(r.take(4 * std::size_t(r.u16())));
        if (!r.ok || head >> 6 != 2)
            return;
        const int count = head & 31;
        const std::uint32_t from = b.u32();
        if (type == SenderReport) {
            const std::uint64_t time = b.number(8);
            for (const auto& l : lines_)
                if (l->heard && l->remote == from)
                    l->reportTime = std::uint32_t(time >> 16), l->reportCame = now;
            b.take(12);
        }
        if (type == SenderReport || type == ReceiverReport) {
            for (int i = 0; i < count && b.left.size() >= 24; ++i) {
                Line* l = sender(b.u32());
                const int lost = b.u8();
                b.take(19);
                if (!l || !l->d.video)
                    continue;
                // The bitrate follows the losses: slowly up, fast down.
                if (lost > 26)
                    l->bitrate = std::max(100000, l->bitrate * (512 - lost) / 512);
                else if (lost < 6)
                    l->bitrate = l->bitrate + l->bitrate / 12;
            }
        } else if (type == TransportFeedback && count == 1) {
            Line* l = sender(b.u32());
            while (l && b.left.size() >= 4) {
                const std::uint16_t first = b.u16(), more = b.u16();
                for (int i = 0; i <= 16; ++i)
                    if (i == 0 || (more >> (i - 1) & 1))
                        if (const auto p = l->history.find(std::uint16_t(first + i)); p != l->history.end())
                            ice_->send(p->second);
            }
        } else if (type == PayloadFeedback) {
            const std::uint32_t about = b.u32();
            if (count == 1) {
                if (Line* l = sender(about))
                    l->wantsKey = true;
            } else if (count == 4) {  // (FIR)
                while (b.left.size() >= 8) {
                    if (Line* l = sender(b.u32()))
                        l->wantsKey = true;
                    b.u32();
                }
            } else if (count == 15 && textOf(b.take(4)) == "REMB") {
                const std::uint32_t v = b.u32();
                const std::uint64_t limit = std::uint64_t(v & 0x3ffff) << (v >> 18 & 63);
                for (std::uint32_t n = v >> 24; n > 0 && b.left.size() >= 4; --n)
                    if (Line* l = sender(b.u32()))
                        l->bitrate = int(std::clamp<std::uint64_t>(limit, 100000, std::uint64_t(std::max(l->bitrate, 100000))));
            }
        }
    }
}

}  // namespace webkit::rtc
