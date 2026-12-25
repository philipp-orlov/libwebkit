// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The transport of one RTCPeerConnection: ICE, DTLS, SRTP and SCTP over one path, with the media that go through it. It works
// on a thread of its own. The session descriptions and the states of the interface are in js/webrtc.js.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "media/stream.hpp"
#include "rtc/dtls.hpp"
#include "rtc/ice.hpp"
#include "rtc/rtp.hpp"
#include "rtc/sctp.hpp"
#include "rtc/srtp.hpp"
#include "webkit/webkit.hpp"

namespace webkit::rtc {

enum class Codec : std::uint8_t { None, H264, Opus, MuLaw };

/// What a section of the session description says, as both sides agreed.
struct MediaLine
{
    std::string mid;
    bool video = false;
    // Out.
    std::shared_ptr<media::Track> track;  ///< null: nothing goes
    Codec codec = Codec::None;
    int payload = 0;
    std::uint32_t ssrc = 0;
    int midExtension = 0;                 ///< the number that the peer has for it
    int bitrate = 0;                      ///< the most that the peer or the page wants; 0: no limit
    // In.
    std::shared_ptr<media::Feed> feed;    ///< null: nothing comes
    std::map<int, Codec> payloads;
    std::vector<std::uint32_t> remoteSsrcs;
};

/// The counters of a line, for getStats().
struct LineStats
{
    std::string mid;
    bool video = false;
    std::uint64_t packetsSent = 0, bytesSent = 0, packetsReceived = 0, bytesReceived = 0, packetsLost = 0;
    std::uint64_t framesSent = 0, framesReceived = 0;
};
struct PeerStats
{
    std::vector<LineStats> lines;
    std::optional<Ice::Selected> path;
};

class Peer
{
public:
    /// They run on the thread of the peer.
    struct Events
    {
        std::function<void(const Candidate&, const std::string& name)> candidate;  ///< `name`: in place of the address of a host
        std::function<void()> gathered;
        std::function<void(Ice::State)> ice;
        std::function<void(Dtls::State)> dtls;
        std::function<void()> dataReady;
        std::function<void(std::uint16_t, const Sctp::Channel&)> channelOpened;
        std::function<void(std::uint16_t)> channelAccepted, channelClosed;
        std::function<void(std::uint16_t, bool text, Bytes)> message;
        std::function<void(std::uint16_t, std::size_t)> sent;
        std::function<void(const std::string& mid)> unmuted;  ///< the first media of a line came
    };
    struct Server
    {
        std::string host;
        std::uint16_t port = 0;
        bool turn = false;
        std::string username, credential;
    };
    struct Credentials
    {
        std::string userFragment, password;
    };

    Peer(platform::Platform& platform, std::shared_ptr<DatagramNetwork> network, std::shared_ptr<const Certificate> certificate, Events events);
    ~Peer();

    // The main thread.
    Credentials credentials();         ///< (waits for the thread)
    Credentials restartIce();
    void gather(std::vector<Server> servers, bool relayOnly);
    /// The peer's side of the description. `client`: this side begins the DTLS handshake.
    void setRemote(Credentials credentials, Bytes fingerprint, bool client, bool controlling, bool data);
    /// `host`: an address, or a name to ask for.
    void addCandidate(Candidate candidate);
    void setLines(std::vector<MediaLine> lines);
    void openChannel(std::uint16_t stream, Sctp::Channel channel, bool announced);
    void write(std::uint16_t stream, bool text, Bytes data);
    void closeChannel(std::uint16_t stream);
    PeerStats stats();

private:
    struct Line;
    void run();
    void post(std::function<void()> task);
    template <class T>
    T ask(std::function<T()> f);
    void tick(double now);
    void datagram(const Address& from, std::string bytes, double now);
    void begin(double now);
    void transport(View data, double now);
    void control(View packet, double now);
    void media(View packet, double now);
    void sendLine(Line& line, double now);
    void sendRtp(Line& line, Packet packet);
    void report(double now);
    void sendControl(const Bytes& packet);
    Line* lineOf(const Packet& packet);

    platform::Platform& platform_;
    const std::shared_ptr<DatagramNetwork> network_;
    const std::shared_ptr<const Certificate> certificate_;
    const Events events_;
    const std::uint64_t id_;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> tasks_;
    bool stop_ = false, active_ = false;
    std::shared_ptr<Peer*> self_;  ///< what the callbacks of the network hold; null when this goes (with `selfMutex`)
    std::shared_ptr<std::mutex> selfMutex_ = std::make_shared<std::mutex>();

    // The thread of the peer.
    std::unique_ptr<Ice> ice_;
    std::unique_ptr<Dtls> dtls_;
    std::unique_ptr<Srtp> out_, in_;
    std::unique_ptr<Sctp> sctp_;
    bool open_ = false, dtlsStarted_ = false, wantsData_ = false;
    std::vector<std::function<void()>> whenOpen_;
    std::vector<std::pair<std::string, Address>> names_;
    std::vector<std::unique_ptr<Line>> lines_;
    double reportAt_ = 0;
    std::string cname_;
    std::thread thread_;  // (last: it uses the others)
};

}  // namespace webkit::rtc
