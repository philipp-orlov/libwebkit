// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Peer connections: each protocol with a peer in memory, over a link that loses packets; then two connections of a page.

#include <queue>
#include <random>

#include "http/server.hpp"

#include "check.hpp"
#include "crypt/hmac.hpp"
#include "hash/digests.hpp"
#include "hash/md5.hpp"
#include "media_devices.hpp"
#include "rtc/dtls.hpp"
#include "rtc/ice.hpp"
#include "rtc/rtp.hpp"
#include "rtc/sctp.hpp"
#include "rtc/srtp.hpp"

using namespace test;
using namespace webkit::rtc;

namespace {

/// Two sides with a clock of the test; each packet needs `delay` milliseconds, and some do not come.
struct Link
{
    double now = 1000, delay = 5;
    int lost = 0;  ///< of 100
    int jitter = 0;
    std::mt19937 random{7};
    struct Item
    {
        double at;
        std::uint64_t order;
        std::function<void()> run;
        bool operator<(const Item& o) const { return at != o.at ? at > o.at : order > o.order; }
    };
    std::priority_queue<Item> items;
    std::uint64_t count = 0;

    void send(std::function<void()> arrive)
    {
        if (int(random() % 100) >= lost)
            items.push({now + delay + (jitter ? int(random() % unsigned(jitter)) : 0), count++, std::move(arrive)});
    }
    bool run(double milliseconds, const std::function<bool()>& done, const std::function<void()>& tick)
    {
        for (const double end = now + milliseconds; now < end && !done(); now += 1) {
            while (!items.empty() && items.top().at <= now) {
                const auto f = items.top().run;
                items.pop();
                f();
            }
            tick();
        }
        return done();
    }
};

Bytes bytesOf(std::string_view s) { return {viewOf(s).begin(), viewOf(s).end()}; }

void testDtls(int lost)
{
    Link link;
    link.lost = lost;
    const auto certificateA = makeCertificate(), certificateB = makeCertificate();
    std::unique_ptr<Dtls> a, b;
    std::string got;
    a = std::make_unique<Dtls>(true, certificateA, certificateB->fingerprint, Dtls::Events{[&](Bytes d) { link.send([&, d] { b->receive(d, link.now); }); }, [] {}, [&](View d) { got += textOf(d); }, [] {}});
    b = std::make_unique<Dtls>(false, certificateB, certificateA->fingerprint, Dtls::Events{[&](Bytes d) { link.send([&, d] { a->receive(d, link.now); }); }, [] {}, [&](View d) { got += textOf(d); }, [] {}});
    a->start(link.now);
    b->start(link.now);
    const auto tick = [&] { a->tick(link.now), b->tick(link.now); };
    CHECK(link.run(60000, [&] { return a->state() == Dtls::State::Connected && b->state() == Dtls::State::Connected; }, tick));
    if (a->state() != Dtls::State::Connected || b->state() != Dtls::State::Connected)
        return;
    link.lost = 0;
    a->write(viewOf("ping "));
    b->write(viewOf("pong "));
    link.run(50, [] { return false; }, tick);
    CHECK(got == "ping pong " || got == "pong ping ");
    const Bytes keys = a->srtpKeys();
    CHECK(keys.size() == 60 && keys == b->srtpKeys());

    // SRTP with these keys.
    const View k(keys);
    Srtp out(k.subspan(0, 16), k.subspan(32, 14)), in(k.subspan(0, 16), k.subspan(32, 14));
    Packet p;
    p.payload = 102, p.marker = true, p.time = 1234, p.ssrc = 99, p.mid = "video0";
    p.data = bytesOf("the picture");
    for (const std::uint16_t n : {65534, 65535, 0, 1}) {  // (the number wraps)
        p.sequence = n;
        const Bytes sealed = out.protect(makeRtp(p, 4));
        Bytes plain;
        CHECK(in.open(sealed, plain));
        CHECK(!in.open(sealed, plain));  // (a copy)
        const std::optional<Packet> back = parseRtp(plain, 4);
        CHECK(back && back->mid == "video0" && back->sequence == n && back->marker && back->time == 1234 && back->data == p.data);
        Bytes wrong = out.protect(makeRtp(p, 4));
        wrong[20] ^= 1;
        CHECK(!in.open(wrong, plain));
    }
    a->close();
    link.run(50, [] { return false; }, tick);
    CHECK(b->state() == Dtls::State::Closed);
}

/// The peer has another certificate than the description says.
void testWrongCertificate()
{
    Link link;
    const auto certificateA = makeCertificate(), certificateB = makeCertificate();
    std::unique_ptr<Dtls> a, b;
    a = std::make_unique<Dtls>(true, certificateA, certificateA->fingerprint, Dtls::Events{[&](Bytes d) { link.send([&, d] { b->receive(d, link.now); }); }, [] {}, [](View) {}, [] {}});
    b = std::make_unique<Dtls>(false, certificateB, certificateA->fingerprint, Dtls::Events{[&](Bytes d) { link.send([&, d] { a->receive(d, link.now); }); }, [] {}, [](View) {}, [] {}});
    a->start(link.now);
    b->start(link.now);
    CHECK(link.run(5000, [&] { return a->state() == Dtls::State::Failed; }, [&] { a->tick(link.now), b->tick(link.now); }));
    CHECK(b->state() != Dtls::State::Connected);
}

void testIce(int lost)
{
    Link link;
    link.lost = lost;
    const Address here{"10.0.0.1", 1000}, there{"10.0.0.2", 2000};
    std::unique_ptr<Ice> a, b;
    std::string got;
    const auto events = [&](std::unique_ptr<Ice>& self, std::unique_ptr<Ice>& other, Address from, Address to) {
        Ice::Events e;
        e.send = [&, from, to](const Address& target, Bytes d) {
            if (target == to)
                link.send([&, from, d] { other->receive(from, d, link.now); });
        };
        e.candidate = [&](const Candidate& c) { link.items.push({link.now + 20, link.count++, [&, c] { other->addRemote(c); }}); };
        e.gathered = [] {};
        e.state = [](Ice::State) {};
        e.data = [&](View d) { got += textOf(d); };
        (void)self;
        return e;
    };
    a = std::make_unique<Ice>(events(a, b, here, there));
    b = std::make_unique<Ice>(events(b, a, there, here));
    a->setControlling(true);
    b->setControlling(false);
    a->setRemote(b->userFragment(), b->password());
    b->setRemote(a->userFragment(), a->password());
    a->gather({here}, {}, false, link.now);
    b->gather({there}, {}, false, link.now);
    const auto tick = [&] { a->tick(link.now), b->tick(link.now); };
    CHECK(link.run(10000, [&] { return a->state() == Ice::State::Connected && b->state() == Ice::State::Connected; }, tick));
    link.lost = 0;
    CHECK(a->send(bytesOf("\x80 one")) && b->send(bytesOf("\x80 two")));
    link.run(20, [] { return false; }, tick);
    CHECK(got == "\x80 one\x80 two" || got == "\x80 two\x80 one");
    // It stays with the checks of consent, and sees when the network goes.
    link.lost = 0;
    CHECK(!link.run(40000, [&] { return a->state() != Ice::State::Connected; }, tick));
    link.lost = 100;
    CHECK(link.run(60000, [&] { return a->state() == Ice::State::Disconnected; }, tick));
    link.lost = 0;
    CHECK(link.run(20000, [&] { return a->state() == Ice::State::Connected; }, tick));
}

/// A relay (RFC 8656): it wants the password, and lets through only the peers that its client permits.
struct Relay
{
    struct Client
    {
        Address address, relayed;
        std::vector<std::string> permitted;
    };
    const Address address{"192.0.2.1", 3478};
    std::vector<Client> clients;
    std::function<void(const Address& to, Bytes)> send;
    int refused = 0, wrong = 0, passed = 0;

    static void attribute(Writer& w, int type, View value)
    {
        w.u16(std::uint64_t(type)).sized(value, 2);
        while (w.out.size() % 4)
            w.u8(0);
        w.patch(2, w.out.size() - 20, 2);
    }
    static Bytes xorAddress(const Address& a)
    {
        Bytes ip = ipBytes(a.ip);
        Writer w;
        w.u16(1).u16(a.port ^ 0x2112).u8(ip[0] ^ 0x21).u8(ip[1] ^ 0x12).u8(ip[2] ^ 0xA4).u8(ip[3] ^ 0x42);
        return w.out;
    }
    static Address address4(View v) { return {ipText(Bytes{std::uint8_t(v[4] ^ 0x21), std::uint8_t(v[5] ^ 0x12), std::uint8_t(v[6] ^ 0xA4), std::uint8_t(v[7] ^ 0x42)}), std::uint16_t((v[2] << 8 | v[3]) ^ 0x2112)}; }

    void receive(const Address& from, const Bytes& d)
    {
        Reader r(d);
        const int type = r.u16();
        r.u16(), r.u32();
        const View id = r.take(12);
        std::map<int, Bytes> all;
        bool good = false;
        while (r.left.size() >= 4) {
            const std::size_t at = d.size() - r.left.size();
            const int t = r.u16();
            const std::size_t size = r.u16();
            const View v = r.take(size);
            r.take((4 - size % 4) % 4);
            all[t] = Bytes(v.begin(), v.end());
            if (t == 8) {
                Bytes part(d.begin(), d.begin() + std::ptrdiff_t(at)), key(16), mac(20);
                part[2] = std::uint8_t((at + 4) >> 8), part[3] = std::uint8_t(at + 4);
                hash::Md5 h;
                h.update("me:here:secret", 14);
                h.finish(key.data());
                crypto::Hmac<hash::Sha1> m(key.data(), key.size());
                m.update(part.data(), part.size());
                m.finish(mac.data());
                good = mac == all[8] && textOf(all[6]) == "me" && textOf(all[0x15]) == "nonce";
                wrong += !good;
            }
        }
        const auto client = std::find_if(clients.begin(), clients.end(), [&](const Client& c) { return c.address == from; });
        const auto answer = [&](int kind) {
            Writer w;
            w.u16(std::uint64_t(type | kind)).u16(0).u32(0x2112A442).add(id);
            return w;
        };
        if (type == 0x16) {  // (Send)
            if (client == clients.end())
                return;
            const Address to = address4(all[0x12]);
            const auto peer = std::find_if(clients.begin(), clients.end(), [&](const Client& c) { return c.relayed == to; });
            const auto permits = [](const Client& c, const std::string& ip) { return std::find(c.permitted.begin(), c.permitted.end(), ip) != c.permitted.end(); };
            if (peer == clients.end() || !permits(*client, to.ip) || !permits(*peer, client->relayed.ip))
                return;
            ++passed;
            Writer w;
            w.u16(0x17).u16(0).u32(0x2112A442).add(id);
            attribute(w, 0x12, xorAddress(client->relayed));
            attribute(w, 0x13, all[0x13]);
            send(peer->address, w.out);
        } else if (!good) {
            ++refused;
            Writer w = answer(0x110);
            const std::uint8_t code[] = {0, 0, 4, 1};
            attribute(w, 9, code);
            attribute(w, 0x14, viewOf("here"));
            attribute(w, 0x15, viewOf("nonce"));
            send(from, w.out);
        } else {
            if (type == 3 && client == clients.end())
                clients.push_back({from, {"198.51.100." + std::to_string(clients.size() + 1), 5000}, {}});
            else if (type == 8 && client != clients.end())
                client->permitted.push_back(address4(all[0x12]).ip);
            Writer w = answer(0x100);
            if (type == 3) {
                const Client& c = *std::find_if(clients.begin(), clients.end(), [&](const Client& x) { return x.address == from; });
                attribute(w, 0x16, xorAddress(c.relayed));
                attribute(w, 0x20, xorAddress(from));
            }
            const std::uint8_t lifetime[] = {0, 0, 2, 88};
            attribute(w, 0xD, lifetime);
            send(from, w.out);
        }
    }
};

/// Both sides have only the relay (iceTransportPolicy "relay").
void testRelay(int lost)
{
    Link link;
    link.lost = lost;
    Relay relay;
    const Address here{"10.0.0.1", 1000}, there{"10.0.0.2", 2000};
    std::unique_ptr<Ice> a, b;
    std::string got, types;
    relay.send = [&](const Address& to, Bytes d) { link.send([&, to, d] { (to == here ? a : b)->receive(relay.address, d, link.now); }); };
    const auto events = [&](std::unique_ptr<Ice>& other, Address from) {
        Ice::Events e;
        e.send = [&, from](const Address& to, Bytes d) {
            CHECK(to == relay.address);
            link.send([&, from, d] { relay.receive(from, d); });
        };
        e.candidate = [&](const Candidate& c) {
            types += c.type + " ";
            link.items.push({link.now + 20, link.count++, [&, c] { other->addRemote(c); }});
        };
        e.gathered = [] {};
        e.state = [](Ice::State) {};
        e.data = [&](View d) { got += textOf(d); };
        return e;
    };
    a = std::make_unique<Ice>(events(b, here));
    b = std::make_unique<Ice>(events(a, there));
    a->setControlling(true);
    b->setControlling(false);
    a->setRemote(b->userFragment(), b->password());
    b->setRemote(a->userFragment(), a->password());
    const Ice::Server server{relay.address, true, "me", "secret"};
    a->gather({here}, {server}, true, link.now);
    b->gather({there}, {server}, true, link.now);
    const auto tick = [&] { a->tick(link.now), b->tick(link.now); };
    CHECK(link.run(20000, [&] { return a->state() == Ice::State::Connected && b->state() == Ice::State::Connected; }, tick));
    CHECK(types == "relay relay ");
    CHECK(a->selected() && a->selected()->relayed);
    link.lost = 0;
    a->send(bytesOf("\x80 over"));
    link.run(30, [] { return false; }, tick);
    CHECK(got == "\x80 over");
    // It lives for longer than one allocation.
    CHECK(!link.run(900000, [&] { return a->state() != Ice::State::Connected; }, tick));
    CHECK(relay.refused >= 2 && relay.wrong == 0 && relay.passed > 10);
}

void testSctp(int lost, int jitter)
{
    Link link;
    link.lost = lost;
    link.jitter = jitter;
    std::unique_ptr<Sctp> a, b;
    struct Side
    {
        std::vector<std::pair<std::uint16_t, std::string>> got;
        std::vector<std::string> opened;
        std::vector<std::uint16_t> closed;
        std::size_t sent = 0;
        bool aborted = false;
    } sideA, sideB;
    const auto events = [&](Side& side, std::unique_ptr<Sctp>& other) {
        Sctp::Events e;
        e.send = [&](Bytes d) { link.send([&, d] { other->receive(d, link.now); }); };
        e.connected = [] {};
        e.opened = [&](std::uint16_t s, const Sctp::Channel& c) {
            side.opened.push_back(std::to_string(s) + c.label + "/" + c.protocol + (c.ordered ? " ordered" : "") + (c.retransmits ? " r" + std::to_string(*c.retransmits) : "") +
                                  (c.lifetime ? " l" + std::to_string(*c.lifetime) : ""));
        };
        e.accepted = [](std::uint16_t) {};
        e.message = [&](std::uint16_t s, bool text, Bytes d) { side.got.emplace_back(s, (text ? "t:" : "b:") + std::string(textOf(d))); };
        e.closed = [&](std::uint16_t s) { side.closed.push_back(s); };
        e.sent = [&](std::uint16_t, std::size_t n) { side.sent += n; };
        e.aborted = [&] { side.aborted = true; };
        return e;
    };
    a = std::make_unique<Sctp>(events(sideA, b));
    b = std::make_unique<Sctp>(events(sideB, a));
    a->start(link.now);
    b->start(link.now);
    const auto tick = [&] { a->tick(link.now), b->tick(link.now); };
    CHECK(link.run(60000, [&] { return a->established() && b->established(); }, tick));
    a->open(0, {"one", "p"}, true, link.now);
    b->open(1, {"two", "", false, std::nullopt, 0u}, true, link.now);
    // Small ones in order, empty ones, and a large one.
    std::vector<std::string> expected;
    std::size_t size = 0;
    for (int i = 0; i < 300; ++i) {
        const std::string text = i == 5 ? "" : std::string(std::size_t(i * 37 % 3000), char('a' + i % 26)) + std::to_string(i);
        a->write(0, i % 2, viewOf(text), link.now);
        expected.push_back((i % 2 ? "t:" : "b:") + text);
        size += text.size();
    }
    std::string large(Sctp::kMaxMessage, '\0');
    for (std::size_t i = 0; i < large.size(); ++i)
        large[i] = char(i * 31 >> 3);
    a->write(0, false, viewOf(large), link.now);
    expected.push_back("b:" + large);
    size += large.size();
    CHECK(link.run(300000, [&] { return sideB.got.size() >= expected.size(); }, tick));
    bool same = sideB.got.size() == expected.size();
    for (std::size_t i = 0; same && i < expected.size(); ++i)
        same = sideB.got[i] == std::pair(std::uint16_t(0), expected[i]);
    CHECK(same);
    CHECK(sideA.sent == size);
    CHECK(sideB.opened == std::vector<std::string>{"0one/p ordered"});
    CHECK(sideA.opened == std::vector<std::string>{"1two/ r0"});
    // A channel that sends each message one time.
    for (int i = 0; i < 500; ++i) {
        b->write(1, true, viewOf(std::to_string(i)), link.now);
        link.run(4, [] { return false; }, tick);
    }
    link.run(5000, [] { return false; }, tick);
    CHECK(lost ? sideA.got.size() < 500 && sideA.got.size() > 300 : sideA.got.size() == 500);
    // The other channel still works after the messages that never came.
    b->open(3, {"three", ""}, true, link.now);
    b->write(3, true, viewOf("last"), link.now);
    CHECK(link.run(30000, [&] { return !sideA.got.empty() && sideA.got.back().second == "t:last"; }, tick));
    // Close, from one side; then the number is free again.
    a->close(0, link.now);
    CHECK(link.run(60000, [&] { return !sideB.closed.empty() && !sideA.closed.empty(); }, tick));
    CHECK(sideB.closed == std::vector<std::uint16_t>{0} && sideA.closed == std::vector<std::uint16_t>{0});
    link.run(3000, [] { return false; }, tick);
    a->open(0, {"again", ""}, true, link.now);
    a->write(0, true, viewOf("new"), link.now);
    CHECK(link.run(30000, [&] { return sideB.got.back().second == "t:new"; }, tick));
    CHECK(!sideA.aborted && !sideB.aborted);
}

/// The UDP of the engine: data goes only to an address that sent STUN.
void testNetwork()
{
    const std::shared_ptr<DatagramNetwork> network = makeDatagramNetwork();
    std::mutex mutex;
    std::vector<DatagramNetwork::Local> locals[2];
    std::string got[2];
    for (const int i : {0, 1})
        network->open(std::uint64_t(i), {[&, i](std::vector<DatagramNetwork::Local> l) {
                                             const std::lock_guard<std::mutex> lock(mutex);
                                             locals[i] = std::move(l);
                                         },
                                         [&, i](const std::string&, std::uint16_t, std::string d) {
                                             const std::lock_guard<std::mutex> lock(mutex);
                                             got[i] += d.size() < 20 ? d : "stun ";
                                         }});
    const auto wait = [&](const std::function<bool()>& done) {
        for (int i = 0; i < 200; ++i, std::this_thread::sleep_for(std::chrono::milliseconds(10)))
            if (const std::lock_guard<std::mutex> lock(mutex); done())
                return true;
        return false;
    };
    CHECK(wait([&] { return !locals[0].empty() && !locals[1].empty(); }));
    if (locals[0].empty() || locals[1].empty())
        return;
    const auto send = [&](int from, std::string d) { network->send(std::uint64_t(from), locals[1 - from][0].ip, locals[1 - from][0].port, std::move(d)); };
    std::string stun("\0\1\0\0\x21\x12\xA4\x42", 8);
    stun.resize(20, 'x');
    send(0, "no");
    send(0, stun);
    CHECK(wait([&] { return got[1] == "stun "; }));
    send(1, "yes");  // (port 0 took part)
    CHECK(wait([&] { return got[0] == "yes"; }));
    CHECK_EQ(got[1], "stun ");
    // The name of an address is good for this computer only.
    std::string found;
    network->resolve(locals[0][0].name, [&](std::vector<std::string> all) { found = all.empty() ? "" : all[0]; });
    CHECK_EQ(found, locals[0][0].ip);
}

void testMedia()
{
    // G.711 and the change of the rate: a tone keeps its level.
    Downsampler down;
    Upsampler up;
    std::vector<float> stereo, mono, back;
    for (int i = 0; i < 48000; ++i)
        stereo.insert(stereo.end(), 2, 0.5f * float(std::sin(i * 2 * 3.14159265 * 1000 / 48000)));
    for (int at = 0; at < 48000; at += 480)
        down.add(stereo.data() + 2 * at, 480, mono);
    CHECK(std::abs(int(mono.size()) - 8000) < 10);
    for (float& v : mono)
        v = fromMuLaw(toMuLaw(v));
    up.add(mono, back);
    double power = 0;
    for (std::size_t i = back.size() / 2; i < back.size(); ++i)
        power += back[i] * back[i];
    CHECK(std::abs(std::sqrt(power / (back.size() / 2.0)) - 0.3535) < 0.02);
    CHECK(toMuLaw(0) == 0xff && fromMuLaw(0xff) == 0 && fromMuLaw(toMuLaw(1)) > 0.95f && fromMuLaw(toMuLaw(-1)) < -0.95f);

    // Pictures through the encoder, packets and the decoder; packets come late, or again after a request.
    platform::Platform& p = platform::defaultPlatform();
    const auto encoder = p.createVideoEncoder(320, 240, 800000);
    const auto decoder = p.createVideoDecoder();
    CHECK(encoder && decoder);
    if (!encoder || !decoder)
        return;
    Link link;
    link.lost = 10;
    link.jitter = 15;
    VideoQueue queue;
    std::map<std::uint16_t, Packet> history;
    std::uint16_t sequence = 65400;
    int shown = 0, keys = 0, sent = 0;
    double error = 0;
    bool wantsKey = true;
    CHECK(!link.run(4000, [] { return false; }, [&] {
        const int at = int(link.now) - 1000;
        if (at % 33 == 0 && at < 3300) {
            platform::VideoFrame f;
            f.width = 320, f.height = 240;
            f.data.assign(320 * 240 * 3 / 2, 128);
            for (int y = 0; y < 240; ++y)
                for (int x = 0; x < 320; ++x)
                    f.data[std::size_t(y) * 320 + x] = std::uint8_t(x < 160 ? 40 : 200);
            std::string picture;
            CHECK(encoder->encode(f, std::exchange(wantsKey, false), link.now / 1000, picture));
            CHECK(!picture.empty());
            ++sent;
            std::vector<Bytes> parts = splitH264(picture);
            for (std::size_t i = 0; i < parts.size(); ++i) {
                Packet packet;
                packet.sequence = sequence++, packet.time = std::uint32_t(at * 90), packet.marker = i + 1 == parts.size(), packet.data = parts[i];
                history[packet.sequence] = packet;
                link.send([&, packet] { queue.add(packet, link.now); });
            }
        }
        for (const std::uint16_t n : queue.missing(link.now))
            if (history.count(n))
                link.send([&, packet = history[n]] { queue.add(packet, link.now); });
        while (const auto picture = queue.next(link.now)) {
            keys += picture->key;
            CHECK(decoder->decode(picture->data, link.now / 1000, [&](std::shared_ptr<const platform::VideoFrame> f) {
                ++shown;
                CHECK(f->width == 320 && f->height == 240);
                error = std::max(error, std::abs(f->data[320 * 100 + 40] - 40.0) + std::abs(f->data[320 * 200 + 280] - 200.0) + std::abs(f->data[320 * 240 + 100] - 128.0));
            }));
        }
        if (queue.needsKey(link.now) && sent > 0)
            wantsKey = true;
    }));
    CHECK(sent == 100 && shown > 85 && keys >= 1);
    CHECK(error < 12);
    std::printf("pictures: %d sent, %d shown, %d keys, error %.0f\n", sent, shown, keys, error);
    CHECK(p.createSoundDecoder() != nullptr);
}

const char* const kPage = R"(<title>t</title><video id=v></video><script>
globalThis.pair = async (add, configuration) => {
    const a = new RTCPeerConnection(configuration), b = new RTCPeerConnection(configuration);
    globalThis.a = a; globalThis.b = b; globalThis.log = []; globalThis.lines = [];
    a.onicecandidate = (e) => { if (e.candidate) { lines.push(e.candidate.candidate); b.addIceCandidate(e.candidate); } };
    b.onicecandidate = (e) => { if (e.candidate) a.addIceCandidate(e.candidate.toJSON()); };
    a.onnegotiationneeded = async () => { log.push('needed'); await call(a, b); };
    await add?.(a, b);
    return [a, b];
};
globalThis.call = async (a, b) => {
    await a.setLocalDescription();
    await b.setRemoteDescription(JSON.parse(JSON.stringify(a.localDescription)));
    await b.setLocalDescription();
    await a.setRemoteDescription(b.localDescription);
};
globalThis.until = async (f, ms = 8000) => { for (const end = Date.now() + ms; Date.now() < end; await new Promise((r) => setTimeout(r, 10))) { const v = await f(); if (v) return v; } throw new Error('too late: ' + f); };
globalThis.once = (t, type) => new Promise((r) => t.addEventListener(type, r, { once: true }));
</script>)";

void testPage()
{
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config);
    server.onGet("/", [](http::HttpContext& c) { c.text(kPage, "text/html"); });
    std::thread thread([&] { server.run(); });
    for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    Devices devices;
    {
        WebViewConfiguration c;
        c.platform = &devices;
        c.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        c.askPermission = [](const PermissionRequest&, std::function<void(bool)> reply) { reply(true); };
        Tab tab(c);
        CHECK(tab.open("http://127.0.0.1:" + std::to_string(server.boundPort()) + "/"));
        // Data only: channels of all kinds, with text, bytes and a blob.
        CHECK_EQ(tab.eval("(async () => { const [a, b] = await pair((a) => { globalThis.ch = a.createDataChannel('chat', { protocol: 'p' }); });"
                          " const { channel } = await once(b, 'datachannel'); globalThis.other = channel; const got = []; channel.onmessage = (e) => got.push(typeof e.data === 'string' ? e.data : e.data.byteLength);"
                          " await until(() => ch.readyState === 'open'); ch.send('h\u00e9llo'); ch.send(''); ch.send(new Uint8Array(200000)); ch.send(new Blob(['abc'])); await until(() => got.length === 4);"
                          " await until(() => a.connectionState === 'connected' && b.connectionState === 'connected');"
                          " return [got.join('/'), channel.label, channel.protocol, channel.ordered, channel.id, ch.id, ch.bufferedAmount, a.signalingState, a.iceConnectionState, log.join()].join(); })()", 15000),
                 "h\u00e9llo//200000/3,chat,p,true,1,1,0,stable,connected,needed");
        // A page without the camera does not tell the address of the computer.
        CHECK_EQ(tab.eval("lines.length > 0 && lines.every((l) => / [0-9a-f-]{36}\\.local \\d+ typ host/.test(l))"), "true");
        CHECK_EQ(tab.eval("(async () => { const done = once(other, 'close'); ch.close(); const s = ch.readyState; await done; await until(() => ch.readyState === 'closed'); return s + other.readyState; })()"), "closingclosed");
        CHECK_EQ(tab.eval("(async () => { const x = a.createDataChannel('n', { negotiated: true, id: 7, ordered: false, maxRetransmits: 0 }), y = b.createDataChannel('n', { negotiated: true, id: 7 });"
                          " await until(() => x.readyState === 'open' && y.readyState === 'open'); y.send('back'); const e = await once(x, 'message'); return e.data + x.ordered + x.maxRetransmits; })()"), "backfalse0");
        // Sound and pictures, added to the connection that is there.
        CHECK_EQ(tab.eval("(async () => { globalThis.s = await navigator.mediaDevices.getUserMedia({ audio: true, video: { width: 320, height: 240 } }); globalThis.tracks = [];"
                          " b.ontrack = (e) => tracks.push(e); for (const t of s.getTracks()) a.addTrack(t, s); await until(() => tracks.length === 2);"
                          " v.muted = true; v.srcObject = tracks[0].streams[0]; await v.play(); await until(() => !tracks[0].track.muted && !tracks[1].track.muted);"
                          " return [tracks.map((e) => e.track.kind + (e.streams[0].id === s.id) + e.transceiver.currentDirection).join('/'), v.videoWidth, v.videoHeight, log.length].join(); })()", 15000),
                 "audiotruerecvonly/videotruerecvonly,320,240,2");
        CHECK_EQ(tab.eval("until(() => { const c = document.createElement('canvas'); c.width = 320; c.height = 240; const g = c.getContext('2d'); g.drawImage(v, 0, 0); const [r, gr, bl] = g.getImageData(240, 100, 1, 1).data;"
                          " const [dark] = g.getImageData(60, 100, 1, 1).data; return r > 200 && gr < 60 && bl < 60 && dark < 30; })"), "true");
        tab.view.mouseDown(5, 5);  // (sound needs a click)
        tab.view.mouseUp(5, 5);
        // The tone of the microphone is there at the other side.
        CHECK_EQ(tab.eval("(async () => { const x = new AudioContext(), an = x.createAnalyser(); await x.resume(); an.fftSize = 2048; x.createMediaStreamSource(tracks[0].streams[0]).connect(an); const d = new Float32Array(1024);"
                          " return until(() => { an.getFloatFrequencyData(d); let m = 0; for (let i = 0; i < 1024; ++i) if (d[i] > d[m]) m = i; return d[m] > -30 && Math.abs(m * x.sampleRate / 2048 - 1000) < 40; }); })()"), "true");
        CHECK_EQ(tab.eval("(async () => { const look = async () => { const r = [...(await b.getStats()).values()], i = r.filter((x) => x.type === 'inbound-rtp'); return i.length === 2 && i.every((x) => x.packetsReceived > 5 && x.bytesReceived > 100) && r.some((x) => x.type === 'candidate-pair'); }; return until(look); })()"),
                 "true");
        // Another track, no track, a direction that changes.
        CHECK_EQ(tab.eval("(async () => { const sender = a.getSenders().find((x) => x.track.kind === 'video'); const t = sender.track; await sender.replaceTrack(null); await sender.replaceTrack(t); a.removeTrack(sender);"
                          " await until(() => tracks[1].track.muted); return [tracks[1].streams[0].getTracks().length, a.getTransceivers()[1].currentDirection, b.getTransceivers()[1].currentDirection].join(); })()"), "1,inactive,inactive");
        CHECK_EQ(tab.eval("(async () => { const before = a.localDescription.sdp.match(/ice-ufrag:(.*)/)[1]; a.restartIce(); await until(() => a.signalingState === 'stable' && a.localDescription.sdp.match(/ice-ufrag:(.*)/)[1] !== before);"
                          " const x = a.createDataChannel('after'); const { channel } = await once(b, 'datachannel'); x.send('ok'); return (await once(channel, 'message')).data; })()"), "ok");
        CHECK_EQ(tab.eval("(async () => { a.close(); const e = a.signalingState + a.connectionState; await until(() => b.connectionState !== 'connected'); b.close(); s.getTracks().forEach((t) => t.stop()); let m; try { a.createDataChannel('x'); } catch (x) { m = x.name; } return e + m; })()"),
                 "closedclosedInvalidStateError");
        // Rules of the interface.
        CHECK_EQ(tab.eval("new RTCPeerConnection().createAnswer()").substr(0, 24), "error: InvalidStateError");
        CHECK_EQ(tab.eval("(async () => { const p = new RTCPeerConnection(); p.addTransceiver('video'); p.addTransceiver('audio', { direction: 'recvonly' }); const o = await p.createOffer(); p.close();"
                          " return [o.type, (o.sdp.match(/^m=/gm) ?? []).length, /a=group:BUNDLE 0 1/.test(o.sdp), /H264\\/90000/.test(o.sdp), /opus\\/48000\\/2/.test(o.sdp), /PCMU\\/8000/.test(o.sdp), /a=recvonly/.test(o.sdp), /a=setup:actpass/.test(o.sdp)].join(); })()"),
                 "offer,2,true,true,true,true,true,true");
        // Both sides offer at one time: the polite one goes back.
        CHECK_EQ(tab.eval("(async () => { const [a, b] = await pair(); a.onnegotiationneeded = null; a.createDataChannel('x'); b.createDataChannel('y'); await a.setLocalDescription(); await b.setLocalDescription();"
                          " await b.setRemoteDescription(a.localDescription); const s = b.signalingState; await b.setLocalDescription(); await a.setRemoteDescription(b.localDescription);"
                          " const names = await Promise.all([once(a, 'datachannel'), once(b, 'datachannel')]); a.close(); b.close(); return s + names.map((e) => e.channel.label).join(''); })()"), "have-remote-offeryx");
        // The page goes while a connection is open.
        CHECK_EQ(tab.eval("(async () => { const [a, b] = await pair((a) => a.createDataChannel('x')); await until(() => a.connectionState === 'connected'); return 'open'; })()"), "open");
        CHECK(tab.open("http://127.0.0.1:" + std::to_string(server.boundPort()) + "/?2"));
        if (!tab.console.empty())
            std::fprintf(stderr, "console: %s\n", tab.console.c_str());
        CHECK(tab.console.empty());
    }
    runUntil([&] { return devices.cameras + devices.microphones == 0; });
    server.stop();
    thread.join();
}

}  // namespace

int main()
{
    for (const int lost : {0, 20}) {
        testDtls(lost);
        testIce(lost);
        testRelay(lost);
        testSctp(lost / 2, lost ? 20 : 0);
    }
    testWrongCertificate();
    testNetwork();
    testMedia();
    testPage();
    return check::finish("webrtc");
}
