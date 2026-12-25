// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/dtls.hpp"

#include <algorithm>
#include <cstring>

#include "crypt/hmac.hpp"
#include "crypt/random.hpp"
#include "crypt/x25519.hpp"
#include "hash/digests.hpp"

namespace webkit::rtc {

namespace {

enum Content : std::uint8_t { ChangeCipher = 20, Alert = 21, Handshake = 22, Application = 23 };
enum Type : std::uint8_t {
    ClientHello = 1, ServerHello = 2, HelloVerify = 3, CertificateList = 11, ServerKeyExchange = 12, CertificateRequest = 13, ServerDone = 14,
    CertificateVerify = 15, ClientKeyExchange = 16, Finished = 20
};
constexpr std::uint16_t kVersion = 0xFEFD, kEcdsaSuite = 0xC02B, kRsaSuite = 0xC02F, kX25519 = 29, kP256 = 23, kEcdsa = 0x0403, kRsa = 0x0401;
constexpr std::size_t kMtu = 1200;

/// The PRF of TLS 1.2 with SHA-256.
Bytes prf(View secret, std::string_view label, View seed, std::size_t size)
{
    using Hmac = crypto::Hmac<hash::Sha256>;
    Writer s;
    s.add(label).add(seed);
    Bytes a = s.out, out;
    while (out.size() < size) {
        Hmac next(secret.data(), secret.size());
        next.update(a.data(), a.size());
        a.resize(32);
        next.finish(a.data());
        Hmac block(secret.data(), secret.size());
        block.update(a.data(), a.size());
        block.update(s.out.data(), s.out.size());
        std::uint8_t digest[32];
        block.finish(digest);
        out.insert(out.end(), digest, digest + 32);
    }
    out.resize(size);
    return out;
}

Bytes randomBytes(std::size_t size)
{
    Bytes out(size);
    crypto::randomBytes(out.data(), size);
    return out;
}

/// Runs f(type, body) for each extension.
template <class F>
void extensions(Reader& r, F&& f)
{
    if (r.empty())
        return;
    Reader all(r.take(r.u16()));
    while (all.ok && !all.empty()) {
        const std::uint16_t type = all.u16();
        const View body = all.take(all.u16());
        if (all.ok)
            f(type, Reader(body));
    }
    r.ok = r.ok && all.ok;
}

bool hasNumber(View list, std::uint16_t value)
{
    Reader r(list);
    while (r.left.size() >= 2)
        if (r.u16() == value)
            return true;
    return false;
}

}  // namespace

Dtls::Dtls(bool client, std::shared_ptr<const Certificate> certificate, Bytes fingerprint, Events events)
    : client_(client), certificate_(std::move(certificate)), fingerprint_(std::move(fingerprint)), events_(std::move(events)), random_(randomBytes(32))
{
}

void Dtls::start(double now)
{
    if (!client_)
        return;
    clientHello();
    flush();
    wait_ = 200;
    resendAt_ = now + wait_;
}

// ------------------------------------------------------------------------------------------------ records ---

/// One record goes into the datagram, sealed when the keys are there.
void Dtls::record(std::uint8_t type, View body)
{
    Writer w;
    w.u8(type).u16(kVersion).u16(epoch_).number(recordSequence_, 6);
    const std::uint64_t sequence = std::uint64_t(epoch_) << 48 | recordSequence_++;
    if (epoch_ == 0) {
        w.sized(body, 2);
    } else {
        std::uint8_t nonce[12];
        std::memcpy(nonce, writeSalt_, 4);
        Writer explicitPart, associated;
        explicitPart.number(sequence, 8);
        std::memcpy(nonce + 4, explicitPart.out.data(), 8);
        associated.number(sequence, 8).u8(type).u16(kVersion).u16(body.size());
        Bytes sealed(body.size() + 16);
        writeKey_->seal(sealed.data(), sealed.data() + body.size(), nonce, associated.out.data(), associated.out.size(), body.data(), body.size());
        w.u16(8 + sealed.size()).add(explicitPart.out).add(sealed);
    }
    if (datagram_.size() + w.out.size() > kMtu)
        flush();
    datagram_.insert(datagram_.end(), w.out.begin(), w.out.end());
}

void Dtls::flush()
{
    if (!datagram_.empty())
        events_.send(std::exchange(datagram_, {}));
}

void Dtls::receive(View datagram, double now)
{
    Reader r(datagram);
    while (!r.empty() && state_ != State::Closed && state_ != State::Failed) {
        const View whole = r.left;
        const std::uint8_t type = r.u8();
        const std::uint16_t version = r.u16(), epoch = r.u16();
        const std::uint64_t sequence = r.number(6);
        View body = r.take(r.u16());
        if (!r.ok || (version >> 8) != 0xFE)
            return;
        Bytes plain;
        if (epoch == 1) {
            if (!readKey_ || !peerCipher_) {
                if (early_.size() < 16)
                    early_.emplace_back(whole.begin(), whole.begin() + std::ptrdiff_t(13 + body.size()));
                continue;
            }
            const std::uint64_t behind = highest_ > sequence ? highest_ - sequence : 0;
            if (behind >= 64 || (sequence <= highest_ && (window_ >> behind & 1)))
                continue;  // (a copy)
            if (!open(whole.first(3), std::uint64_t(1) << 48 | sequence, body, plain))
                continue;
            if (sequence > highest_) {
                window_ = sequence - highest_ >= 64 ? 0 : window_ << (sequence - highest_);
                highest_ = sequence;
            }
            window_ |= std::uint64_t(1) << (highest_ - sequence);
            body = plain;
        } else if (epoch != 0 || type == Application) {
            continue;
        }
        try {
            if (type == Handshake) {
                // (After the handshake: only the last flight of the peer again, which means that ours did not come.)
                fragment(body, now);
            } else if (type == ChangeCipher && epoch == 0 && readKey_ && !peerCipher_ && (!client_ || step_ == ServerDone) && (client_ || verified_)) {
                peerCipher_ = true;
                for (const Bytes& e : std::exchange(early_, {}))
                    receive(e, now);
            } else if (type == Alert && epoch == epoch_ && body.size() == 2 && (body[0] == 2 || body[1] == 0)) {
                if (body[1] == 0) {
                    state_ = State::Closed;
                    events_.closed();
                } else {
                    fail();
                }
            } else if (type == Application && state_ == State::Connected) {
                events_.data(body);
            }
        } catch (const Failure&) {
            fail();
        }
    }
}

bool Dtls::open(View header, std::uint64_t sequence, View body, Bytes& out)
{
    if (body.size() < 24)
        return false;
    std::uint8_t nonce[12];
    std::memcpy(nonce, readSalt_, 4);
    std::memcpy(nonce + 4, body.data(), 8);
    const std::size_t size = body.size() - 24;
    Writer associated;
    associated.number(sequence, 8).add(header).u16(size);
    out.resize(size);
    return readKey_->open(out.data(), nonce, associated.out.data(), associated.out.size(), body.data() + 8, size, body.data() + 8 + size);
}

void Dtls::write(View data)
{
    if (state_ != State::Connected)
        return;
    record(Application, data);
    flush();
}

void Dtls::close()
{
    if (state_ == State::Connected) {
        const std::uint8_t closeNotify[] = {1, 0};
        record(Alert, closeNotify);
        flush();
    }
    state_ = State::Closed;
}

void Dtls::fail()
{
    if (state_ == State::Failed)
        return;
    const std::uint8_t handshakeFailure[] = {2, 40};
    record(Alert, handshakeFailure);
    flush();
    state_ = State::Failed;
    events_.closed();
}

// ----------------------------------------------------------------------------------------------- messages ---

void Dtls::handshake(std::uint8_t type, View body)
{
    if (std::exchange(answered_, false))
        flight_.clear();
    Writer w;
    w.u8(type).number(body.size(), 3).u16(sendSequence_++).number(0, 3).number(body.size(), 3).add(body);
    transcript_.insert(transcript_.end(), w.out.begin(), w.out.end());
    record(Handshake, w.out);
    flight_.push_back({Handshake, epoch_ != 0, std::move(w.out)});
}

void Dtls::tick(double now)
{
    if (state_ != State::Handshake || flight_.empty() || now < resendAt_ || answered_)
        return;
    wait_ = std::min(wait_ * 2, 5000.0);
    resendAt_ = now + wait_;
    // The records again, each one with its keys and a new number.
    const std::uint16_t epoch = epoch_;
    for (const Part& p : flight_) {
        if (p.sealed || epoch == 0) {
            record(p.type, p.body);
        } else {
            // (Epoch 0 goes on from a number that no record had.)
            epoch_ = 0;
            std::swap(recordSequence_, plainSequence_);
            record(p.type, p.body);
            std::swap(recordSequence_, plainSequence_);
            epoch_ = epoch;
        }
    }
    flush();
}

void Dtls::fragment(View body, double now)
{
    Reader r(body);
    while (!r.empty()) {
        const std::uint8_t type = r.u8();
        const std::size_t size = std::size_t(r.number(3));
        const std::uint16_t sequence = r.u16();
        const std::size_t offset = std::size_t(r.number(3)), count = std::size_t(r.number(3));
        const View part = r.take(count);
        if (!r.ok || size > 16384 || offset + count > size)
            throw Failure();
        if (sequence < receiveSequence_) {
            // The peer sends its flight again: it did not get ours.
            if ((state_ == State::Connected || !answered_) && !flight_.empty() && now - resentAt_ > 100) {
                resentAt_ = now;
                const State state = std::exchange(state_, State::Handshake);
                resendAt_ = 0;
                tick(now);
                state_ = state;
            }
            continue;
        }
        if (sequence > receiveSequence_ + 10 || state_ != State::Handshake)  // (nothing new after the handshake)
            continue;
        Message& m = messages_[sequence];
        if (m.have.empty() && m.body.empty()) {
            m.type = type;
            m.body.resize(size);
            m.have.resize(size);
            m.missing = size;
        }
        if (m.type != type || m.body.size() != size)
            throw Failure();
        for (std::size_t i = 0; i < count; ++i) {
            m.missing -= m.have[offset + i] ? 0 : 1;
            m.have[offset + i] = true;
            m.body[offset + i] = part[i];
        }
    }
    for (auto it = messages_.find(receiveSequence_); it != messages_.end() && it->second.missing == 0; it = messages_.find(receiveSequence_)) {
        const Message m = std::move(it->second);
        messages_.erase(it);
        ++receiveSequence_;
        answered_ = true;
        next(m.type, m.body, now);
        if (state_ != State::Handshake)
            return;
    }
}

/// The next message of the peer, in order.
void Dtls::next(std::uint8_t type, const Bytes& body, double now)
{
    const auto expect = [&](bool ok) {
        if (!ok)
            throw Failure();
    };
    const Bytes before = type == Finished || type == CertificateVerify ? transcript_ : Bytes();
    Writer header;
    header.u8(type).number(body.size(), 3).u16(receiveSequence_ - 1).number(0, 3).number(body.size(), 3).add(body);
    if (type != HelloVerify)
        transcript_.insert(transcript_.end(), header.out.begin(), header.out.end());
    const int last = std::exchange(step_, int(type));
    Reader r(body);
    // (The Finished message is the only one with the new keys.)
    expect((type == Finished) == peerCipher_);
    if (client_) {
        switch (type) {
        case HelloVerify: {
            expect(last == 0);
            r.u16();
            const View cookie = r.take(r.u8());
            expect(r.ok);
            cookie_.assign(cookie.begin(), cookie.end());
            transcript_.clear();
            clientHello();
            step_ = 0;
            break;
        }
        case ServerHello:
            expect(last == 0);
            readServerHello(body);
            return;
        case CertificateList:
            expect(last == ServerHello);
            readCertificate(body);
            return;
        case ServerKeyExchange: {
            expect(last == CertificateList && r.u8() == 3);
            group_ = r.u16();
            const View point = r.take(r.u8());
            expect(r.ok);
            const View parameters = View(body).first(body.size() - r.left.size());
            const std::uint16_t algorithm = r.u16();
            const View signature = r.take(r.u16());
            Writer data;
            data.add(random_).add(peerRandom_).add(parameters);
            expect(r.ok && r.empty() && verifyWith(peerCertificate_, algorithm, data.out, signature));
            cookie_.assign(point.begin(), point.end());  // (kept until ServerHelloDone)
            return;
        }
        case CertificateRequest:
            expect(last == ServerKeyExchange);
            wantsCertificate_ = true;
            return;
        case ServerDone: {
            expect((last == ServerKeyExchange || last == CertificateRequest) && body.empty());
            if (wantsCertificate_)
                sendCertificate();
            Bytes premaster, point;
            if (group_ == kX25519 && cookie_.size() == 32) {
                crypto::randomBytes(secret_, sizeof secret_);
                premaster.resize(32);
                point.resize(32);
                crypto::x25519Public(point.data(), secret_);
                expect(crypto::x25519(premaster.data(), secret_, cookie_.data()));
            } else if (group_ == kP256 && (agreement_ = makeKey(false))) {
                premaster = agreement_->agree(cookie_);
                point = agreement_->publicPoint();
            }
            expect(!premaster.empty());
            Writer exchange;
            exchange.sized(point, 1);
            handshake(ClientKeyExchange, exchange.out);
            makeSecrets(premaster);
            if (wantsCertificate_) {
                Writer verify;
                verify.u16(kEcdsa).sized(signDer(*certificate_->key, transcript_), 2);
                handshake(CertificateVerify, verify.out);
            }
            changeCipher();
            sendFinished();
            break;
        }
        case Finished:
            expect(last == ServerDone && r.take(12).size() == 12 && r.empty());
            transcript_ = before;
            expect(crypto::equalConstantTime(body.data(), finishedData(false).data(), 12));
            return done();
        default:
            throw Failure();
        }
    } else {
        switch (type) {
        case ClientHello: {
            expect(last == 0);
            readClientHello(body);
            Writer hello;
            hello.u16(kVersion).add(random_).u8(0).u16(kEcdsaSuite).u8(0);
            Writer more;
            more.u16(0xff01).u16(1).u8(0);          // (no renegotiation)
            more.u16(11).u16(2).u8(1).u8(0);        // (points are not compressed)
            more.u16(14).u16(5).u16(2).u16(1).u8(0);  // use_srtp: AES128_CM_HMAC_SHA1_80
            if (extended_)
                more.u16(23).u16(0);
            hello.sized(more.out, 2);
            handshake(ServerHello, hello.out);
            sendCertificate();
            Writer parameters;
            Bytes point;
            if (group_ == kX25519) {
                crypto::randomBytes(secret_, sizeof secret_);
                point.resize(32);
                crypto::x25519Public(point.data(), secret_);
            } else {
                agreement_ = makeKey(false);
                expect(agreement_ != nullptr);
                point = agreement_->publicPoint();
            }
            parameters.u8(3).u16(group_).sized(point, 1);
            Writer data;
            data.add(peerRandom_).add(random_).add(parameters.out);
            parameters.u16(kEcdsa).sized(signDer(*certificate_->key, data.out), 2);
            handshake(ServerKeyExchange, parameters.out);
            Writer request;
            request.u8(2).u8(64).u8(1).u16(4).u16(kEcdsa).u16(kRsa).u16(0);  // (ECDSA or RSA; no names of authorities)
            handshake(CertificateRequest, request.out);
            handshake(ServerDone, {});
            break;
        }
        case CertificateList:
            expect(last == ClientHello);
            readCertificate(body);
            return;
        case ClientKeyExchange: {
            expect(last == CertificateList);
            const View point = r.take(r.u8());
            expect(r.ok && r.empty());
            Bytes premaster;
            if (group_ == kX25519) {
                premaster.resize(32);
                expect(point.size() == 32 && crypto::x25519(premaster.data(), secret_, point.data()));
            } else {
                premaster = agreement_->agree(point);
                expect(!premaster.empty());
            }
            makeSecrets(premaster);
            return;
        }
        case CertificateVerify: {
            expect(last == ClientKeyExchange);
            const std::uint16_t algorithm = r.u16();
            const View signature = r.take(r.u16());
            expect(r.ok && r.empty() && verifyWith(peerCertificate_, algorithm, before, signature));
            verified_ = true;
            return;
        }
        case Finished: {
            expect(last == CertificateVerify && verified_ && r.take(12).size() == 12 && r.empty());
            const Bytes after = std::exchange(transcript_, before);
            expect(crypto::equalConstantTime(body.data(), finishedData(true).data(), 12));
            transcript_ = after;
            changeCipher();
            sendFinished();
            flush();
            return done();
        }
        default:
            throw Failure();
        }
    }
    flush();
    wait_ = 200;
    resendAt_ = now + wait_;
}

void Dtls::done()
{
    state_ = State::Connected;
    events_.connected();
}

void Dtls::clientHello()
{
    Writer w;
    w.u16(kVersion).add(random_).u8(0).sized(cookie_, 1);
    w.u16(4).u16(kEcdsaSuite).u16(kRsaSuite).u8(1).u8(0);
    Writer more;
    more.u16(0xff01).u16(1).u8(0);
    more.u16(10).u16(6).u16(4).u16(kX25519).u16(kP256);
    more.u16(11).u16(2).u8(1).u8(0);
    more.u16(13).u16(6).u16(4).u16(kEcdsa).u16(kRsa);
    more.u16(14).u16(5).u16(2).u16(1).u8(0);
    more.u16(23).u16(0);
    w.sized(more.out, 2);
    handshake(ClientHello, w.out);
}

void Dtls::readClientHello(View body)
{
    Reader r(body);
    r.u16();
    const View random = r.take(32);
    r.take(r.u8());
    r.take(r.u8());
    const View suites = r.take(r.u16());
    r.take(r.u8());
    bool srtp = false;
    extensions(r, [&](std::uint16_t type, Reader e) {
        if (type == 10) {
            const View groups = e.take(e.u16());
            group_ = hasNumber(groups, kX25519) ? kX25519 : hasNumber(groups, kP256) ? kP256 : std::uint16_t(0);
        } else if (type == 14) {
            srtp = hasNumber(e.take(e.u16()), 1);
        } else if (type == 23) {
            extended_ = true;
        }
    });
    if (!r.ok || !hasNumber(suites, kEcdsaSuite) || group_ == 0 || !srtp)
        throw Failure();
    peerRandom_.assign(random.begin(), random.end());
    suite_ = kEcdsaSuite;
}

void Dtls::readServerHello(View body)
{
    Reader r(body);
    const std::uint16_t version = r.u16();
    const View random = r.take(32);
    r.take(r.u8());
    suite_ = r.u16();
    const std::uint8_t compression = r.u8();
    bool srtp = false;
    extensions(r, [&](std::uint16_t type, Reader e) {
        if (type == 14)
            srtp = hasNumber(e.take(e.u16()), 1);
        else if (type == 23)
            extended_ = true;
    });
    if (!r.ok || version != kVersion || (suite_ != kEcdsaSuite && suite_ != kRsaSuite) || compression != 0 || !srtp)
        throw Failure();
    peerRandom_.assign(random.begin(), random.end());
}

void Dtls::readCertificate(View body)
{
    Reader r(body);
    Reader list(r.take(std::size_t(r.number(3))));
    const View first = list.take(std::size_t(list.number(3)));
    // The fingerprint of the session description is what tells who the peer is.
    if (!r.ok || !list.ok || first.empty() || sha256(first) != fingerprint_)
        throw Failure();
    peerCertificate_.assign(first.begin(), first.end());
}

void Dtls::sendCertificate()
{
    Writer w;
    w.number(certificate_->der.size() + 3, 3).sized(certificate_->der, 3);
    handshake(CertificateList, w.out);
}

// --------------------------------------------------------------------------------------------------- keys ---

void Dtls::makeSecrets(View premaster)
{
    const Bytes& client = client_ ? random_ : peerRandom_;
    const Bytes& server = client_ ? peerRandom_ : random_;
    Writer randoms, reversed;
    randoms.add(client).add(server);
    reversed.add(server).add(client);
    master_ = extended_ ? prf(premaster, "extended master secret", sha256(transcript_), 48) : prf(premaster, "master secret", randoms.out, 48);
    const Bytes keys = prf(master_, "key expansion", reversed.out, 40);
    const std::uint8_t *clientKey = keys.data(), *serverKey = clientKey + 16, *clientSalt = clientKey + 32, *serverSalt = clientKey + 36;
    writeKey_.emplace(client_ ? clientKey : serverKey, 16);
    readKey_.emplace(client_ ? serverKey : clientKey, 16);
    std::memcpy(writeSalt_, client_ ? clientSalt : serverSalt, 4);
    std::memcpy(readSalt_, client_ ? serverSalt : clientSalt, 4);
    crypto::secureClear(secret_, sizeof secret_);
    agreement_.reset();
}

void Dtls::changeCipher()
{
    if (std::exchange(answered_, false))
        flight_.clear();
    const std::uint8_t one[] = {1};
    record(ChangeCipher, one);
    flight_.push_back({ChangeCipher, false, Bytes{1}});
    epoch_ = 1;
    plainSequence_ = std::exchange(recordSequence_, 0);
}

Bytes Dtls::finishedData(bool client) const
{
    return prf(master_, client ? "client finished" : "server finished", sha256(transcript_), 12);
}

void Dtls::sendFinished() { handshake(Finished, finishedData(client_)); }

Bytes Dtls::exported(std::size_t size) const
{
    Writer randoms;
    randoms.add(client_ ? random_ : peerRandom_).add(client_ ? peerRandom_ : random_);
    return prf(master_, "EXTRACTOR-dtls_srtp", randoms.out, size);
}

}  // namespace webkit::rtc
