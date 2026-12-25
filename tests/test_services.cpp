// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Geolocation, notifications and shared workers, with a place and a notification center that the test makes.

#include <map>

#include "http/server.hpp"

#include "check.hpp"
#include "media_devices.hpp"

using namespace test;

namespace {

#if WEBKIT_WITH_NOTIFICATIONS
struct Center final : Notifications
{
    struct Shown
    {
        Notice notice;
        std::function<void(const std::string&)> happened;
    };
    std::map<std::string, Permission> answers;
    Permission next = Permission::Granted;
    int asked = 0;
    std::map<std::uint64_t, Shown> shown;

    Permission permission(const std::string& origin) override { return answers[origin]; }
    void request(const std::string& origin, std::function<void()> done) override
    {
        ++asked;
        answers[origin] = next;
        done();
    }
    void show(std::uint64_t id, const Notice& notice, std::function<void(const std::string&)> happened) override
    {
        if (answers[notice.origin] != Permission::Granted)
            return happened("error");
        for (const auto& [other, s] : shown)
            if (!notice.tag.empty() && s.notice.tag == notice.tag && s.notice.origin == notice.origin) {
                close(other);
                break;
            }
        shown[id] = {notice, happened};
        happened("show");
    }
    void close(std::uint64_t id) override
    {
        if (const auto it = shown.find(id); it != shown.end()) {
            const auto happened = it->second.happened;
            shown.erase(it);
            happened("close");
        }
    }
    std::string text() const
    {
        std::string out;
        for (const auto& [id, s] : shown)
            out += s.notice.title + ":" + s.notice.body + ":" + s.notice.tag + ";";
        return out;
    }
};
#endif

}  // namespace

int main()
{
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config);
    server.onGet("/", [](http::HttpContext& c) { c.text("<title>t</title><p>page</p>", "text/html"); });
    server.onGet("/frame", [](http::HttpContext& c) {
        const std::string src = " src='http://localhost:" + std::string(c.query("port")) + "/asks'></iframe>";
        c.text("<script>window.log = []; onmessage = (e) => log.push(e.data)</script><iframe" + src + "<iframe allow='geolocation'" + src, "text/html");
    });
    server.onGet("/asks", [](http::HttpContext& c) {
        c.text("<script>const say = (t) => parent.postMessage(t + (typeof Notification === 'function' ? Notification.permission : 'denied'), '*');"
               "navigator.geolocation?.getCurrentPosition((p) => say('place '), (e) => say(e.code + ' '))</script>", "text/html");
    });
    server.onGet("/shared.js", [](http::HttpContext& c) {
        c.text("let count = 0; const ports = []; onconnect = (e) => { const p = e.ports[0]; ports.push(p); ++count;"
               " p.postMessage([count, name, e.source === p, e.data === '', String(self), typeof postMessage, typeof document].join());"
               " p.onmessage = (m) => { if (m.data === 'close') close(); else for (const q of ports) q.postMessage(m.data); }; };", "text/javascript");
    });
    server.onGet("/shared-frame", [](http::HttpContext& c) {
        c.text("<script>window.log = []; const w = new SharedWorker('/shared.js', 'n'); w.port.onmessage = (e) => log.push(e.data);</script>", "text/html");
    });
    server.onGet("/shared-other", [](http::HttpContext& c) {
        c.text("<script>new SharedWorker('/shared.js', 'n').port.onmessage = (e) => parent.postMessage(e.data, '*');</script>", "text/html");
    });
    server.onGet("/sw.js", [](http::HttpContext& c) {
        c.text("const tell = async (t) => { for (const c of await clients.matchAll({ includeUncontrolled: true })) c.postMessage(t); };"
               "onnotificationclick = (e) => { e.waitUntil((async () => { const n = e.notification; n.close();"
               " const w = await clients.openWindow('/opened').then(() => 'opened', (x) => x.name); const again = await clients.openWindow('/x').catch((x) => x.name);"
               " await tell(['click', n.title, n.data.a, w, again, (await registration.getNotifications()).length].join()); })()); };"
               "onnotificationclose = (e) => e.waitUntil(tell('closed ' + e.notification.title));", "text/javascript");
    });
    std::thread thread([&] { server.run(); });
    for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::string port = std::to_string(server.boundPort()), base = "http://127.0.0.1:" + port;
    Devices devices;
    WebViewConfiguration c;
    c.platform = &devices;
    c.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();

#if WEBKIT_WITH_GEOLOCATION
    {
        std::string asked;
        bool yes = false;
        c.askPermission = [&](const PermissionRequest& r, std::function<void(bool)> reply) {
            asked += r.location && !r.camera ? r.origin + " " : "? ";
            reply(yes);
        };
        const auto place = [](const std::string& options) {
            return "new Promise((f) => navigator.geolocation.getCurrentPosition((p) => f(['ok', p.coords.latitude, p.coords.longitude, p.coords.accuracy, p.coords.altitude, p.coords.heading,"
                   " p.timestamp, String(p), p.coords instanceof GeolocationCoordinates].join()), (e) => f([e.code, e.message, e.TIMEOUT, String(e)].join()), " + options + "))";
        };
        Tab tab(c);
        CHECK(tab.open(base + "/"));
        CHECK_EQ(tab.eval(place("{}")), "1,User denied Geolocation,3,[object GeolocationPositionError]");
        CHECK_EQ(asked, base + " ");
        CHECK(devices.places == 0);
        yes = true;
        CHECK_EQ(tab.eval(place("{}")), "ok,52.5,13.25,10,,90,1000,[object GeolocationPosition],true");
        CHECK(runUntil([&] { return devices.places == 0; }));
        // The last place is good enough: nobody is asked.
        asked.clear();
        CHECK_EQ(tab.eval(place("{ maximumAge: Infinity }")).substr(0, 7), "ok,52.5");
        CHECK_EQ(asked, "");
        // A watch hears of each place, until clearWatch.
        CHECK_EQ(tab.eval("new Promise((f) => { let n = 0; const id = navigator.geolocation.watchPosition((p) => { if (++n === 3) { navigator.geolocation.clearWatch(id); f([typeof id, n, p.coords.latitude].join()); } }); })"),
                 "number,3,54.5");
        CHECK(runUntil([&] { return devices.places == 0; }));
        devices.lost = true;
        CHECK_EQ(tab.eval(place("{}")).substr(0, 2), "2,");
        devices.lost = false, devices.silent = true;
        CHECK_EQ(tab.eval(place("{ timeout: 30 }")).substr(0, 9), "3,Timeout");
        CHECK_EQ(tab.eval("(() => { try { navigator.geolocation.getCurrentPosition(); } catch (e) { return e.name; } })()"), "TypeError");
        CHECK_EQ(tab.eval("(() => { try { new Geolocation(); } catch (e) { return e.name; } })()"), "TypeError");
        // The page goes: its watch goes too.
        tab.run("navigator.geolocation.watchPosition(() => {}); 0");
        CHECK(runUntil([&] { return devices.places == 1; }));
        CHECK(tab.open(base + "/?2"));
        CHECK(runUntil([&] { return devices.places == 0; }));
        devices.silent = false;
        // A frame of another origin needs `allow`. It never has notifications.
        asked.clear();
        CHECK(tab.open(base + "/frame?port=" + port));
        CHECK(runUntil([&] { return tab.run("log.length") == "2"; }));
        CHECK_EQ(tab.run("log.sort().join()"), "1 denied,place denied");
        CHECK_EQ(asked, "http://localhost:" + port + " ");
    }
#endif

#if WEBKIT_WITH_NOTIFICATIONS
    {
        Tab none(c);
        CHECK(none.open(base + "/"));
        CHECK_EQ(none.eval("Notification.permission + ' ' + await Notification.requestPermission()"), "denied denied");
        const auto center = std::make_shared<Center>();
        c.notifications = center;
        Tab tab(c);
        CHECK(tab.open(base + "/"));
        CHECK_EQ(tab.eval("[Notification.permission, (await navigator.permissions.query({ name: 'notifications' })).state].join()"), "default,prompt");
        // Without a click nobody is asked.
        CHECK_EQ(tab.eval("Notification.requestPermission()"), "default");
        CHECK_EQ(tab.eval("new Promise((f) => { new Notification('no').onerror = () => f('error'); })"), "error");
        CHECK(center->asked == 0 && center->shown.empty());
        tab.view.mouseDown(5, 5), tab.view.mouseUp(5, 5);
        CHECK_EQ(tab.eval("(async () => { let old; const p = await Notification.requestPermission((v) => { old = v; }); return [p, old, Notification.permission, (await navigator.permissions.query({ name: 'notifications' })).state].join(); })()"),
                 "granted,granted,granted,granted");
        CHECK(center->asked == 1);
        tab.run("log = []; n = new Notification('Mail', { body: 'one', tag: 't', data: { a: [1] } }); for (const t of ['show', 'click', 'close']) n['on' + t] = (e) => log.push(t + (e.target === n)); 0");
        CHECK(runUntil([&] { return tab.run("log.join()") == "showtrue"; }));
        CHECK_EQ(center->text(), "Mail:one:t;");
        CHECK_EQ(tab.eval("[n.title, n.body, n.tag, n.data.a[0], n.dir, n.icon, n.silent, String(n), n instanceof EventTarget].join()"), "Mail,one,t,1,auto,,,[object Notification],true");
        center->shown.begin()->second.happened("click");
        CHECK(runUntil([&] { return tab.run("log.join()") == "showtrue,clicktrue"; }));
        // The same tag takes its place; close().
        tab.run("m = new Notification('Mail 2', { tag: 't' }); m.addEventListener('close', () => log.push('m')); 0");
        CHECK(runUntil([&] { return tab.run("log.join()") == "showtrue,clicktrue,closetrue"; }));
        CHECK_EQ(center->text(), "Mail 2::t;");
        tab.run("m.close(); m.close(); 0");
        CHECK(runUntil([&] { return tab.run("log.length") == "4"; }));
        CHECK(center->shown.empty());
        CHECK_EQ(tab.eval("(() => { try { new Notification(); } catch (e) { return e.name; } })()"), "TypeError");
        // A worker of the page.
        CHECK_EQ(tab.eval("new Promise((f) => { const w = new Worker(URL.createObjectURL(new Blob(['const n = new Notification(\"w\"); n.onshow = () => postMessage(Notification.permission)']))); w.onmessage = (e) => f(e.data); })"), "granted");
        CHECK_EQ(center->text(), "w::;");
        center->shown.clear();
#if WEBKIT_WITH_SERVICE_WORKERS
        tab.run("log = []; navigator.serviceWorker.onmessage = (e) => log.push(e.data); 0");
        CHECK_EQ(tab.eval("(async () => { r = await navigator.serviceWorker.register('/sw.js'); await navigator.serviceWorker.ready; await r.showNotification('A', { body: 'b', tag: 'x', data: { a: 5 } });"
                          " await r.showNotification('B'); const l = await r.getNotifications(); return [l.map((n) => n.title + n.body).join('+'), (await r.getNotifications({ tag: 'x' }))[0].data.a].join(); })()"),
                 "Ab+B,5");
        CHECK_EQ(center->text(), "A:b:x;B::;");
        center->shown.begin()->second.happened("click");
        CHECK(runUntil([&] { return tab.run("log.length") == "1"; }));
        // (This view has no delegate that opens windows.)
        CHECK_EQ(tab.run("log.join()"), "click,A,5,InvalidAccessError,InvalidAccessError,1");
        CHECK_EQ(center->text(), "B::;");
        center->close(center->shown.begin()->first);
        CHECK(runUntil([&] { return tab.run("log.length") == "2"; }));
        CHECK_EQ(tab.run("log[1]"), "closed B");
        center->answers[base] = Notifications::Permission::Denied;
        CHECK_EQ(tab.eval("r.showNotification('C').catch((e) => e.name)"), "TypeError");
#endif
    }
#endif

#if WEBKIT_WITH_SHARED_WORKERS
    {
        Tab tab(c);
        CHECK(tab.open(base + "/"));
        tab.run("log = []; a = new SharedWorker('/shared.js', { name: 'n' }); a.port.onmessage = (e) => log.push(e.data); 0");
        CHECK(runUntil([&] { return tab.run("log.length") == "1"; }));
        CHECK_EQ(tab.run("log.join()"), "1,n,true,true,[object SharedWorkerGlobalScope],undefined,undefined");
        // A frame has the same worker; another name is another worker.
        tab.run("log = []; f = document.createElement('iframe'); f.src = '/shared-frame'; document.body.append(f); b = new SharedWorker('/shared.js', 'other'); b.port.onmessage = (e) => log.push(e.data); 0");
        CHECK(runUntil([&] { return tab.run("log.length + (f.contentWindow.log?.length ?? 0)") == "2"; }));
        CHECK_EQ(tab.run("[log[0].slice(0, 7), f.contentWindow.log[0].slice(0, 3)].join(' ')"), "1,other 2,n");
        tab.run("log = []; a.port.postMessage({ x: 1 }); 0");
        CHECK(runUntil([&] { return tab.run("log.length + f.contentWindow.log.length") == "3"; }));
        CHECK_EQ(tab.run("log[0].x + f.contentWindow.log[1].x"), "2");
        // The frame goes; the worker stays for the page.
        tab.run("f.remove(); log = []; a.port.postMessage('still'); 0");
        CHECK(runUntil([&] { return tab.run("log.join()") == "still"; }));
        // close(): the next SharedWorker is a new worker.
        tab.run("a.port.postMessage('close'); 0");
        bool again = false;
        CHECK(runUntil([&] {
            return again = again || tab.eval("new Promise((f) => { const s = new SharedWorker('/shared.js', 'n'); s.port.onmessage = (e) => f(e.data); setTimeout(() => f(''), 200); })").substr(0, 4) == "1,n,";
        }));
        CHECK_EQ(tab.eval("new Promise((f) => { new SharedWorker('/none.js').onerror = (e) => f(e.type); })"), "error");
        CHECK_EQ(tab.eval("(() => { try { new SharedWorker('http://localhost:1/x.js'); } catch (e) { return e.name; } })()"), "SecurityError");
        // A frame of another origin has its own worker.
        tab.run("log = []; onmessage = (e) => log.push(e.data); f = document.createElement('iframe'); f.src = 'http://localhost:" + port + "/shared-other'; document.body.append(f); 0");
        CHECK(runUntil([&] { return tab.run("log.length") == "1"; }));
        CHECK_EQ(tab.run("log[0].slice(0, 3)"), "1,n");
        CHECK(tab.open(base + "/?2"));
        CHECK_EQ(tab.eval("new Promise((f) => { const s = new SharedWorker('/shared.js', 'n'); s.port.onmessage = (e) => f(e.data.slice(0, 3)); })"), "1,n");
    }
#endif
    server.stop();
    thread.join();
    return check::finish("services");
}
