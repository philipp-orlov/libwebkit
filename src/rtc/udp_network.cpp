// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// UDP for peer connections (webkit::makeDatagramNetwork), and the text of addresses.

#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "crypt/random.hpp"
#include "net/io_loop.hpp"
#include "net/udp.hpp"
#include "rtc/ice.hpp"
#include "webkit/webkit.hpp"

#if defined(_WIN32)
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#endif

namespace webkit {

namespace rtc {

Bytes ipBytes(const std::string& text)
{
    Bytes out(16);
    if (inet_pton(AF_INET, text.c_str(), out.data()) == 1)
        out.resize(4);
    else if (inet_pton(AF_INET6, text.c_str(), out.data()) != 1)
        out.clear();
    return out;
}

std::string ipText(View bytes)
{
    char text[64] = {};
    if (bytes.size() == 4 || bytes.size() == 16)
        inet_ntop(bytes.size() == 4 ? AF_INET : AF_INET6, bytes.data(), text, sizeof text);
    return text;
}

}  // namespace rtc

namespace {

class UdpNetwork final : public DatagramNetwork
{
public:
    UdpNetwork() : thread_([this] { loop_.run(); }) {}
    ~UdpNetwork() override
    {
        loop_.postControl([this] { ports_.clear(); });
        loop_.stop();
        thread_.join();
    }

    void open(std::uint64_t id, Events events) override
    {
        loop_.post([this, id, events = std::move(events)] {
            Port& port = ports_[id];
            port.events = events;
            std::vector<Local> locals;
            for (const int family : {4, 6}) {
                const std::string ip = localIp(family);
                auto socket = std::make_unique<net::UdpSocket>(loop_, family, false, true);
                std::string bound;
                Local local{ip, 0, name(ip)};
                if (ip.empty() || socket->bind(family == 4 ? "0.0.0.0" : "::", 0) != 0 || !socket->localAddress(bound, local.port))
                    continue;
                socket->setReceiveBufferSize(1 << 20);
                socket->start([this, id](const unsigned char* data, std::size_t size, const std::string& address, std::uint16_t from, int) {
                    const auto it = ports_.find(id);
                    if (it == ports_.end())
                        return;
                    Port& p = it->second;
                    std::string bytes(reinterpret_cast<const char*>(data), size);
                    if (isStun(bytes) && p.peers.size() < 1000)
                        p.peers.insert({address, from});
                    p.events.received(address, from, std::move(bytes));
                });
                port.sockets[family == 6] = std::move(socket);
                locals.push_back(std::move(local));
            }
            port.events.opened(std::move(locals));
        });
    }

    void send(std::uint64_t id, const std::string& ip, std::uint16_t port, std::string datagram) override
    {
        loop_.tryPost([this, id, ip, port, datagram = std::move(datagram)] {
            const auto it = ports_.find(id);
            if (it == ports_.end() || datagram.size() > 1500 || port == 0)
                return;
            Port& p = it->second;
            if (!isStun(datagram) && !p.peers.count({ip, port}))
                return;
            if (const auto& socket = p.sockets[ip.find(':') != std::string::npos])
                socket->sendTo(datagram.data(), datagram.size(), ip, port);
        });
    }

    void close(std::uint64_t id) override
    {
        loop_.post([this, id] { ports_.erase(id); });
    }

    void resolve(const std::string& host, std::function<void(std::vector<std::string>)> done) override
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (const auto it = names_.find(host); it != names_.end())
                return done({it->second});
        }
        std::thread([host, done = std::move(done)] {
            std::vector<std::string> out;
            addrinfo hints{}, *list = nullptr;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(host.c_str(), nullptr, &hints, &list) == 0)
                for (const addrinfo* a = list; a; a = a->ai_next) {
                    char text[NI_MAXHOST] = {};
                    if ((a->ai_family == AF_INET || a->ai_family == AF_INET6) &&
                        getnameinfo(a->ai_addr, socklen_t(a->ai_addrlen), text, sizeof text, nullptr, 0, NI_NUMERICHOST) == 0)
                        out.push_back(text);
                }
            if (list)
                freeaddrinfo(list);
            done(std::move(out));
        }).detach();
    }

private:
    struct Port
    {
        Events events;
        std::unique_ptr<net::UdpSocket> sockets[2];
        std::set<std::pair<std::string, std::uint16_t>> peers;  ///< that sent STUN: they take part
    };

    static bool isStun(const std::string& d) { return d.size() >= 20 && std::uint8_t(d[0]) < 4 && d.compare(4, 4, "\x21\x12\xA4\x42") == 0; }

    /// The address that this computer has on the way to the network. (To connect a UDP socket sends nothing.)
    std::string localIp(int family)
    {
        net::UdpSocket probe(loop_, family);
        std::string ip;
        std::uint16_t port = 0;
        if (probe.connect(family == 4 ? "8.8.8.8" : "2001:4860:4860::8888", 53) == 0 && probe.localAddress(ip, port) && ip != "0.0.0.0" && ip != "::")
            return ip;
        return family == 4 ? "127.0.0.1" : std::string();
    }

    std::string name(const std::string& ip)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [name, known] : names_)
            if (known == ip)
                return name;
        std::uint8_t b[16];
        crypto::randomBytes(b, sizeof b);
        b[6] = std::uint8_t((b[6] & 15) | 0x40), b[8] = std::uint8_t((b[8] & 0x3f) | 0x80);
        std::string out;
        for (int i = 0; i < 16; ++i) {
            if (i == 4 || i == 6 || i == 8 || i == 10)
                out += '-';
            out += "0123456789abcdef"[b[i] >> 4];
            out += "0123456789abcdef"[b[i] & 15];
        }
        out += ".local";
        names_[out] = ip;
        return out;
    }

    net::IoLoop loop_;
    std::map<std::uint64_t, Port> ports_;  ///< (the thread of the loop)
    std::mutex mutex_;
    std::map<std::string, std::string> names_;
    std::thread thread_;
};

}  // namespace

std::shared_ptr<DatagramNetwork> makeDatagramNetwork() { return std::make_shared<UdpNetwork>(); }

}  // namespace webkit
