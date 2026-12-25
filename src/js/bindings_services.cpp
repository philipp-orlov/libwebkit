// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The natives of geolocation.js (WEBKIT_WITH_GEOLOCATION) and notifications.js (WEBKIT_WITH_NOTIFICATIONS): what the
// program or the system does for a page after the user said yes.

#include <cmath>

#include "js/bindings_internal.hpp"
#include "webkit/webkit.hpp"

namespace webkit {

#if WEBKIT_WITH_GEOLOCATION
extern const char kGeolocationScript[];
extern const std::size_t kGeolocationScriptSize;
#endif
#if WEBKIT_WITH_NOTIFICATIONS
extern const char kNotificationsScript[];
extern const std::size_t kNotificationsScriptSize;
#endif

std::uint64_t Bindings::Impl::newServiceCall(const Value& function)
{
    static std::uint64_t last = 0;  // (one count for all pages: the program has the calls of all of them)
    serviceCalls[++last] = function;
    return last;
}

std::function<void(std::function<std::vector<script::Value>()>, bool)> Bindings::Impl::serviceCaller(std::uint64_t id)
{
    return [this, live = alive, &loop = host.platform().runLoop(), id](std::function<std::vector<Value>()> values, bool end) {
        loop.post([this, live, id, values = std::move(values), end] {
            if (!*live)
                return;
            const auto it = serviceCalls.find(id);
            if (it == serviceCalls.end())
                return;
            const Value function = it->second;
            if (end)
                serviceCalls.erase(it);
            const Here here(*this);
            enter();
            guarded([&] { function.call(values()); });
            leave();
            if (scriptDepth == 0)
                microtaskCheckpoint();
        });
    };
}

#if WEBKIT_WITH_GEOLOCATION
void Bindings::Impl::installGeolocation()
{
    Value native = ctx.object();
    method(native, "allowed", [this](CallInfo&) { return Value(host.geolocation() != nullptr); });
    // watch(precise, tell) → id: tell('allowed'), tell('', latitude ...), tell('denied'), tell('unavailable')
    method(native, "watch", [this](CallInfo& c) {
        const std::shared_ptr<Geolocation> geolocation = host.geolocation();
        const std::uint64_t id = newServiceCall(c.arg(1));
        const auto call = serviceCaller(id);
        if (!geolocation) {
            call([this] { return std::vector<Value>{str("denied")}; }, true);
            return Value(double(id));
        }
        watches[id] = geolocation;
        geolocation->watch(id, originUrl().origin(), c.arg(0).toBool(), [this, call](const std::string& error, const GeoPosition& p) {
            call([this, error, p] {
                std::vector<Value> out{str(error)};
                if (error.empty())
                    for (const double v : {p.latitude, p.longitude, p.accuracy, p.altitude, p.altitudeAccuracy, p.heading, p.speed, p.time})
                        out.push_back(Value(v));
                return out;
            }, false);
        });
        return Value(double(id));
    }, 2);
    method(native, "stop", [this](CallInfo& c) {
        const std::uint64_t id = std::uint64_t(c.arg(0).toDouble());
        serviceCalls.erase(id);
        if (const auto it = watches.find(id); it != watches.end()) {
            it->second->stop(id);
            watches.erase(it);
        }
        return Value::undefined();
    }, 1);
    global.defineProperty("__geolocation", native, script::PropertyFlags::Configurable);
    static EmbeddedScript code;
    runEmbedded(code, std::string_view(kGeolocationScript, kGeolocationScriptSize), "webkit:geolocation");
}

void Bindings::Impl::stopWatches()
{
    for (const auto& [id, geolocation] : watches)
        geolocation->stop(id);
    watches.clear();
}
#endif

#if WEBKIT_WITH_NOTIFICATIONS
void Bindings::Impl::installNotifications()
{
    Value native = ctx.object();
    method(native, "permission", [this](CallInfo&) {
        const std::shared_ptr<Notifications> n = host.notifications();
        const auto p = n ? n->permission(originUrl().origin()) : Notifications::Permission::Denied;
        return str(p == Notifications::Permission::Granted ? "granted" : p == Notifications::Permission::Denied ? "denied" : "default");
    });
    // (A page asks only after a click or a key: no question at each visit.)
    method(native, "request", [this](CallInfo& c) {
        const std::shared_ptr<Notifications> n = host.notifications();
        const auto call = serviceCaller(newServiceCall(c.arg(0)));
        const auto done = [call] { call([] { return std::vector<Value>(); }, true); };
        if (n && host.userGesture() && n->permission(originUrl().origin()) == Notifications::Permission::Default)
            n->request(originUrl().origin(), done);
        else
            done();
        return Value::undefined();
    }, 1);
    // show(title, body, tag, tell) → id: tell('show'), tell('click'), tell('close') or tell('error')
    method(native, "show", [this](CallInfo& c) {
        const std::shared_ptr<Notifications> n = host.notifications();
        const std::uint64_t id = newServiceCall(c.arg(3));
        const auto call = serviceCaller(id);
        const auto tell = [this, call](const std::string& what) {
            call([this, what] { return std::vector<Value>{str(what)}; }, what == "close" || what == "error");
        };
        if (n)
            n->show(id, Notifications::Notice{originUrl().origin(), c.arg(0).toString(), c.arg(1).toString(), c.arg(2).toString()}, tell);
        else
            tell("error");
        return Value(double(id));
    }, 4);
    method(native, "close", [this](CallInfo& c) {
        if (const std::shared_ptr<Notifications> n = host.notifications())
            n->close(std::uint64_t(c.arg(0).toDouble()));
        return Value::undefined();
    }, 1);
    global.defineProperty("__notifications", native, script::PropertyFlags::Configurable);
    static EmbeddedScript code;
    runEmbedded(code, std::string_view(kNotificationsScript, kNotificationsScriptSize), "webkit:notifications");
}
#endif

}  // namespace webkit
