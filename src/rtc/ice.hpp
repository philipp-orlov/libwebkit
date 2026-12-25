// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// ICE (RFC 8445) for one transport of a peer connection (all media and RTCP go through it), with STUN and TURN over UDP
// (RFC 8489, RFC 8656). One UDP socket for each address family has all the paths: a path is direct, or through a relay.
#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "rtc/bytes.hpp"

namespace webkit::rtc {

struct Address
{
    std::string ip;
    std::uint16_t port = 0;
    bool operator==(const Address&) const = default;
};

/// The bytes of a numeric address (4 or 16; empty: it is none), and its text.
Bytes ipBytes(const std::string& text);
std::string ipText(View bytes);

struct Candidate
{
    std::string type;  ///< host, srflx, prflx, relay
    Address address;
    Address related;   ///< of srflx and relay
    std::uint32_t priority = 0;
    std::string foundation;
};

class Ice
{
public:
    enum class State { New, Checking, Connected, Disconnected, Failed };
    struct Server
    {
        Address address;
        bool turn = false;
        std::string username, credential;
    };
    struct Events
    {
        std::function<void(const Address& to, Bytes datagram)> send;
        std::function<void(const Candidate&)> candidate;
        std::function<void()> gathered;
        std::function<void(State)> state;
        std::function<void(View)> data;  ///< what is not STUN
    };

    explicit Ice(Events events);

    /// New credentials (a restart too): the peer must get them.
    void restart();
    const std::string& userFragment() const { return ufrag_; }
    const std::string& password() const { return password_; }
    /// `relayOnly`: no direct paths (iceTransportPolicy).
    void gather(const std::vector<Address>& hosts, const std::vector<Server>& servers, bool relayOnly, double now);
    void setControlling(bool on) { controlling_ = on; }
    void setRemote(const std::string& ufrag, const std::string& password);
    void addRemote(const Candidate& candidate);
    void receive(const Address& from, View datagram, double now);
    void tick(double now);
    /// To the peer, on the best path. False: there is none yet.
    bool send(View data);
    State state() const { return state_; }
    /// What the best path is, for the statistics.
    struct Selected
    {
        Address remote;
        bool relayed = false;
        double roundTrip = 0;
    };
    std::optional<Selected> selected() const;

private:
    struct Path
    {
        int relay = -1;
        Address remote;
        bool operator==(const Path&) const = default;
    };
    enum class PairState { Waiting, Running, Good, Failed };
    struct Pair
    {
        Path path;
        std::uint32_t remotePriority = 0;
        PairState state = PairState::Waiting;
        bool urgent = false;      ///< the peer checked it: it is the next one
        bool nominate = false;    ///< the next check nominates it
        bool nominated = false;   ///< (of the peer, before the pair is good)
        Bytes transaction;
        int tries = 0;
        double sentAt = 0, nextAt = 0, roundTrip = 0;
    };
    /// A server that tells the address of this side, or gives a relay.
    struct Gathering
    {
        Server server;
        enum { Asking, Done, Gone } state = Asking;
        Bytes transaction;
        int tries = 0;
        double nextAt = 0;
        // TURN.
        std::string realm, nonce;
        Address relayed;
        double refreshAt = 0;
        struct Permitted
        {
            double again = 0;  ///< when to ask (again)
            Bytes transaction;  ///< that has no answer yet
        };
        std::map<std::string, Permitted> permissions;  ///< by the IP address of the peer
    };

    std::uint64_t priorityOf(const Pair& pair) const;
    std::uint32_t localPriority(int relay, int type) const;
    void pairWith(const Candidate& remote);
    Pair* pairOf(const Path& path);
    void sendOn(const Path& path, Bytes datagram);
    void check(Pair& pair, double now);
    void request(const Path& path, View message, View id, double now);
    void response(View message, std::uint16_t type, View id, const Path& path, double now);
    void askServer(std::size_t index, double now);
    void serverAnswer(std::size_t index, std::uint16_t type, View message, double now);
    void permit(std::size_t index, const std::string& ip, double now);
    void inside(const Path& path, View datagram, double now);
    void choose(double now);
    void become(State state);
    void lookGathered();

    const Events events_;
    std::string ufrag_, password_, remoteUfrag_, remotePassword_;
    bool controlling_ = true;
    std::uint64_t tieBreaker_ = 0;
    State state_ = State::New;
    std::vector<Gathering> servers_;
    bool relayOnly_ = false, gathering_ = false;
    std::vector<Candidate> remotes_;
    std::vector<Pair> pairs_;
    std::optional<Path> best_;
    bool nominatedPath_ = false;
    std::vector<Address> reflexive_;
    double checkingSince_ = 0, goodSince_ = 0, heardAt_ = 0, nextCheck_ = 0;
};

}  // namespace webkit::rtc
