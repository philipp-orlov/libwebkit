// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/sctp.hpp"

#include <algorithm>
#include <cmath>

#include "crypt/random.hpp"

namespace webkit::rtc {

namespace {

enum Chunk : std::uint8_t {
    Data = 0, Init = 1, InitAck = 2, Sack = 3, Heartbeat = 4, HeartbeatAck = 5, Abort = 6, Shutdown = 7, ShutdownAck = 8, CookieEcho = 10, CookieAck = 11,
    ShutdownComplete = 14, Reconfigure = 130, ForwardNumber = 192
};
enum Protocol : std::uint32_t { Control = 50, Text = 51, Binary = 53, EmptyText = 56, EmptyBinary = 57 };
constexpr std::size_t kPart = 1100;                 ///< the data in one packet
constexpr std::uint32_t kRoom = 1 << 20;            ///< the receive window
constexpr std::uint8_t kEnd = 1, kBegin = 2, kUnordered = 4;

/// a comes after b (the numbers wrap).
bool after(std::uint32_t a, std::uint32_t b) { return std::int32_t(a - b) > 0; }
bool after16(std::uint16_t a, std::uint16_t b) { return std::int16_t(std::uint16_t(a - b)) > 0; }

/// CRC-32C.
std::uint32_t checksum(View data)
{
    std::uint32_t crc = 0xffffffffu;
    for (const std::uint8_t b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i)
            crc = crc >> 1 ^ (crc & 1 ? 0x82F63B78u : 0);
    }
    return ~crc;
}

std::uint32_t random32()
{
    std::uint32_t v = 0;
    crypto::randomBytes(&v, sizeof v);
    return v | 1;
}

}  // namespace

Sctp::Sctp(Events events) : events_(std::move(events)), myTag_(random32()), nextNumber_(random32()), window_(4 * kPart)
{
    resetNumber_ = nextNumber_;
    forwarded_ = acked_ = nextNumber_ - 1;
}

/// A packet with these chunks. The checksum is in the byte order of the machine (RFC 9260, appendix A).
void Sctp::packet(const Bytes& chunks, std::optional<std::uint32_t> tag)
{
    Writer w;
    w.u16(5000).u16(5000).u32(tag.value_or(peerTag_)).u32(0).add(chunks);
    const std::uint32_t sum = checksum(w.out);
    for (int i = 0; i < 4; ++i)
        w.out[8 + std::size_t(i)] = std::uint8_t(sum >> (8 * i));
    events_.send(std::move(w.out));
}

void Sctp::chunk(Writer& w, std::uint8_t type, std::uint8_t flags, View body)
{
    w.u8(type).u8(flags).u16(body.size() + 4).add(body);
    while (w.out.size() % 4)
        w.u8(0);
}

// ------------------------------------------------------------------------------------------------- begin ---

void Sctp::start(double now)
{
    if (state_ != State::Closed)
        return;
    state_ = State::Waiting;
    handshakeAt_ = now;
    tick(now);
}

void Sctp::sendInit()
{
    Writer body, w;
    body.u32(myTag_).u32(kRoom).u16(65535).u16(65535).u32(forwarded_ + 1);  // (what waits has its numbers already)
    body.u16(0xC000).u16(4);                                          // forward TSN
    body.u16(0x8008).u16(6).u8(Reconfigure).u8(ForwardNumber).u16(0);  // the extensions (with 2 bytes of padding)
    chunk(w, Init, 0, body.out);
    packet(w.out, 0);
}

/// The parameters of the peer, from INIT, INIT ACK or the cookie.
void Sctp::onPeer(Reader r)
{
    peerTag_ = r.u32();
    peerRoom_ = r.u32();
    r.u32();
    cumulative_ = r.u32() - 1;
    peerResetNumber_ = cumulative_;
}

void Sctp::receive(View d, double now)
{
    if (d.size() < 16 || state_ == State::Ended)
        return;
    Bytes copy(d.begin(), d.end());
    std::fill(copy.begin() + 8, copy.begin() + 12, std::uint8_t(0));
    const std::uint32_t sum = checksum(copy);
    if (d[8] != std::uint8_t(sum) || d[9] != std::uint8_t(sum >> 8) || d[10] != std::uint8_t(sum >> 16) || d[11] != std::uint8_t(sum >> 24))
        return;
    Reader r(d);
    r.u32();
    const std::uint32_t tag = r.u32();
    r.u32();
    while (r.left.size() >= 4 && state_ != State::Ended) {
        const std::uint8_t type = r.u8(), flags = r.u8();
        const std::size_t size = r.u16();
        if (size < 4)
            return;
        const View body = r.take(size - 4);
        if (!r.ok || (type != Init && tag != myTag_))
            return;
        r.take(std::min(r.left.size(), (4 - size % 4) % 4));
        Reader b(body);
        Writer w;
        const bool open = state_ == State::Established || state_ == State::Echoed;
        switch (type) {
        case Init:
            if (body.size() >= 16) {
                // (DTLS has checked who sends: the cookie needs no signature.)
                Writer answer;
                answer.u32(myTag_).u32(kRoom).u16(65535).u16(65535).u32(forwarded_ + 1);
                answer.u16(7).u16(20).add(body.first(16));
                answer.u16(0xC000).u16(4).u16(0x8008).u16(6).u8(Reconfigure).u8(ForwardNumber).u16(0);
                chunk(w, InitAck, 0, answer.out);
                packet(w.out, b.u32());
            }
            break;
        case InitAck: {
            if (state_ != State::Waiting || body.size() < 16)
                break;
            onPeer(b);
            Reader parameters(body.subspan(16));
            while (parameters.left.size() >= 4) {
                const std::uint16_t kind = parameters.u16(), length = parameters.u16();
                const View value = parameters.take(std::size_t(std::max<int>(length, 4) - 4));
                parameters.take(std::min(parameters.left.size(), std::size_t((4 - length % 4) % 4)));
                if (kind == 7)
                    echo_.assign(value.begin(), value.end());
            }
            state_ = State::Echoed;
            handshakeAt_ = now;
            handshakeTries_ = 0;
            tick(now);
            break;
        }
        case CookieEcho:
            if (body.size() != 16)
                break;
            if (state_ == State::Closed || state_ == State::Waiting)
                onPeer(b);
            chunk(w, CookieAck, 0, {});
            packet(w.out);
            if (state_ != State::Established) {
                state_ = State::Established;
                events_.connected();
            }
            break;
        case CookieAck:
            if (state_ == State::Echoed) {
                state_ = State::Established;
                events_.connected();
            }
            break;
        case Data:
            if (open)
                onData(flags, b);
            break;
        case Sack:
            if (open)
                onAcknowledge(b, now);
            break;
        case ForwardNumber:
            if (open)
                onForward(b);
            break;
        case Reconfigure:
            if (open)
                onReconfigure(b, now);
            break;
        case Heartbeat:
            chunk(w, HeartbeatAck, 0, body);
            packet(w.out);
            break;
        case Abort:
        case Shutdown:
        case ShutdownAck:
            if (type != Abort) {
                chunk(w, type == Shutdown ? ShutdownAck : ShutdownComplete, 0, {});
                packet(w.out);
            }
            state_ = State::Ended;
            events_.aborted();
            return;
        default:
            if (!(type & 0x80))  // (the type says: stop at a chunk that is not known)
                return;
        }
    }
    if (std::exchange(ackDue_, false))
        acknowledge();
    if (state_ == State::Established)
        flush(now);
}

void Sctp::tick(double now)
{
    if ((state_ == State::Waiting || state_ == State::Echoed) && now >= handshakeAt_) {
        handshakeAt_ = now + 300 * (1 << std::min(handshakeTries_++, 4));
        if (state_ == State::Waiting) {
            sendInit();
        } else {
            Writer w;
            chunk(w, CookieEcho, 0, echo_);
            packet(w.out);
        }
    }
    if (state_ != State::Established)
        return;
    if (flight_ > 0 && now >= resendAt_) {
        // No answer: all that is on its way goes again, slowly.
        threshold_ = std::max(window_ / 2, 4 * kPart);
        window_ = kPart;
        timeout_ = std::min(timeout_ * 2, 10000.0);
        flight_ = 0;
        for (Part& p : out_)
            if (p.sent && !p.acked)
                p.again = true;
        recoverTo_.reset();
        resendAt_ = now + timeout_;
    }
    if (!resetting_.empty() && now >= resetAt_)
        resetStreams(now);
    flush(now);
}

// --------------------------------------------------------------------------------------------------- out ---

void Sctp::queue(std::uint16_t stream, std::uint32_t protocol, View data, double now)
{
    Stream& s = streams_[stream];
    const bool ordered = s.channel.ordered || protocol == Control || !s.accepted;
    const std::uint16_t order = ordered ? s.nextOut++ : std::uint16_t(0);
    const std::uint64_t message = ++nextMessage_;
    std::size_t at = 0;
    do {
        const View part = data.subspan(at, std::min(kPart, data.size() - at));
        Part p;
        p.stream = stream, p.order = order, p.protocol = protocol, p.message = message;
        p.flags = std::uint8_t((ordered ? 0 : kUnordered) | (at == 0 ? kBegin : 0) | (at + part.size() == data.size() ? kEnd : 0));
        p.data.assign(part.begin(), part.end());
        p.number = nextNumber_++;
        if (protocol != Control) {
            p.expires = s.channel.lifetime ? now + *s.channel.lifetime : 0;
            p.retransmits = s.channel.retransmits ? int(std::min(*s.channel.retransmits, 1000000u)) : -1;
        }
        out_.push_back(std::move(p));
        at += part.size();
    } while (at < data.size());
}

void Sctp::open(std::uint16_t stream, const Channel& c, bool announced, double now)
{
    Stream& s = streams_[stream];
    s = Stream();
    s.channel = c;
    s.known = true;
    s.accepted = !announced;
    if (!announced)
        return;
    const std::uint8_t kind = c.retransmits ? 1 : c.lifetime ? 2 : 0;
    Writer w;
    w.u8(3).u8(kind | (c.ordered ? 0 : 0x80)).u16(256).u32(c.retransmits ? *c.retransmits : c.lifetime.value_or(0));
    w.u16(c.label.size()).u16(c.protocol.size()).add(c.label).add(c.protocol);
    queue(stream, Control, w.out, now);
    if (state_ == State::Established)
        flush(now);
}

void Sctp::write(std::uint16_t stream, bool text, View data, double now)
{
    const std::uint8_t nothing[] = {0};
    if (data.empty())
        queue(stream, text ? EmptyText : EmptyBinary, nothing, now);
    else
        queue(stream, text ? Text : Binary, data, now);
    if (state_ == State::Established)
        flush(now);
}

/// The messages whose time or tries are over: the peer must not wait for them.
void Sctp::abandon(double now)
{
    std::set<std::uint64_t> gone;
    for (const Part& p : out_)
        if (!p.abandoned && !p.acked && ((p.expires > 0 && now > p.expires) || (p.again && p.retransmits >= 0 && p.sent > p.retransmits)))
            gone.insert(p.message);
    if (!gone.empty())
        for (Part& p : out_)
            if (gone.count(p.message) && !p.acked) {
                if (p.sent && !p.again)
                    flight_ -= std::min(flight_, p.data.size());
                p.abandoned = true;
                p.again = false;
                if (!p.sent)
                    events_.sent(p.stream, p.data.size());
            }
    // The front of the queue that nobody waits for.
    while (!out_.empty() && out_.front().abandoned) {
        const Part& p = out_.front();
        forwarded_ = p.number;
        if (!(p.flags & kUnordered))
            skipped_[p.stream] = p.order;
        out_.pop_front();
        forwardAt_ = 0;
    }
    if (after(forwarded_, acked_) && now >= forwardAt_) {
        Writer body, w;
        body.u32(forwarded_);
        for (const auto& [stream, order] : skipped_)
            body.u16(stream).u16(order);
        chunk(w, ForwardNumber, 0, body.out);
        packet(w.out);
        forwardAt_ = now + timeout_;
    }
}

void Sctp::flush(double now)
{
    abandon(now);
    const std::size_t room = std::min<std::size_t>(window_, std::max<std::size_t>(peerRoom_, flight_ == 0 ? kPart : 0));
    Writer w;
    for (Part& p : out_) {
        if (p.acked || p.abandoned || (p.sent && !p.again))
            continue;
        if (flight_ > 0 && flight_ + p.data.size() > room)
            break;
        Writer body;
        body.u32(p.number).u16(p.stream).u16(p.order).u32(p.protocol).add(p.data);
        if (!w.out.empty() && w.out.size() + body.out.size() > kPart + 32)
            packet(std::exchange(w.out, {}));
        chunk(w, Data, p.flags, body.out);
        if (!p.sent)
            events_.sent(p.stream, p.protocol == Control ? 0 : p.protocol == EmptyText || p.protocol == EmptyBinary ? 0 : p.data.size());
        if (flight_ == 0)
            resendAt_ = now + timeout_;
        flight_ += p.data.size();
        ++p.sent;
        p.again = false;
        p.missing = 0;
        p.sentAt = now;
    }
    if (!w.out.empty())
        packet(w.out);
    // The streams that close: their queue must be empty.
    if (resetting_.empty()) {
        for (auto& [id, s] : streams_)
            if (s.closing && !s.resetSent && std::none_of(out_.begin(), out_.end(), [id = id](const Part& p) { return p.stream == id; })) {
                s.resetSent = true;
                resetting_.push_back(id);
            }
        if (!resetting_.empty())
            resetStreams(now);
    }
}

void Sctp::onAcknowledge(Reader r, double now)
{
    const std::uint32_t cumulative = r.u32(), room = r.u32();
    const std::size_t gaps = r.u16();
    r.u16();
    if (r.ok && after(cumulative, acked_) && !after(cumulative, nextNumber_ - 1)) {
        acked_ = cumulative;
        if (!after(forwarded_, acked_))
            skipped_.clear();
    }
    if (!r.ok || out_.empty() || after(cumulative, nextNumber_ - 1)) {
        if (r.ok)
            peerRoom_ = room;
        return;
    }
    std::size_t acked = 0;
    const auto take = [&](Part& p) {
        if (p.acked)
            return;
        p.acked = true;
        if (!p.again && p.sent && !p.abandoned)
            flight_ -= std::min(flight_, p.data.size());
        acked += p.data.size();
        if (p.sent == 1) {
            const double trip = now - p.sentAt;
            variance_ = smooth_ == 0 ? trip / 2 : 0.75 * variance_ + 0.25 * std::abs(smooth_ - trip);
            smooth_ = smooth_ == 0 ? trip : 0.875 * smooth_ + 0.125 * trip;
            timeout_ = std::clamp(smooth_ + 4 * variance_, 200.0, 10000.0);
        }
    };
    while (!out_.empty() && !after(out_.front().number, cumulative) && out_.front().sent) {
        take(out_.front());
        forwarded_ = out_.front().number;
        out_.pop_front();
    }
    if (out_.empty() || after(out_.front().number, cumulative))
        forwarded_ = after(cumulative, forwarded_) ? cumulative : forwarded_;
    std::uint32_t highest = cumulative;
    for (std::size_t i = 0; i < gaps; ++i) {
        const std::uint32_t from = cumulative + r.u16(), to = cumulative + r.u16();
        if (!r.ok || out_.empty())
            break;
        for (std::uint32_t n = from; !after(n, to); ++n) {
            const std::uint32_t at = n - out_.front().number;
            if (at < out_.size() && out_[at].sent)
                take(out_[at]);
        }
        highest = to;
    }
    // Three later answers without a part: it is lost.
    bool lost = false;
    for (Part& p : out_) {
        if (!after(highest, p.number))
            break;
        if (!p.acked && !p.again && !p.abandoned && p.sent && ++p.missing == 3) {
            p.again = true;
            flight_ -= std::min(flight_, p.data.size());
            lost = true;
        }
    }
    if (recoverTo_ && !after(*recoverTo_, cumulative))
        recoverTo_.reset();
    if (lost && !recoverTo_) {
        threshold_ = std::max(window_ / 2, 4 * kPart);
        window_ = threshold_;
        recoverTo_ = nextNumber_ - 1;
    } else if (acked > 0 && !recoverTo_) {
        window_ += window_ < threshold_ ? std::min(acked, 4 * kPart) : std::max<std::size_t>(1, kPart * acked / window_);
        window_ = std::min<std::size_t>(window_, 4 << 20);
    }
    if (acked > 0)
        resendAt_ = now + timeout_;
    peerRoom_ = room;
}

// ---------------------------------------------------------------------------------------------------- in ---

void Sctp::onData(std::uint8_t flags, Reader r)
{
    const std::uint32_t number = r.u32();
    Piece p{r.u16(), r.u16(), r.u32(), flags, {}};
    if (!r.ok)
        return;
    ackDue_ = true;
    if (!after(number, cumulative_) || number - cumulative_ > 65535 || above_.count(number) || held_ > 2 * kRoom)
        return;
    p.data.assign(r.left.begin(), r.left.end());
    held_ += p.data.size();
    pieces_.emplace(number, std::move(p));
    above_.insert(number);
    while (above_.erase(cumulative_ + 1))
        ++cumulative_;
    assemble();
}

/// The messages of which all parts came.
void Sctp::assemble()
{
    for (bool again = true; again;) {
        again = false;
        for (auto it = pieces_.begin(); it != pieces_.end(); ++it) {
            if (!(it->second.flags & kBegin))
                continue;
            auto end = it;
            std::uint32_t number = it->first;
            std::size_t size = 0;
            while (end != pieces_.end() && end->first == number && size <= kMaxMessage) {
                size += end->second.data.size();
                if (end->second.flags & kEnd)
                    break;
                end = pieces_.find(++number);
            }
            if (size > kMaxMessage) {
                Writer w;
                chunk(w, Abort, 0, {});
                packet(w.out);
                state_ = State::Ended;
                events_.aborted();
                return;
            }
            if (end == pieces_.end() || end->first != number)
                continue;
            const Piece first = {it->second.stream, it->second.order, it->second.protocol, it->second.flags, {}};
            Bytes data;
            for (std::uint32_t n = it->first;; ++n) {
                const auto part = pieces_.find(n);
                data.insert(data.end(), part->second.data.begin(), part->second.data.end());
                held_ -= part->second.data.size();
                pieces_.erase(part);
                if (n == number)
                    break;
            }
            whole(first.stream, first.order, first.flags & kUnordered, first.protocol, std::move(data));
            again = state_ != State::Ended;
            break;
        }
    }
}

void Sctp::whole(std::uint16_t stream, std::uint16_t order, bool unordered, std::uint32_t protocol, Bytes data)
{
    if (unordered)
        return deliver(stream, protocol, std::move(data));
    Stream& s = streams_[stream];
    if (after16(s.nextIn, order))
        return;
    s.waiting[order] = {protocol, std::move(data)};
    inOrder(stream);
}

void Sctp::inOrder(std::uint16_t stream)
{
    for (;;) {
        const auto s = streams_.find(stream);
        if (s == streams_.end())
            return;
        const auto next = s->second.waiting.find(s->second.nextIn);
        if (next == s->second.waiting.end())
            return;
        auto [protocol, data] = std::move(next->second);
        s->second.waiting.erase(next);
        ++s->second.nextIn;
        deliver(stream, protocol, std::move(data));
    }
}

void Sctp::deliver(std::uint16_t stream, std::uint32_t protocol, Bytes data)
{
    if (protocol != Control) {
        if (protocol == EmptyText || protocol == EmptyBinary)
            data.clear();
        if (streams_[stream].known)
            events_.message(stream, protocol == Text || protocol == EmptyText, std::move(data));
        return;
    }
    Reader r(data);
    const std::uint8_t type = r.u8();
    if (type == 2) {
        streams_[stream].accepted = true;
        events_.accepted(stream);
    } else if (type == 3) {
        Channel c;
        const std::uint8_t kind = r.u8();
        r.u16();
        const std::uint32_t limit = r.u32();
        const std::uint16_t label = r.u16(), protocolSize = r.u16();
        c.label = textOf(r.take(label));
        c.protocol = textOf(r.take(protocolSize));
        c.ordered = !(kind & 0x80);
        if ((kind & 0x7f) == 1)
            c.retransmits = limit;
        else if ((kind & 0x7f) == 2)
            c.lifetime = limit;
        if (!r.ok || streams_[stream].known)
            return;
        streams_[stream].channel = c;
        streams_[stream].known = streams_[stream].accepted = true;
        const std::uint8_t accept[] = {2};
        queue(stream, Control, accept, 0);
        events_.opened(stream, c);
    }
}

void Sctp::acknowledge()
{
    Writer body, w;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> gaps;
    // (By the distance from `cumulative_`: the numbers wrap.)
    std::vector<std::uint32_t> far;
    for (const std::uint32_t n : above_)
        far.push_back(n - cumulative_);
    std::sort(far.begin(), far.end());
    for (const std::uint32_t n : far) {
        if (!gaps.empty() && gaps.back().second + 1 == n)
            gaps.back().second = n;
        else if (gaps.size() < 200)
            gaps.emplace_back(n, n);
    }
    body.u32(cumulative_).u32(held_ < kRoom ? kRoom - held_ : 0).u16(gaps.size()).u16(0);
    for (const auto& [from, to] : gaps)
        body.u16(from).u16(to);
    chunk(w, Sack, 0, body.out);
    packet(w.out);
}

void Sctp::onForward(Reader r)
{
    const std::uint32_t number = r.u32();
    ackDue_ = true;
    if (!r.ok || !after(number, cumulative_) || number - cumulative_ > 65535)
        return;
    cumulative_ = number;
    std::erase_if(above_, [&](std::uint32_t n) { return !after(n, number); });
    for (auto it = pieces_.begin(); it != pieces_.end();) {
        if (!after(it->first, number)) {
            held_ -= it->second.data.size();
            it = pieces_.erase(it);
        } else {
            ++it;
        }
    }
    while (above_.erase(cumulative_ + 1))
        ++cumulative_;
    while (r.left.size() >= 4) {
        const std::uint16_t stream = r.u16(), order = r.u16();
        Stream& s = streams_[stream];
        if (after16(s.nextIn, order))
            continue;
        // (The whole messages before it still count.)
        for (auto it = s.waiting.begin(); it != s.waiting.end() && !after16(it->first, order); it = s.waiting.begin()) {
            auto [protocol, data] = std::move(it->second);
            s.waiting.erase(it);
            deliver(stream, protocol, std::move(data));
        }
        s.nextIn = std::uint16_t(order + 1);
        inOrder(stream);
    }
    assemble();
}

// ------------------------------------------------------------------------------------------------- close ---

void Sctp::close(std::uint16_t stream, double now)
{
    const auto it = streams_.find(stream);
    if (it == streams_.end() || it->second.closing)
        return;
    it->second.closing = true;
    if (state_ == State::Established)
        flush(now);
}

/// The request to reset the streams in `resetting_` (RFC 6525, 4.1), the first time or again.
void Sctp::resetStreams(double now)
{
    Writer body, w;
    body.u16(13).u16(16 + 2 * resetting_.size()).u32(resetNumber_).u32(peerResetNumber_).u32(nextNumber_ - 1);
    for (const std::uint16_t s : resetting_)
        body.u16(s);
    chunk(w, Reconfigure, 0, body.out);
    packet(w.out);
    resetAt_ = now + timeout_;
}

void Sctp::onReconfigure(Reader r, double now)
{
    while (r.left.size() >= 4) {
        const std::uint16_t type = r.u16(), size = r.u16();
        if (size < 4)
            return;
        Reader b(r.take(std::size_t(size - 4)));
        r.take(std::min(r.left.size(), std::size_t((4 - size % 4) % 4)));
        if (!r.ok)
            return;
        if (type == 13) {
            const std::uint32_t number = b.u32();
            b.u32();
            const std::uint32_t last = b.u32();
            if (!b.ok)
                return;
            const bool fresh = number == peerResetNumber_ + 1;
            const bool wait = fresh && after(last, cumulative_);  // (data is still on its way: the peer asks again)
            if (fresh && !wait) {
                peerResetNumber_ = number;
                while (b.left.size() >= 2) {
                    const std::uint16_t stream = b.u16();
                    const auto it = streams_.find(stream);
                    if (it == streams_.end())
                        continue;
                    it->second.peerReset = true;
                    it->second.nextIn = 0;
                    it->second.waiting.clear();
                    it->second.closing = true;  // (this side closes too)
                    events_.closed(stream);
                    forget(stream);
                }
            }
            Writer answer, w;
            answer.u16(16).u16(12).u32(number).u32(wait ? 6 : 1);
            chunk(w, Reconfigure, 0, answer.out);
            packet(w.out);
        } else if (type == 16 && b.u32() == resetNumber_ && !resetting_.empty()) {
            if (b.u32() == 6) {
                resetAt_ = now + 50;
                continue;
            }
            ++resetNumber_;
            for (const std::uint16_t s : std::exchange(resetting_, {}))
                if (const auto it = streams_.find(s); it != streams_.end()) {
                    it->second.nextOut = 0;
                    it->second.resetSent = true;
                    if (it->second.peerReset)
                        streams_.erase(it);
                }
        }
    }
}

/// A stream that both sides closed is new again.
void Sctp::forget(std::uint16_t stream)
{
    const auto it = streams_.find(stream);
    if (it != streams_.end() && it->second.peerReset && it->second.resetSent && std::find(resetting_.begin(), resetting_.end(), stream) == resetting_.end())
        streams_.erase(it);
}

}  // namespace webkit::rtc
