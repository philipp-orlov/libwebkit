// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Service workers and the Cache API, with a server that goes away: a page and what it loads come from the worker then.

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "http/server.hpp"
#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

// (The headless platform has no canvas.)
#if defined(_WIN32)
platform::Platform& testPlatform() { return platform::defaultPlatform(); }
constexpr const char* kPixels = ",SecurityError";
#else
platform::Platform& testPlatform() { return platform::headlessPlatform(); }
constexpr const char* kPixels = "";
#endif
platform::RunLoop& loop() { return testPlatform().runLoop(); }

bool runUntil(const std::function<bool()>& done, int milliseconds = 5000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done() && std::chrono::steady_clock::now() < end) {
        loop().addTimer(2, [] { loop().stop(); });
        loop().run();
    }
    return done();
}

struct Host final : WebViewHost, NavigationDelegate
{
    int finished = 0, failed = 0;
    std::string console;
    void consoleMessage(WebView&, int, const std::string& text) override { console += text + "\n"; }
    void didFinishNavigation(WebView&, const Navigation&) override { ++finished; }
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error&) override { ++failed; }
};

struct Tab
{
    Host host;
    WebView view;
    explicit Tab(std::shared_ptr<WebsiteDataStore> store) : view([&] {
        WebViewConfiguration c;
        c.platform = &testPlatform();
        c.websiteDataStore = std::move(store);
        return c;
    }())
    {
        view.host = &host;
        view.navigationDelegate = &host;
        view.setFrame(400, 300);
    }
    ~Tab()
    {
        if (!host.console.empty() && check::failures())
            std::printf("console: %s", host.console.c_str());
    }
    bool open(const std::string& url)
    {
        const int finished = host.finished, failed = host.failed;
        view.load(URLRequest(url));
        return runUntil([&] { return host.finished > finished || host.failed > failed; }) && host.failed == failed;
    }
    std::string run(const std::string& js)
    {
        bool done = false;
        std::string out;
        view.evaluateJavaScript(js, [&](const std::string& result, const Error* error) {
            out = error ? "error: " + error->description : result.size() > 1 && result.front() == '"' ? result.substr(1, result.size() - 2) : result;
            done = true;
        });
        runUntil([&] { return done; });
        return out;
    }
    /// The value of the expression, also of a promise, as text.
    std::string eval(const std::string& source)
    {
        run("delete globalThis.__value; (async () => { try { globalThis.__value = String(await (" + source + ")); } catch (e) { globalThis.__value = 'error: ' + e; } })(); 0");
        runUntil([&] { return run("'__value' in globalThis") == "true"; });
        return run("globalThis.__value");
    }
};

void html(http::HttpContext& c, const std::string& text)
{
    c.text(text, "text/html");
}

const char kWorker[] = R"JS(
importScripts('/lib.js');
const V = 'VERSION';
const states = [];
registration.onupdatefound = () => states.push('found');
addEventListener('install', (e) => {
    if (V === 'v2-bad') e.waitUntil(Promise.reject(new Error('no')));
    else e.waitUntil(caches.open(V).then((c) => c.addAll(['/app/', '/app/data.json', new Request('/app/pic.svg')])));
});
self.onactivate = (e) => e.waitUntil((async () => {
    for (const name of await caches.keys()) if (name !== V && name[0] === 'v') await caches.delete(name);
    if (V === 'v1') await clients.claim();
})());
addEventListener('fetch', (e) => {
    const url = new URL(e.request.url), r = e.request;
    if (r.mode === 'navigate') {
        if (url.pathname === '/app/moved') { e.respondWith(Response.redirect('/app/?moved', 302)); return; }
        e.respondWith(fetch(r).catch(async () => (await caches.match(r, { ignoreSearch: true })) ?? new Response('<title>offline</title>', { headers: { 'content-type': 'text/html' } })));
    } else if (url.pathname === '/app/made') {
        e.respondWith((async () => new Response([V, lib(), r.method, r.mode, r.destination, r.headers.get('x-ask'), await r.text(), !!e.clientId].join(),
            { status: 201, statusText: 'Made', headers: { 'x-made': 'yes' } }))());
    } else if (url.pathname === '/app/error') {
        e.respondWith(Promise.reject(new Error('boom')));
    } else if (url.pathname === '/app/script.js') {
        e.respondWith(new Response('window.fromWorker = ' + JSON.stringify(r.destination + '/' + r.mode), { headers: { 'content-type': 'text/javascript' } }));
    } else if (url.pathname === '/app/pieces') {
        const parts = ['a', 'b', 'c'];
        e.respondWith(new Response(new ReadableStream({ pull(c) { if (parts.length) c.enqueue(new TextEncoder().encode(parts.shift())); else c.close(); } })));
    } else if (url.pathname === '/app/events') {
        e.respondWith(new Response(new ReadableStream({ start(c) { c.enqueue(new TextEncoder().encode('data: one\n\n')); setTimeout(() => c.enqueue(new TextEncoder().encode('data: two\n\n')), 20); } }),
            { headers: { 'content-type': 'text/event-stream' } }));
    } else if (url.pathname === '/plain' || url.pathname === '/open') {
        e.respondWith((async () => {
            const answer = await fetch(r);
            if (r.mode === 'no-cors') await (await caches.open('other')).put(r, answer.clone());
            return answer;
        })().catch(() => caches.match(r)));
    } else if (url.pathname !== '/app/network') {
        e.respondWith(caches.match(r).then((found) => found ?? fetch(r)));
    }
});
addEventListener('message', (e) => {
    if (e.data === 'skip') { skipWaiting(); return; }
    if (e.ports.length) { e.ports[0].onmessage = (m) => e.ports[0].postMessage('port ' + m.data); return; }
    e.waitUntil((async () => {
        const all = await clients.matchAll();
        e.source.postMessage({ echo: e.data, url: new URL(e.source.url).pathname, clients: all.length, type: all[0]?.frameType, states: states.join(), scope: registration.scope,
            state: serviceWorker.state, kind: Object.prototype.toString.call(self), none: [typeof document, typeof localStorage, typeof XMLHttpRequest, typeof postMessage].join() });
    })());
});
)JS";

}  // namespace

int main()
{
    std::mutex mutex;
    std::string version = "v1";
    std::atomic<int> pages{0}, data{0}, preflights{0};
    const auto serve = [&](http::Server& server) {
        const auto page = [&](http::HttpContext& c) {
            ++pages;
            html(c, "<title>app</title><p>hello</p><script src='/app/script.js'></script><script>window.log = [];"
                   "navigator.serviceWorker?.addEventListener('controllerchange', () => log.push('controller'));"
                   "navigator.serviceWorker?.addEventListener('message', (e) => log.push(JSON.stringify(e.data)));</script>");
        };
        server.onGet("/app/", page);
        server.onGet("/app/other", page);
        server.onGet("/app/script.js", [](http::HttpContext& c) { c.text("window.fromWorker = 'network'", "text/javascript"); });
        server.onGet("/app/data.json", [&](http::HttpContext& c) { c.text("data" + std::to_string(++data)); });
        server.onGet("/app/network", [](http::HttpContext& c) { c.text("from the network"); });
        server.onGet("/app/pic.svg", [](http::HttpContext& c) {
            c.text("<svg xmlns='http://www.w3.org/2000/svg' width='30' height='20'><rect width='30' height='20' fill='#f00'/></svg>", "image/svg+xml");
        });
        server.onGet("/plain", [](http::HttpContext& c) {
            c.text("<svg xmlns='http://www.w3.org/2000/svg' width='12' height='9'/>", "image/svg+xml");
        });
        server.onGet("/open", [](http::HttpContext& c) { c.header("Access-Control-Allow-Origin", "*"), c.text("open"); });
        server.onGet("/lib.js", [](http::HttpContext& c) { c.text("const lib = () => 'lib';", "text/javascript"); });
        server.onGet("/wrong.js", [](http::HttpContext& c) { c.text("0"); });
        server.onGet("/app/throws.js", [](http::HttpContext& c) { c.text("throw new Error('bad')", "text/javascript"); });
        server.onGet("/sw.js", [&](http::HttpContext& c) {
            std::string text = kWorker;
            std::lock_guard<std::mutex> lock(mutex);
            text.replace(text.find("VERSION"), 7, version);
            c.header("Service-Worker-Allowed", "/app/");
            c.text(text, "text/javascript");
        });
        server.onGet("/app/slow.js", [](http::HttpContext& c) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            c.text("", "text/javascript");
        });
        server.onGet("/app/module.js", [](http::HttpContext& c) {
            c.text("import { word } from './part.js'; addEventListener('fetch', (e) => { if (e.request.url.endsWith('/word')) e.respondWith(new Response(word)); });", "text/javascript");
        });
        server.onGet("/app/part.js", [](http::HttpContext& c) { c.text("export const word = 'module';", "text/javascript"); });
        server.onGet("/app/m/", [](http::HttpContext& c) { html(c, "<title>m</title>"); });
    };
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config), other(config);
    serve(server), serve(other);
    std::thread serverThread([&] { server.run(); }), otherThread([&] { other.run(); });
    for (int i = 0; i < 500 && (server.boundPort() == 0 || other.boundPort() == 0); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::string base = "http://127.0.0.1:" + std::to_string(server.boundPort()), remote = "http://127.0.0.1:" + std::to_string(other.boundPort());
    {
        // The page goes before the answers of its register() and of its request come (AddressSanitizer sees a fault here).
        Tab p(WebsiteDataStore::nonPersistentDataStore());
        const auto wait = [&](int ms) { runUntil([] { return false; }, ms); };
        CHECK(p.open(base + "/app/"));
        p.run("navigator.serviceWorker.register('/app/slow.js'); 0");
        CHECK(p.open("about:blank"));
        wait(250);
        CHECK(p.open(base + "/app/"));
        CHECK_EQ(p.eval("(async () => { const r = await navigator.serviceWorker.register('/sw.js', { scope: '/app/' }); while (!navigator.serviceWorker.controller) await new Promise((f) => setTimeout(f, 5)); return 'ok'; })()"),
                 std::string("ok"));
        p.run("fetch('" + remote + "/app/network', { headers: { 'x-a': '1' } }); 0");
        CHECK(p.open("about:blank"));
        wait(100);
        CHECK_EQ(p.eval("1 + 1"), std::string("2"));
        pages = 0, data = 0, preflights = 0;
    }
    const auto store = WebsiteDataStore::nonPersistentDataStore();
    {
        Tab p(store);
        CHECK(p.open(base + "/app/"));
        // The caches, without a worker.
        CHECK_EQ(p.eval("(async () => { const c = await caches.open('mine'); await c.put('/a?x=1', new Response('\\u00e9\\0b', { headers: { 'x-h': '1', vary: 'accept-language' } }));"
                        " await c.put('/a?x=2', new Response('two')); const m = await c.match('/a?x=1'); const list = [(await m.text()).length, m.headers.get('x-h'), m.status];"
                        " list.push(await c.match('/a'), (await (await c.match('/a', { ignoreSearch: true })).text()).length, (await c.keys()).map((r) => new URL(r.url).search).join(''));"
                        " list.push(await c.match(new Request('/a?x=1', { headers: { 'accept-language': 'de' } }))); await c.put('/a?x=2', new Response('new'));"
                        " list.push(await (await caches.match('/a?x=2')).text(), (await c.matchAll()).length, await c.delete('/a?x=2'), (await c.keys()).length);"
                        " list.push(await caches.has('mine'), await caches.has('none'), await caches.delete('mine'), (await caches.keys()).length); return list.map(String).join(' '); })()"),
                 std::string("3 1 200 undefined 3 ?x=1?x=2 undefined new 2 true 1 true false true 0"));
        CHECK_EQ(p.eval("(async () => { const c = await caches.open('mine'), out = []; for (const f of [() => c.put(new Request('/', { method: 'POST' }), new Response('')),"
                        " () => c.addAll(['/missing']), () => c.put('/', new Response('', { headers: { vary: '*' } }))]) try { await f(); out.push('ok'); } catch (e) { out.push(e.name); }"
                        " await caches.delete('mine'); return out; })()"),
                 std::string("TypeError,TypeError,TypeError"));
        CHECK_EQ(p.eval("(async () => (await indexedDB.databases()).length)()"), std::string("0"));

        // What cannot be a worker.
        CHECK_EQ(p.eval("(async () => { const out = []; for (const a of [['/wrong.js', '/app/'], ['/sw.js', '/'], ['/none.js'], ['" + remote + "/sw.js'], ['/app/throws.js']])"
                        " try { await navigator.serviceWorker.register(a[0], a[1] && { scope: a[1] }); out.push('ok'); } catch (e) { out.push(e.name); }"
                        " return out.concat((await navigator.serviceWorker.getRegistrations()).length, navigator.serviceWorker.controller === null); })()"),
                 std::string("SecurityError,SecurityError,TypeError,SecurityError,TypeError,0,true"));

        // Install, activate, claim.
        CHECK_EQ(p.eval("(async () => { const r = await navigator.serviceWorker.register('/sw.js', { scope: '/app/' }); window.reg = r; const w = r.installing; const seen = [w.state];"
                        " w.onstatechange = () => seen.push(w.state); r.onupdatefound = () => seen.push('found'); const ready = await navigator.serviceWorker.ready;"
                        " while (w.state !== 'activated') await new Promise((f) => setTimeout(f, 5)); await new Promise((f) => setTimeout(f, 50));"
                        " return [seen.join(), ready === r, r.active === w, r.waiting, new URL(r.scope).pathname, log.join(), navigator.serviceWorker.controller === w, (await caches.keys()).join()].join(' '); })()"),
                 std::string("installing,found,installed,activating,activated true true  /app/ controller true v1"));
        CHECK(data == 1);
        // The answers of the worker.
        CHECK_EQ(p.eval("fetch('/app/made', { method: 'POST', body: 'text', headers: { 'x-ask': 'q' } }).then(async (r) => [await r.text(), r.status, r.statusText, r.headers.get('x-made'), new URL(r.url).pathname, r.ok].join(' '))"),
                 std::string("v1,lib,POST,cors,,q,text,true 201 Made yes /app/made true"));
        CHECK_EQ(p.eval("Promise.all(['data.json', 'network', 'pieces'].map((n) => fetch('/app/' + n).then((r) => r.text()))).then((a) => a.join())"), std::string("data1,from the network,abc"));
        CHECK_EQ(p.eval("fetch('/app/error').catch((e) => e.name)"), std::string("TypeError"));
        CHECK_EQ(p.eval("new Promise((f) => { const x = new XMLHttpRequest(); x.open('GET', '/app/made'); x.onload = () => f(x.status + x.responseText); x.send(); })"),
                 std::string("201v1,lib,GET,cors,,,,true"));
        // Another origin: a picture without CORS is opaque, and a canvas that has it gives no pixels.
        CHECK_EQ(p.eval("(async () => { const r = await fetch('" + remote + "/plain', { mode: 'no-cors' }); const out = [r.type, r.status, (await r.clone().text()).length];"
                        " try { await fetch('" + remote + "/plain'); } catch (e) { out.push(e.name); } out.push(await (await fetch('" + remote + "/open')).text());"
                        " const stored = await caches.match('" + remote + "/plain'); out.push(stored.type, stored.url === '', (await stored.text()).length);"
                        " const i = new Image(); i.src = '" + remote + "/plain'; await i.decode(); out.push(i.width);"
                        " const g = document.createElement('canvas').getContext('2d'); g.drawImage(i, 0, 0); try { g.getImageData(0, 0, 1, 1); } catch (e) { out.push(e.name); } return out; })()"),
                 std::string("opaque,0,0,TypeError,open,opaque,true,0,12") + kPixels);
#if WEBKIT_WITH_EVENT_STREAMS
        // A body without an end arrives piece by piece.
        CHECK_EQ(p.eval("new Promise((f) => { const s = new EventSource('/app/events'), got = []; s.onmessage = (e) => { got.push(e.data); if (got.length === 2) { s.close(); f(got); } }; s.onerror = () => f('error'); })"),
                 std::string("one,two"));
#endif
        // Messages, and a port.
        p.eval("log.length = 0, navigator.serviceWorker.controller.postMessage({ a: [1, new Date(0)] })");
        CHECK(runUntil([&] { return p.eval("log.length") == "1"; }));
        CHECK_EQ(p.eval("(() => { const m = JSON.parse(log[0]); return [m.echo.a[0], m.echo.a[1], m.url, m.clients, m.type, m.states, new URL(m.scope).pathname, m.state, m.kind, m.none].join(' '); })()"),
                 std::string("1 1970-01-01T00:00:00.000Z /app/ 1 top-level found /app/ activated [object ServiceWorkerGlobalScope] undefined,undefined,undefined,undefined"));
        CHECK_EQ(p.eval("new Promise((f) => { const c = new MessageChannel(); navigator.serviceWorker.controller.postMessage(0, [c.port2]); c.port1.onmessage = (e) => f(e.data); setTimeout(() => c.port1.postMessage('x'), 50); })"),
                 std::string("port x"));
        CHECK_EQ(p.eval("(async () => { const { port1, port2 } = new MessageChannel(); return [Object.keys(navigator.serviceWorker).includes('__x'), typeof __serviceWorkers].join(); })()"), std::string("false,undefined"));

        // The next page: the worker controls it from the start.
        CHECK(p.open(base + "/app/other"));
        CHECK_EQ(p.eval("[document.title, fromWorker, !!navigator.serviceWorker.controller, location.pathname].join()"), std::string("app,script/no-cors,true,/app/other"));
        // An image from the cache, in a frame that the worker controls too.
        CHECK_EQ(p.eval("(async () => { const f = document.createElement('iframe'); f.src = '/app/'; document.body.append(f); await new Promise((r) => f.onload = r);"
                        " const i = new f.contentWindow.Image(); i.src = '/app/pic.svg'; await i.decode(); return [i.width, f.contentWindow.fromWorker].join(); })()"),
                 std::string("30,script/no-cors"));

        // A new version waits for the pages of the old one; a bad one goes.
        { std::lock_guard<std::mutex> lock(mutex); version = "v2-bad"; }
        CHECK_EQ(p.eval("(async () => { const r = await navigator.serviceWorker.getRegistration(); window.reg = await r.update(); const w = r.installing; await new Promise((f) => w.onstatechange = f); return [reg === r, w.state, r.waiting, r.active.state].join(); })()"),
                 std::string("true,redundant,,activated"));
        { std::lock_guard<std::mutex> lock(mutex); version = "v2"; }
        CHECK_EQ(p.eval("(async () => { await reg.update(); const w = reg.installing; while (w.state !== 'installed') await new Promise((f) => w.onstatechange = f); await new Promise((f) => setTimeout(f, 50));"
                        " return [reg.waiting === w, reg.active !== w, await (await fetch('/app/made')).text()].join(' '); })()"),
                 std::string("true true v1,lib,GET,cors,,,,true"));
        CHECK_EQ(p.eval("(async () => { log.length = 0; const old = reg.active, w = reg.waiting; const change = new Promise((f) => navigator.serviceWorker.oncontrollerchange = f); w.postMessage('skip'); await change;"
                        " while (w.state !== 'activated') await new Promise((f) => setTimeout(f, 5));"
                        " return [old.state, reg.active === w, (await fetch('/app/made').then((r) => r.text())).slice(0, 2), (await caches.keys()).join('+')].join(); })()"),
                 std::string("redundant,true,v2,other+v2"));
        // A module worker.
        CHECK_EQ(p.eval("(async () => { const r = await navigator.serviceWorker.register('/app/module.js', { type: 'module', scope: '/app/m/' }); while (r.active?.state !== 'activated') await new Promise((f) => setTimeout(f, 5));"
                        " return (await navigator.serviceWorker.getRegistrations()).length; })()"),
                 std::string("2"));
    }
    // The network is gone. A new tab with the same store: the page, its script and its data come from the worker.
    server.stop();
    other.stop();
    serverThread.join();
    otherThread.join();
    {
        Tab p(store);
        const int before = pages;
        CHECK(p.open(base + "/app/?q=1"));
        CHECK_EQ(p.eval("[document.title, fromWorker, location.search, document.querySelector('p').textContent].join()"), std::string("app,script/no-cors,?q=1,hello"));
        CHECK(pages == before);
        CHECK_EQ(p.eval("fetch('/app/data.json').then((r) => r.text())"), std::string("data2"));
        CHECK_EQ(p.eval("fetch('/app/network').catch((e) => e.name)"), std::string("TypeError"));
        CHECK(p.open(base + "/app/unknown"));
        CHECK_EQ(p.eval("document.title"), std::string("offline"));
        CHECK(p.open(base + "/app/moved"));
        CHECK_EQ(p.eval("[document.title, location.pathname + location.search].join()"), std::string("app,/app/?moved"));
        CHECK_EQ(p.eval("(async () => { const r = await navigator.serviceWorker.register('/app/module.js', { type: 'module', scope: '/app/m/' }).catch((e) => e.name); return r; })()"), std::string("TypeError"));
        // Unregistered: this page keeps its worker, the next one has none.
        CHECK_EQ(p.eval("(async () => { const r = await navigator.serviceWorker.ready; const ok = await r.unregister(); return [ok, (await fetch('/app/made').then((r) => r.text())).slice(0, 2), await navigator.serviceWorker.getRegistration()].join(); })()"),
                 std::string("true,v2,"));
        CHECK(!p.open(base + "/app/"));
    }
    return check::finish("service_worker");
}
