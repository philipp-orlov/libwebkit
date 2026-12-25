// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// SCTP over DTLS for data channels (RFC 9260, RFC 8831, RFC 8832): one association, streams that keep the order or not, with
// partial reliability (RFC 3758) and the reset of streams (RFC 6525).
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "rtc/bytes.hpp"

namespace webkit::rtc {

class Sctp
{
public:
    static constexpr std::size_t kMaxMessage = 256 << 10;  ///< the largest message that comes in (a=max-message-size)
    struct Channel
    {
        std::string label, protocol;
        bool ordered = true;
        std::optional<std::uint32_t> lifetime, retransmits;  ///< milliseconds; times
    };
    struct Events
    {
        std::function<void(Bytes)> send;
        std::function<void()> connected;
        std::function<void(std::uint16_t stream, const Channel&)> opened;  ///< the peer opened a channel
        std::function<void(std::uint16_t stream)> accepted;                ///< the peer has the channel of this side
        std::function<void(std::uint16_t stream, bool text, Bytes)> message;
        std::function<void(std::uint16_t stream)> closed;                  ///< the peer closed the channel
        std::function<void(std::uint16_t stream, std::size_t bytes)> sent; ///< these bytes left the queue
        std::function<void()> aborted;
    };

    explicit Sctp(Events events);
    void start(double now);
    void receive(View packet, double now);
    void tick(double now);

    /// `announced`: the peer hears of the channel (not for a channel that both sides made, `negotiated`).
    void open(std::uint16_t stream, const Channel& channel, bool announced, double now);
    void write(std::uint16_t stream, bool text, View data, double now);
    /// The channel closes when its messages are out.
    void close(std::uint16_t stream, double now);
    bool established() const { return state_ == State::Established; }

private:
    enum class State { Closed, Waiting, Echoed, Established, Ended };
    struct Part
    {
        std::uint32_t number = 0;  ///< TSN
        std::uint16_t stream = 0, order = 0;
        std::uint32_t protocol = 0;
        std::uint8_t flags = 0;
        Bytes data;
        std::uint64_t message = 0;
        double expires = 0;  ///< 0: never
        int retransmits = -1;
        int sent = 0, missing = 0;
        bool acked = false, again = false, abandoned = false;
        double sentAt = 0;
    };
    struct Stream
    {
        Channel channel;
        bool known = false;
        bool accepted = false;  ///< the peer knows the channel: its messages may go without order
        std::uint16_t nextOut = 0, nextIn = 0;
        std::map<std::uint16_t, std::pair<std::uint32_t, Bytes>> waiting;  ///< whole messages that came too early: by their order
        bool closing = false, resetSent = false, peerReset = false;
    };
    struct Piece
    {
        std::uint16_t stream, order;
        std::uint32_t protocol;
        std::uint8_t flags;
        Bytes data;
    };

    void packet(const Bytes& chunks, std::optional<std::uint32_t> tag = std::nullopt);
    static void chunk(Writer& w, std::uint8_t type, std::uint8_t flags, View body);
    void sendInit();
    void queue(std::uint16_t stream, std::uint32_t protocol, View data, double now);
    void flush(double now);
    void onPeer(Reader r);
    void onData(std::uint8_t flags, Reader r);
    void assemble();
    void deliver(std::uint16_t stream, std::uint32_t protocol, Bytes data);
    void whole(std::uint16_t stream, std::uint16_t order, bool unordered, std::uint32_t protocol, Bytes data);
    void inOrder(std::uint16_t stream);
    void acknowledge();
    void onAcknowledge(Reader r, double now);
    void abandon(double now);
    void onForward(Reader r);
    void onReconfigure(Reader r, double now);
    void resetStreams(double now);
    void forget(std::uint16_t stream);

    const Events events_;
    State state_ = State::Closed;
    std::uint32_t myTag_ = 0, peerTag_ = 0;
    Bytes echo_;  ///< the cookie of the peer
    double handshakeAt_ = 0;
    int handshakeTries_ = 0;

    // Out.
    std::uint32_t nextNumber_ = 0;
    std::uint64_t nextMessage_ = 0;
    std::deque<Part> out_;       ///< what the peer does not have yet, by number; then what is not sent yet
    std::size_t flight_ = 0, window_ = 0, threshold_ = 1 << 30, peerRoom_ = 65536;
    double timeout_ = 1000, smooth_ = 0, variance_ = 0, resendAt_ = 0;
    std::optional<std::uint32_t> recoverTo_;  ///< the fast retransmission ends with this number
    std::uint32_t forwarded_ = 0;  ///< nothing to this number goes again
    std::uint32_t acked_ = 0;      ///< the peer has all to this number, or knows that it does not come
    std::map<std::uint16_t, std::uint16_t> skipped_;  ///< the last message of each stream that does not come
    double forwardAt_ = 0;         ///< the peer must hear of `forwarded_` again

    // In.
    std::uint32_t cumulative_ = 0;  ///< all to this number came
    std::map<std::uint32_t, Piece> pieces_;       ///< that are not a whole message yet, by number (in the order of wrap)
    std::set<std::uint32_t> above_;               ///< the numbers after `cumulative_` that came
    std::size_t held_ = 0;                        ///< bytes of `pieces_`
    bool ackDue_ = false;

    std::map<std::uint16_t, Stream> streams_;
    std::uint32_t resetNumber_ = 0, peerResetNumber_ = 0;
    std::vector<std::uint16_t> resetting_;  ///< the request that waits for its answer
    double resetAt_ = 0;
};

}  // namespace webkit::rtc
