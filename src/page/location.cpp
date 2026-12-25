// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The place of the computer for pages (webkit::makeGeolocation): it asks the user first, then the platform.

#include <map>
#include <mutex>

#include "webkit/webkit.hpp"

namespace webkit {

namespace {

class LocalGeolocation final : public Geolocation, public std::enable_shared_from_this<LocalGeolocation>
{
public:
    explicit LocalGeolocation(const WebViewConfiguration& configuration)
        : platform_(configuration.platform ? *configuration.platform : platform::defaultPlatform()), ask_(configuration.askPermission)
    {
    }

    void watch(std::uint64_t id, const std::string& origin, bool precise, Changed changed) override
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            watches_[id];
        }
        platform_.runLoop().post([self = shared_from_this(), id, origin, precise, changed = std::move(changed)] {
            if (!self->ask_)
                return changed("denied", {});
            PermissionRequest request;
            request.origin = origin;
            request.location = true;
            self->ask_(request, [self, id, precise, changed](bool yes) {
                if (!yes)
                    return changed("denied", {});
                changed("allowed", {});
                std::unique_ptr<platform::Location> source = self->platform_.openLocation(precise, [changed](const GeoPosition* p) { changed(p ? "" : "unavailable", p ? *p : GeoPosition()); });
                if (!source)
                    return changed("unavailable", {});
                const std::lock_guard<std::mutex> lock(self->mutex_);
                if (const auto it = self->watches_.find(id); it != self->watches_.end())
                    it->second.swap(source);  // (else the page stopped it before)
            });
        });
    }

    void stop(std::uint64_t id) override
    {
        std::unique_ptr<platform::Location> gone;  // (it goes without the lock)
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = watches_.find(id); it != watches_.end()) {
            gone = std::move(it->second);
            watches_.erase(it);
        }
        if (gone)
            platform_.runLoop().post([gone = std::shared_ptr<platform::Location>(std::move(gone))] {});
    }

private:
    platform::Platform& platform_;
    const std::function<void(const PermissionRequest&, std::function<void(bool)>)> ask_;
    std::mutex mutex_;
    std::map<std::uint64_t, std::unique_ptr<platform::Location>> watches_;
};

}  // namespace

std::shared_ptr<Geolocation> makeGeolocation(const WebViewConfiguration& configuration)
{
    return std::make_shared<LocalGeolocation>(configuration);
}

}  // namespace webkit
