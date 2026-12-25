// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The cameras and the microphones of the platform for pages (webkit::makeMediaCapture): it asks the user first, and gives
// each origin other ids for the same devices.

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "crypt/random.hpp"
#include "hash/digests.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

namespace {

class LocalCapture final : public MediaCapture, public std::enable_shared_from_this<LocalCapture>
{
public:
    explicit LocalCapture(const WebViewConfiguration& configuration)
        : platform_(configuration.platform ? *configuration.platform : platform::defaultPlatform()), ask_(configuration.askPermission)
    {
        crypto::randomBytes(secret_, sizeof secret_);
    }

    void devices(const std::string& origin, std::function<void(std::vector<Device>)> done) override
    {
        std::thread([self = shared_from_this(), origin, done = std::move(done)] {
            std::vector<Device> all = self->list(origin);
            const std::lock_guard<std::mutex> lock(self->mutex_);
            for (const bool video : {false, true}) {
                if (self->allowed_.count({origin, video}))
                    continue;
                // (Before the user said yes: only that there is one.)
                bool first = true;
                std::erase_if(all, [&](Device& d) {
                    if (d.video != video)
                        return false;
                    d.id.clear();
                    d.name.clear();
                    return !std::exchange(first, false);
                });
            }
            done(std::move(all));
        }).detach();
    }

    void open(std::uint64_t id, const Request& request, Events events) override
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            open_[id].wants = {request.audio, request.video};
        }
        std::thread([self = shared_from_this(), id, request, events = std::move(events)]() mutable {
            const std::vector<Device> all = self->list(request.origin);
            for (const bool video : {false, true})
                if ((video ? request.video : request.audio) && std::none_of(all.begin(), all.end(), [&](const Device& d) { return d.video == video; }))
                    return self->fail(id, events, "NotFoundError");
            self->platform_.runLoop().post([self, id, request, events = std::move(events), all]() mutable {
                if (!self->ask_)
                    return self->fail(id, events, "NotAllowedError");
                const PermissionRequest ask{request.origin, request.video, request.audio};
                self->ask_(ask, [self, id, request, events = std::move(events), all](bool yes) mutable {
                    if (!yes)
                        return self->fail(id, events, "NotAllowedError");
                    std::thread([self, id, request, events = std::move(events), all]() mutable { self->start(id, request, events, all); }).detach();
                });
            });
        }).detach();
    }

    void stop(std::uint64_t id, bool video) override
    {
        std::unique_ptr<platform::Capture> gone;  // (it goes without the lock: its thread can be in a call)
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = open_.find(id); it != open_.end()) {
            gone = std::move(it->second.devices[video]);
            it->second.wants[video] = false;
            if (!it->second.wants[0] && !it->second.wants[1])
                open_.erase(it);
        }
        if (gone)
            std::thread([gone = std::move(gone)]() mutable { gone.reset(); }).detach();
    }

private:
    struct Open
    {
        std::array<bool, 2> wants{};  ///< the microphone, the camera
        std::unique_ptr<platform::Capture> devices[2];
    };

    std::string idFor(const std::string& origin, const std::string& id) const
    {
        hash::Sha256 h;
        h.update(secret_, sizeof secret_);
        h.update(origin.data(), origin.size());
        h.update("\n", 1);
        h.update(id.data(), id.size());
        std::uint8_t digest[32];
        h.finish(digest);
        std::string out;
        for (const std::uint8_t b : digest)
            for (const int half : {b >> 4, b & 15})
                out += "0123456789abcdef"[half];
        return out;
    }

    /// All devices, with the ids of the origin.
    std::vector<Device> list(const std::string& origin) const
    {
        std::vector<Device> out;
        for (const platform::CaptureDevice& d : platform_.captureDevices())
            out.push_back({d.video, idFor(origin, d.id), d.name});
        return out;
    }

    void fail(std::uint64_t id, const Events& events, const char* error)
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            open_.erase(id);
        }
        events.opened(error, {}, {});
    }

    void start(std::uint64_t id, const Request& request, const Events& events, const std::vector<Device>& all)
    {
        const std::vector<platform::CaptureDevice> real = platform_.captureDevices();
        std::unique_ptr<platform::Capture> devices[2];
        Device names[2];
        for (const bool video : {false, true}) {
            if (!(video ? request.video : request.audio))
                continue;
            const std::string& wish = video ? request.videoDevice : request.audioDevice;
            const auto of = [&](const Device& d) { return d.video == video && (wish.empty() || d.id == wish); };
            auto name = std::find_if(all.begin(), all.end(), of);
            if (name == all.end())  // (a device that is not there now: another one)
                name = std::find_if(all.begin(), all.end(), [&](const Device& d) { return d.video == video; });
            const auto device = std::find_if(real.begin(), real.end(), [&](const platform::CaptureDevice& d) { return idFor(request.origin, d.id) == name->id; });
            if (device != real.end())
                devices[video] = video ? platform_.openCamera(device->id, request.width, request.height, request.frameRate, events.video)
                                       : platform_.openMicrophone(device->id, events.sound);
            if (!devices[video])
                return fail(id, events, "NotReadableError");
            names[video] = *name;
        }
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            const auto it = open_.find(id);
            for (const bool video : {false, true}) {
                if (devices[video])
                    allowed_.insert({request.origin, video});
                if (it != open_.end() && it->second.wants[video])
                    it->second.devices[video] = std::move(devices[video]);
            }
            // (The page stopped it before it was open: the devices go now.)
            if (it == open_.end())
                return;
        }
        events.opened(std::string(), names[0], names[1]);
    }

    platform::Platform& platform_;
    const std::function<void(const PermissionRequest&, std::function<void(bool)>)> ask_;
    std::uint8_t secret_[32];
    std::mutex mutex_;
    std::map<std::uint64_t, Open> open_;
    std::set<std::pair<std::string, bool>> allowed_;  ///< the origins that can see the names of the devices; true: the cameras
};

}  // namespace

std::shared_ptr<MediaCapture> makeMediaCapture(const WebViewConfiguration& configuration)
{
    return std::make_shared<LocalCapture>(configuration);
}

}  // namespace webkit
