// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// DTLS 1.2 (RFC 6347) as peer connections use it: both sides have a certificate that signs itself, whose fingerprint came
// with the session description; the keys of SRTP come from the handshake (RFC 5764). The suite is ECDHE with AES-128-GCM.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>

#include "crypt/aes.hpp"
#include "rtc/keys.hpp"

namespace webkit::rtc {

class Dtls
{
public:
    enum class State { Handshake, Connected, Closed, Failed };
    struct Events
    {
        std::function<void(Bytes datagram)> send;
        std::function<void()> connected;
        std::function<void(View data)> data;
        std::function<void()> closed;  ///< also after a failure
    };

    /// `fingerprint`: the SHA-256 digest of the certificate that the peer must have.
    Dtls(bool client, std::shared_ptr<const Certificate> certificate, Bytes fingerprint, Events events);

    /// Times are in milliseconds.
    void start(double now);
    void receive(View datagram, double now);
    /// Sends the last flight again when no answer came. Call it often.
    void tick(double now);
    void write(View data);
    void close();
    State state() const { return state_; }
    /// The keying material for SRTP: the key of the client, of the server, the salt of the client, of the server.
    Bytes srtpKeys() const { return exported(60); }
    bool isClient() const { return client_; }

private:
    struct Message
    {
        std::uint8_t type = 0;
        Bytes body;
        std::vector<bool> have;
        std::size_t missing = 0;
    };
    struct Failure {};

    void record(std::uint8_t type, View body);
    void handshake(std::uint8_t type, View body);
    void flush();
    void fragment(View body, double now);
    void next(std::uint8_t type, const Bytes& body, double now);
    void clientHello();
    void readClientHello(View body);
    void readServerHello(View body);
    void readCertificate(View body);
    void sendCertificate();
    void makeSecrets(View premaster);
    void changeCipher();
    void sendFinished();
    Bytes finishedData(bool client) const;
    Bytes exported(std::size_t size) const;
    bool open(View header, std::uint64_t sequence, View body, Bytes& out);
    void fail();
    void done();

    const bool client_;
    const std::shared_ptr<const Certificate> certificate_;
    const Bytes fingerprint_;
    const Events events_;
    State state_ = State::Handshake;

    Bytes transcript_;      ///< the messages of the handshake
    Bytes random_, peerRandom_, cookie_, peerCertificate_, master_;
    std::unique_ptr<PrivateKey> agreement_;  ///< P-256
    std::uint8_t secret_[32] = {};           ///< X25519
    std::uint16_t group_ = 0;
    std::uint16_t suite_ = 0;
    bool extended_ = false, wantsCertificate_ = false, verified_ = false;
    int step_ = 0;  ///< the type of the last message of the peer

    std::uint16_t sendSequence_ = 0, receiveSequence_ = 0;  ///< of the messages
    std::map<std::uint16_t, Message> messages_;             ///< of the peer, not complete or not in order
    std::uint16_t epoch_ = 0;
    std::uint64_t recordSequence_ = 0, plainSequence_ = 0;  ///< the next record; of epoch 0, when epoch 1 has begun
    bool peerCipher_ = false;     ///< the peer changed to its keys
    std::vector<Bytes> early_;    ///< records that came before the keys
    std::optional<crypto::AesGcm> writeKey_, readKey_;
    std::uint8_t writeSalt_[4] = {}, readSalt_[4] = {};
    std::uint64_t highest_ = 0, window_ = 0;  ///< the records of epoch 1 that came

    // The last flight: its records' contents, to send them again.
    struct Part
    {
        std::uint8_t type;
        bool sealed;
        Bytes body;
    };
    std::vector<Part> flight_;
    bool answered_ = false;  ///< the peer answered the last flight: the next message starts a new one
    double resendAt_ = 0, wait_ = 0, resentAt_ = 0;
    Bytes datagram_;         ///< the records that wait for flush()
};

}  // namespace webkit::rtc
