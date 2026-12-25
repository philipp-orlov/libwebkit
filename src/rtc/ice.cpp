// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/ice.hpp"

#include <algorithm>
#include <cstring>

#include "crypt/hmac.hpp"
#include "crypt/random.hpp"
#include "hash/digests.hpp"
#include "hash/md5.hpp"

namespace webkit::rtc {

namespace {

constexpr std::uint32_t kCookie = 0x2112A442;
enum Method : std::uint16_t {
    Binding = 0x001, Allocate = 0x003, Refresh = 0x004, SendMethod = 0x006, Data = 0x007, Permission = 0x008,
    Success = 0x100, Error = 0x110, Indication = 0x010
};
enum Attribute : std::uint16_t {
    Username = 0x0006, Integrity = 0x0008, ErrorCode = 0x0009, Lifetime = 0x000D, XorPeer = 0x0012, DataValue = 0x0013, Realm = 0x0014,
    Nonce = 0x0015, XorRelayed = 0x0016, Transport = 0x0019, XorMapped = 0x0020, Priority = 0x0024, UseCandidate = 0x0025,
    Fingerprint = 0x8028, Controlled = 0x8029, Controlling = 0x802A
};

std::uint32_t crc32(View data)
{
    std::uint32_t crc = 0xffffffffu;
    for (const std::uint8_t b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i)
            crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    return ~crc;
}

Bytes sha1Mac(View key, View data)
{
    crypto::Hmac<hash::Sha1> h(key.data(), key.size());
    h.update(data.data(), data.size());
    Bytes out(20);
    h.finish(out.data());
    return out;
}

std::string randomText(std::size_t size)
{
    std::string out(size, 0);
    crypto::randomBytes(out.data(), size);
    for (char& c : out)
        c = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[std::uint8_t(c) & 63];
    return out;
}

/// Makes a STUN message.
struct Message
{
    Writer w;
    Message(int type, View id)
    {
        w.u16(std::uint64_t(type)).u16(0).u32(kCookie).add(id);
    }
    Message& add(std::uint16_t type, View value)
    {
        w.u16(type).sized(value, 2);
        while (w.out.size() % 4)
            w.u8(0);
        w.patch(2, w.out.size() - 20, 2);
        return *this;
    }
    Message& add(std::uint16_t type, std::uint64_t value, int bytes)
    {
        Writer v;
        v.number(value, bytes);
        return add(type, v.out);
    }
    Message& add(std::uint16_t type, const Address& a)
    {
        Bytes ip = ipBytes(a.ip);
        for (std::size_t i = 0; i < ip.size(); ++i)
            ip[i] ^= w.out[4 + i];  // (the cookie, then the id)
        Writer v;
        v.u16(ip.size() == 4 ? 1 : 2).u16(a.port ^ (kCookie >> 16)).add(ip);
        return add(type, v.out);
    }
    /// The code of `key` over the message, and the fingerprint.
    Bytes seal(View key)
    {
        w.patch(2, w.out.size() - 20 + 24, 2);
        const Bytes mac = sha1Mac(key, w.out);
        add(Integrity, mac);
        w.patch(2, w.out.size() - 20 + 8, 2);
        const std::uint32_t sum = crc32(w.out) ^ 0x5354554Eu;
        add(Fingerprint, sum, 4);
        return std::move(w.out);
    }
};

/// The attribute of a STUN message; `at`: where it begins. An empty optional: there is none.
std::optional<View> find(View message, std::uint16_t type, std::size_t* at = nullptr)
{
    Reader r(message.subspan(20));
    while (r.left.size() >= 4) {
        const std::size_t here = message.size() - r.left.size();
        const std::uint16_t t = r.u16();
        const std::size_t size = r.u16();
        const View value = r.take(size);
        if (!r.ok)
            break;
        r.take(std::min(r.left.size(), (4 - size % 4) % 4));
        if (t == type) {
            if (at)
                *at = here;
            return value;
        }
        if (t == Integrity && type != Fingerprint)  // (nothing after the code counts)
            break;
    }
    return std::nullopt;
}

Address addressOf(View message, std::uint16_t type)
{
    const std::optional<View> v = find(message, type);
    if (!v || (v->size() != 8 && v->size() != 20))
        return {};
    Bytes ip(v->begin() + 4, v->end());
    for (std::size_t i = 0; i < ip.size(); ++i)
        ip[i] ^= message[4 + i];
    return {ipText(ip), std::uint16_t(((*v)[2] << 8 | (*v)[3]) ^ (kCookie >> 16))};
}

bool verify(View message, View key)
{
    std::size_t at = 0;
    const std::optional<View> mac = find(message, Integrity, &at);
    if (!mac || mac->size() != 20)
        return false;
    Bytes signedPart(message.begin(), message.begin() + std::ptrdiff_t(at));
    const std::size_t size = at - 20 + 24;
    signedPart[2] = std::uint8_t(size >> 8), signedPart[3] = std::uint8_t(size);
    return crypto::equalConstantTime(sha1Mac(key, signedPart).data(), mac->data(), 20);
}

Bytes newId()
{
    Bytes id(12);
    crypto::randomBytes(id.data(), id.size());
    return id;
}

bool sameFamily(const std::string& a, const std::string& b) { return (a.find(':') == std::string::npos) == (b.find(':') == std::string::npos); }

Bytes turnKey(const std::string& user, const std::string& realm, const std::string& password)
{
    const std::string text = user + ":" + realm + ":" + password;
    hash::Md5 h;
    h.update(text.data(), text.size());
    Bytes out(16);
    h.finish(out.data());
    return out;
}

}  // namespace

Ice::Ice(Events events) : events_(std::move(events))
{
    crypto::randomBytes(&tieBreaker_, sizeof tieBreaker_);
    restart();
}

void Ice::restart()
{
    ufrag_ = randomText(4);
    password_ = randomText(24);
    // (The path of now goes on until the new checks have a better one.)
    remotes_.clear();
    pairs_.clear();
    remoteUfrag_.clear();
    remotePassword_.clear();
    nominatedPath_ = false;
    goodSince_ = 0;
    if (state_ == State::Failed || state_ == State::Disconnected)
        become(State::Checking);
    checkingSince_ = 0;
}

void Ice::become(State state)
{
    if (state_ == state)
        return;
    state_ = state;
    events_.state(state);
}

// ------------------------------------------------------------------------------------------------- gather ---

std::uint32_t Ice::localPriority(int relay, int type) const
{
    return (std::uint32_t(relay >= 0 ? 0 : type) << 24) | (std::uint32_t(65535 - (relay + 1)) << 8) | 255;
}

void Ice::gather(const std::vector<Address>& hosts, const std::vector<Server>& servers, bool relayOnly, double now)
{
    relayOnly_ = relayOnly;
    gathering_ = true;
    int index = 0;
    for (const Address& a : hosts)
        if (!relayOnly)
            events_.candidate({"host", a, {}, localPriority(-1, 126) - std::uint32_t(index++ << 8), "1" + std::to_string(index)});
    for (const Server& s : servers)
        if (s.turn || !relayOnly) {
            servers_.emplace_back();
            servers_.back().server = s;
        }
    for (std::size_t i = 0; i < servers_.size(); ++i)
        askServer(i, now);
    lookGathered();
}

void Ice::lookGathered()
{
    if (gathering_ && std::none_of(servers_.begin(), servers_.end(), [](const Gathering& g) { return g.state == Gathering::Asking; })) {
        gathering_ = false;
        events_.gathered();
    }
}

/// The request to a server, or the next one: to begin, again, or to keep a relay.
void Ice::askServer(std::size_t index, double now)
{
    Gathering& g = servers_[index];
    if (g.transaction.empty())
        g.transaction = newId();
    Message m(!g.server.turn ? Binding : g.state == Gathering::Done ? Refresh : Allocate, g.transaction);
    if (g.server.turn) {
        m.add(Lifetime, 600, 4);
        if (g.state != Gathering::Done)
            m.add(Transport, std::uint64_t(17) << 24, 4);
        if (!g.realm.empty()) {
            m.add(Username, viewOf(g.server.username)).add(Realm, viewOf(g.realm)).add(Nonce, viewOf(g.nonce));
            events_.send(g.server.address, m.seal(turnKey(g.server.username, g.realm, g.server.credential)));
            g.nextAt = now + 500 * (1 << std::min(g.tries++, 3));
            return;
        }
    }
    events_.send(g.server.address, std::move(m.w.out));
    g.nextAt = now + 500 * (1 << std::min(g.tries++, 3));
}

void Ice::serverAnswer(std::size_t index, std::uint16_t type, View message, double now)
{
    Gathering& g = servers_[index];
    const bool keeps = g.state == Gathering::Done;
    g.transaction.clear();
    if ((type & Error) == Error) {
        const std::optional<View> code = find(message, ErrorCode), realm = find(message, Realm), nonce = find(message, Nonce);
        const int error = code && code->size() >= 4 ? (*code)[2] * 100 + (*code)[3] : 0;
        // 401: the server wants the name and the password. 438: the nonce is old.
        if (g.server.turn && nonce && ((error == 401 && realm && g.realm.empty()) || (error == 438 && g.tries < 8))) {
            if (realm)
                g.realm = std::string(textOf(*realm));
            g.nonce = std::string(textOf(*nonce));
            askServer(index, now);
            return;
        }
        g.state = Gathering::Gone;
        lookGathered();
        return;
    }
    g.tries = 0;
    if (g.server.turn) {
        const std::optional<View> lifetime = find(message, Lifetime);
        const std::uint32_t seconds = lifetime && lifetime->size() == 4 ? Reader(*lifetime).u32() : 600;
        g.refreshAt = now + std::max(30u, std::min(seconds, 3600u) / 2) * 1000.0;
        if (keeps)
            return;
        g.relayed = addressOf(message, XorRelayed);
        g.state = g.relayed.ip.empty() ? Gathering::Gone : Gathering::Done;
        if (g.state == Gathering::Done) {
            events_.candidate({"relay", g.relayed, addressOf(message, XorMapped), localPriority(int(index), 0), "3" + std::to_string(index)});
            // The relay is one more way to each candidate of the peer.
            for (const Candidate& c : std::vector<Candidate>(remotes_))
                pairWith(c);
        }
    } else {
        g.state = Gathering::Done;
        const Address mapped = addressOf(message, XorMapped);
        if (!mapped.ip.empty() && std::find(reflexive_.begin(), reflexive_.end(), mapped) == reflexive_.end()) {
            reflexive_.push_back(mapped);
            events_.candidate({"srflx", mapped, {sameFamily(mapped.ip, "::") ? "::" : "0.0.0.0", 0}, localPriority(-1, 100), "2" + std::to_string(index)});
        }
    }
    lookGathered();
}

/// The relay lets the peer through only after this.
void Ice::permit(std::size_t index, const std::string& ip, double now)
{
    Gathering& g = servers_[index];
    Gathering::Permitted& p = g.permissions[ip];
    if (now < p.again)
        return;
    p.again = now + 500;  // (without an answer)
    if (p.transaction.empty())
        p.transaction = newId();
    Message m(Permission, p.transaction);
    m.add(XorPeer, Address{ip, 0}).add(Username, viewOf(g.server.username)).add(Realm, viewOf(g.realm)).add(Nonce, viewOf(g.nonce));
    events_.send(g.server.address, m.seal(turnKey(g.server.username, g.realm, g.server.credential)));
}

// -------------------------------------------------------------------------------------------------- pairs ---

void Ice::setRemote(const std::string& ufrag, const std::string& password)
{
    if (ufrag == remoteUfrag_ && password == remotePassword_)
        return;
    remoteUfrag_ = ufrag;
    remotePassword_ = password;
    if (state_ == State::New)
        become(State::Checking);
}

void Ice::addRemote(const Candidate& c)
{
    if (remotes_.size() >= 100 || ipBytes(c.address.ip).empty() || c.address.port == 0)
        return;
    remotes_.push_back(c);
    pairWith(c);
}

Ice::Pair* Ice::pairOf(const Path& path)
{
    const auto it = std::find_if(pairs_.begin(), pairs_.end(), [&](const Pair& p) { return p.path == path; });
    return it == pairs_.end() ? nullptr : &*it;
}

void Ice::pairWith(const Candidate& c)
{
    const auto add = [&](int relay) {
        const Path path{relay, c.address};
        if (Pair* p = pairOf(path)) {
            p->remotePriority = std::max(p->remotePriority, c.priority);
        } else {
            pairs_.emplace_back();
            pairs_.back().path = path;
            pairs_.back().remotePriority = c.priority;
        }
    };
    if (!relayOnly_)
        add(-1);
    for (std::size_t i = 0; i < servers_.size(); ++i)
        if (servers_[i].server.turn && servers_[i].state == Gathering::Done && sameFamily(servers_[i].relayed.ip, c.address.ip))
            add(int(i));
}

std::uint64_t Ice::priorityOf(const Pair& p) const
{
    const std::uint64_t local = localPriority(p.path.relay, 126), remote = p.remotePriority;
    const std::uint64_t g = controlling_ ? local : remote, d = controlling_ ? remote : local;
    return (std::min(g, d) << 32) + 2 * std::max(g, d) + (g > d ? 1 : 0);
}

void Ice::sendOn(const Path& path, Bytes datagram)
{
    if (path.relay < 0) {
        events_.send(path.remote, std::move(datagram));
        return;
    }
    const Gathering& g = servers_[std::size_t(path.relay)];
    Message m(SendMethod | Indication, newId());
    m.add(XorPeer, path.remote).add(DataValue, datagram);
    events_.send(g.server.address, std::move(m.w.out));
}

void Ice::check(Pair& p, double now)
{
    if (p.path.relay >= 0)
        permit(std::size_t(p.path.relay), p.path.remote.ip, now);
    if (p.state != PairState::Running) {
        p.transaction = newId();
        p.tries = 0;
        if (p.state != PairState::Good)
            p.state = PairState::Running;
    }
    p.urgent = false;
    ++p.tries;
    p.sentAt = now;
    p.nextAt = now + std::min(200.0 * (1 << std::min(p.tries, 4)), 1600.0);
    Message m(Binding, p.transaction);
    m.add(Username, viewOf(remoteUfrag_ + ":" + ufrag_)).add(Priority, localPriority(p.path.relay, 110), 4);
    m.add(controlling_ ? Controlling : Controlled, tieBreaker_, 8);
    if (controlling_ && p.nominate)
        m.add(UseCandidate, View());
    sendOn(p.path, m.seal(viewOf(remotePassword_)));
}

// ------------------------------------------------------------------------------------------------ packets ---

void Ice::receive(const Address& from, View d, double now)
{
    inside({-1, from}, d, now);
}

/// A datagram that came on a path (one from a relay without what the relay put around it).
void Ice::inside(const Path& path, View d, double now)
{
    if (d.size() < 20 || d[0] > 3 || Reader(d.subspan(4)).u32() != kCookie) {
        if (!d.empty() && d[0] > 3)
            events_.data(d);
        return;
    }
    Reader r(d);
    const std::uint16_t type = r.u16(), size = r.u16();
    r.u32();
    const View id = r.take(12);
    if (size % 4 != 0 || std::size_t(size) + 20 > d.size())
        return;
    d = d.first(std::size_t(size) + 20);
    if (path.relay < 0) {
        for (std::size_t i = 0; i < servers_.size(); ++i) {
            if (!(servers_[i].server.address == path.remote))
                continue;
            if (type == (Data | Indication)) {
                const Address peer = addressOf(d, XorPeer);
                const std::optional<View> data = find(d, DataValue);
                if (data && !peer.ip.empty() && servers_[i].state == Gathering::Done)
                    inside({int(i), peer}, *data, now);
                return;
            }
            if ((type & Success) && std::equal(id.begin(), id.end(), servers_[i].transaction.begin(), servers_[i].transaction.end()))
                return serverAnswer(i, type, d, now);
            for (auto& [ip, p] : servers_[i].permissions)
                if ((type & Success) && std::equal(id.begin(), id.end(), p.transaction.begin(), p.transaction.end())) {
                    p.transaction.clear();
                    const std::optional<View> nonce = find(d, Nonce);
                    if (type == (Permission | Error) && nonce && textOf(*nonce) != servers_[i].nonce) {
                        servers_[i].nonce = std::string(textOf(*nonce));  // (the old one is over)
                        p.again = 0;
                        permit(i, ip, now);
                    } else {
                        p.again = now + 240000;  // (it lasts 5 minutes)
                    }
                    return;
                }
        }
    }
    if (type == Binding)
        request(path, d, id, now);
    else if (type == (Binding | Success) || type == (Binding | Error))
        response(d, type, id, path, now);
}

void Ice::request(const Path& path, View d, View id, double now)
{
    const std::optional<View> user = find(d, Username);
    const std::string_view name = user ? textOf(*user) : std::string_view();
    if (name.substr(0, name.find(':')) != ufrag_ || !verify(d, viewOf(password_)))
        return;
    // Both sides think that they control: the larger number wins.
    const std::optional<View> role = find(d, controlling_ ? Controlling : Controlled);
    if (role && role->size() == 8) {
        const bool larger = tieBreaker_ >= Reader(*role).number(8);
        if (larger == controlling_) {
            Message m(Binding | Error, id);
            const std::uint8_t conflict[] = {0, 0, 4, 87};
            m.add(ErrorCode, conflict);
            sendOn(path, m.seal(viewOf(password_)));
            return;
        }
        controlling_ = !controlling_;
    }
    Message m(Binding | Success, id);
    m.add(XorMapped, path.remote);
    sendOn(path, m.seal(viewOf(password_)));
    heardAt_ = now;
    if (relayOnly_ && path.relay < 0)
        return;
    Pair* p = pairOf(path);
    if (!p) {
        if (pairs_.size() >= 200)
            return;
        const std::optional<View> priority = find(d, Priority);
        pairs_.emplace_back();
        p = &pairs_.back();
        p->path = path;
        p->remotePriority = priority && priority->size() == 4 ? Reader(*priority).u32() : 0;
    }
    if (p->state == PairState::Failed || p->state == PairState::Waiting) {
        p->state = PairState::Waiting;
        p->urgent = true;
    }
    if (!controlling_ && find(d, UseCandidate)) {
        p->nominated = true;
        choose(now);
    }
}

void Ice::response(View d, std::uint16_t type, View id, const Path& path, double now)
{
    const auto it = std::find_if(pairs_.begin(), pairs_.end(), [&](const Pair& p) {
        return std::equal(id.begin(), id.end(), p.transaction.begin(), p.transaction.end());
    });
    if (it == pairs_.end() || !(it->path == path) || !verify(d, viewOf(remotePassword_)))
        return;
    Pair& p = *it;
    p.transaction.clear();
    if (type != (Binding | Success)) {
        const std::optional<View> code = find(d, ErrorCode);
        if (code && code->size() >= 4 && (*code)[2] == 4 && (*code)[3] == 87) {
            controlling_ = !controlling_;
            p.state = PairState::Waiting;
            p.urgent = true;
        } else {
            p.state = PairState::Failed;
        }
        return;
    }
    p.state = PairState::Good;
    p.roundTrip = now - p.sentAt;
    heardAt_ = now;
    if (goodSince_ == 0)
        goodSince_ = now;
    if (controlling_ && p.nominate) {
        p.nominated = true;
        p.nominate = false;
    }
    p.nextAt = now + 2500;
    choose(now);
}

/// The best path: the one that is nominated, else the good one with the highest priority.
void Ice::choose(double now)
{
    Pair* best = nullptr;
    for (Pair& p : pairs_)
        if (p.state == PairState::Good && (!best || std::pair(p.nominated, priorityOf(p)) > std::pair(best->nominated, priorityOf(*best))))
            best = &p;
    if (!best)
        return;
    best_ = best->path;
    nominatedPath_ = best->nominated;
    heardAt_ = now;
    become(State::Connected);
}

bool Ice::send(View data)
{
    if (!best_ || state_ == State::Failed)
        return false;
    sendOn(*best_, Bytes(data.begin(), data.end()));
    return true;
}

std::optional<Ice::Selected> Ice::selected() const
{
    if (!best_)
        return std::nullopt;
    Selected out{best_->remote, best_->relay >= 0, 0};
    for (const Pair& p : pairs_)
        if (p.path == *best_)
            out.roundTrip = p.roundTrip;
    return out;
}

void Ice::tick(double now)
{
    for (std::size_t i = 0; i < servers_.size(); ++i) {
        Gathering& g = servers_[i];
        const bool asks = g.state == Gathering::Asking || (g.state == Gathering::Done && !g.transaction.empty());
        if (asks && now >= g.nextAt) {
            if (g.tries >= 6) {
                g.state = Gathering::Gone;
                g.transaction.clear();
                lookGathered();
            } else {
                askServer(i, now);
            }
        } else if (g.server.turn && g.state == Gathering::Done && !asks && now >= g.refreshAt) {
            askServer(i, now);
        }
        if (g.state == Gathering::Done)
            for (const auto& [ip, p] : g.permissions)
                if (now >= p.again)
                    permit(i, ip, now);
    }
    if (remotePassword_.empty())
        return;
    if (checkingSince_ == 0)
        checkingSince_ = now;
    // The checks that had no answer.
    for (Pair& p : pairs_) {
        if (p.state == PairState::Running && now >= p.nextAt) {
            if (p.tries >= 7)
                p.state = PairState::Failed;
            else
                check(p, now);
        } else if (p.state == PairState::Good && now >= p.nextAt && (!nominatedPath_ || (best_ && p.path == *best_) || p.nominate)) {
            check(p, now);  // (it keeps the path open)
            p.nextAt = now + (p.nominate ? 200 : 2500);
        }
    }
    // One new check: the pair that the peer checked, or the one with the highest priority.
    if (now >= nextCheck_) {
        Pair* next = nullptr;
        for (Pair& p : pairs_)
            if (p.state == PairState::Waiting && (!next || std::pair(p.urgent, priorityOf(p)) > std::pair(next->urgent, priorityOf(*next))))
                next = &p;
        if (next) {
            check(*next, now);
            nextCheck_ = now + 20;
        }
    }
    // The side that controls takes the best pair, as soon as no better one can come or after a short time.
    if (controlling_ && !nominatedPath_ && goodSince_ > 0 && best_) {
        Pair* best = pairOf(*best_);
        const bool open = best && std::any_of(pairs_.begin(), pairs_.end(), [&](const Pair& p) {
            return (p.state == PairState::Waiting || p.state == PairState::Running) && priorityOf(p) > priorityOf(*best);
        });
        if (best && !best->nominate && (!open || now - goodSince_ > 400)) {
            best->nominate = true;
            check(*best, now);
            best->nextAt = now + 200;
        }
    }
    if (state_ == State::Connected && now - heardAt_ > 6000)
        become(State::Disconnected);
    else if (state_ == State::Disconnected && now - heardAt_ < 6000)
        become(State::Connected);
    else if ((state_ == State::Disconnected && now - heardAt_ > 25000) || (state_ == State::Checking && now - checkingSince_ > 25000))
        become(State::Failed);
}

}  // namespace webkit::rtc
