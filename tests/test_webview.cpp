// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebView against a local server on the headless platform: loads, scripts, subresources, forms, input, history,
// the delegates, cookies and the data store.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#include <http/base64.hpp>
#include <http/server.hpp>

#include "net/cookies.hpp"
#include "net/hsts.hpp"
#include "page/csp.hpp"
#include "page/download.hpp"
#include "page/page.hpp"
#include "paint/painter.hpp"
#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

platform::RunLoop& loop() { return platform::headlessPlatform().runLoop(); }

/// Run the loop until `done` or a time limit.
bool runUntil(const std::function<bool()>& done, int milliseconds = 5000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done() && std::chrono::steady_clock::now() < end) {
        loop().addTimer(5, [] { loop().stop(); });
        loop().run();
    }
    return done();
}

struct Delegate final : NavigationDelegate, UIDelegate
{
    std::vector<std::string> events;
    int finished = 0;
    std::string alerts;
    std::string lastError;  ///< the description of the last failed navigation
    bool blockEvil = true;

    void decidePolicyForNavigationAction(WebView&, const NavigationAction& action,
                                         std::function<void(NavigationActionPolicy)> decision) override
    {
        const bool evil = blockEvil && action.request.url.find("/evil") != std::string::npos;
        decision(evil ? NavigationActionPolicy::Cancel : NavigationActionPolicy::Allow);
    }
    void didStartProvisionalNavigation(WebView&, const Navigation&) override { events.push_back("start"); }
    void didCommitNavigation(WebView&, const Navigation&) override { events.push_back("commit"); }
    void didFinishNavigation(WebView&, const Navigation&) override
    {
        events.push_back("finish");
        ++finished;
    }
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& e) override
    {
        events.push_back("fail " + std::to_string(e.code));
        lastError = e.description;
        ++finished;
    }
    void runJavaScriptAlertPanel(WebView&, const std::string& message, std::function<void()> done) override
    {
        alerts += message + ";";
        done();
    }
};

struct Messages final : ScriptMessageHandler
{
    std::vector<std::string> bodies;
    void didReceiveScriptMessage(UserContentController&, const ScriptMessage& m) override { bodies.push_back(m.body); }
};

// What the requests for /meta had as fetch metadata (the server writes it on its own thread).
std::mutex& metaMutex()
{
    static std::mutex m;
    return m;
}
std::string& metaLog()
{
    static std::string log;
    return log;
}
std::string metaSeen()
{
    std::lock_guard<std::mutex> lock(metaMutex());
    return metaLog();
}

std::string eval(WebView& view, const std::string& source)
{
    std::string out;
    bool done = false;
    view.evaluateJavaScript(source, [&](const std::string& result, const Error* error) {
        out = error ? "error: " + error->description : result;
        done = true;
    });
    runUntil([&] { return done; });
    return out;
}

/// Load and wait for the next didFinish (or failure).
void loadAndWait(WebView& view, Delegate& d, const std::function<void()>& start)
{
    const int before = d.finished;
    start();
    runUntil([&] { return d.finished > before; });
}

}  // namespace

int main()
{
    Page::verifyPaintOnly = true;
    Page::verifyRestyle = true;
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config);
    server.onGet("/", [](http::HttpContext& c) {
        c.text("<!doctype html><title>Home</title><link rel=stylesheet href=/style.css>"
               "<script src=/app.js></script><script defer src=/late.js></script>"
               "<p id=p>text</p><a id=link href=/second>next</a>"
               "<form id=f method=post action=/submit><input name=q value='a b'><input type=checkbox name=c checked>"
               "<button id=go>Go</button></form>",
               "text/html; charset=utf-8");
    });
    server.onGet("/style.css", [](http::HttpContext& c) { c.text("#p { color: rgb(1, 2, 3); width: 120px }", "text/css"); });
    server.onGet("/late.css", [](http::HttpContext& c) { c.text("#p { background-color: rgb(4, 5, 6) }", "text/css"); });
    server.onGet("/both.css", [](http::HttpContext& c) { c.text("#p { border-top: 3px solid }", "text/css"); });
    std::atomic<int> mediaLoads{0};
    server.onGet("/media.css", [&mediaLoads](http::HttpContext& c) {
        ++mediaLoads;
        c.text("#ml { width: 33px }", "text/css");
    });
    server.onGet("/worker.js", [](http::HttpContext& c) {
        c.text("importScripts('/import.js');"
               " onmessage = (e) => postMessage(e.data === 'what' ? [typeof document, typeof window, self instanceof WorkerGlobalScope, name,"
               " location.pathname, imported, String(self)].join() : e.data);"
               " addEventListener('message', (e) => { if (e.data === 'close') { close(); } });",
               "text/javascript");
    });
    server.onGet("/import.js", [](http::HttpContext& c) { c.text("var imported = 42;", "text/javascript"); });
    server.onGet("/fetcher.js", [](http::HttpContext& c) {
        c.text("fetch('/import.js').then((r) => r.text()).then((t) => { const x = new XMLHttpRequest(); x.open('GET', 'import.js');"
               " x.onload = () => postMessage(t + '|' + x.responseText); x.send(); });",
               "text/javascript");
    });
    server.onGet("/bad.js", [](http::HttpContext& c) { c.text("throw new Error('boom');", "text/javascript"); });
    server.onGet("/mod.js", [](http::HttpContext& c) { c.text("import { v } from './dep.js'; postMessage(v);", "text/javascript"); });
    server.onGet("/dep.js", [](http::HttpContext& c) { c.text("export const v = 'module';", "text/javascript"); });
    server.onGet("/app.js", [](http::HttpContext& c) {
        c.text("window.order = ['app']; document.cookie = 'js=1; path=/';"
               "document.addEventListener('DOMContentLoaded', () => order.push('ready'));"
               "addEventListener('load', () => { order.push('load'); webkit.messageHandlers.native.postMessage({loaded: true}); });",
               "text/javascript");
    });
    // Scripts that another thread parses, between small ones.
    server.onGet("/large", [](http::HttpContext& c) {
        c.text("<script>var order = []; addEventListener('load', () => order.push('load'));</script>"
               "<script src=/large.js?which=blocking></script><script>order.push('inline ' + tail())</script>"
               "<script defer src=/large.js?which=deferred></script><script defer src=/large.js?which=bad></script><script defer src=/late.js></script>", "text/html");
    });
    server.onGet("/large.js", [](http::HttpContext& c) {
        const std::string which(c.query("which"));
        std::string text = "order.push('" + which + "');\n";
        while (text.size() < 300000)
            text += "function f" + std::to_string(text.size()) + "() { return 'some text of a function'; }\n";
        c.text(text + (which == "bad" ? "let = ;" : "function tail() { return 7; }"), "text/javascript");
    });
    server.onGet("/late.js", [](http::HttpContext& c) { c.text("order.push('defer')", "text/javascript"); });
    server.onGet("/second", [](http::HttpContext& c) {
        c.text("<title>Second</title><p id=cookie></p><script>"
               "document.getElementById('cookie').textContent = document.cookie;</script>",
               "text/html");
    });
    server.onPost("/submit", [](http::HttpContext& c) {
        c.text("<title>Posted</title><pre id=body>" + std::string(c.request().body.view()) + "</pre>", "text/html");
    });
    server.onGet("/meta", [](http::HttpContext& c) {
        const auto& h = c.request().headers;
        {
            std::lock_guard<std::mutex> lock(metaMutex());
            metaLog() += std::string(h.get("sec-fetch-dest")) + " " + std::string(h.get("sec-fetch-mode")) + " " + std::string(h.get("sec-fetch-site")) + "\n";
        }
        c.text("<title>" + std::string(h.get("sec-fetch-dest")) + " " + std::string(h.get("sec-fetch-mode")) + " " + std::string(h.get("sec-fetch-site")) + "</title>",
               "text/html");
    });
    server.onGet("/redirect", [](http::HttpContext& c) { c.status(302).header("Location", "/second").text(""); });
    server.onGet("/set", [](http::HttpContext& c) {
        http::CookieOptions o;
        o.name = "server";
        o.value = "yes";
        o.maxAgeSeconds = 3600;
        o.httpOnly = false;
        c.setCookie(o).text("<title>set</title>", "text/html");
    });
    server.onGet("/download", [](http::HttpContext& c) { c.text("PK\x03\x04", "application/zip"); });
    // Downloads: a file of 3 MiB, a file that never ends (the test cancels it), a page with a link that downloads.
    static const std::string bigFile = [] {
        std::string s(3 << 20, '\0');
        for (std::size_t i = 0; i < s.size(); ++i)
            s[i] = char('a' + i % 26);
        return s;
    }();
    server.onGet("/file.bin", [](http::HttpContext& c) {
        c.header("Content-Disposition", "attachment; filename=\"file.bin\"").bytes(bigFile.data(), bigFile.size(), "application/octet-stream");
    });
    static std::shared_ptr<http::StreamingConnection> endless;
    server.onStream("/endless", [](http::HttpContext& c, std::shared_ptr<http::StreamingConnection> connection) {
        c.response().setHeader("Content-Type", "application/octet-stream");
        endless = connection;  // (kept open: the body never ends)
        connection->post([connection] { connection->write("abc", 3); });
    });
    server.onGet("/dl-link", [](http::HttpContext& c) {
        c.text("<title>Link</title><a id=a href=/second download=saved.html>save</a>", "text/html");
    });
    server.onGet("/modules", [](http::HttpContext& c) {
        c.text("<title>Modules</title><script type=importmap>{\"imports\": {\"lib\": \"/m/lib.js\", \"pkg/\": \"/m/pkg/\"},"
               " \"scopes\": {\"/m/pkg/\": {\"lib\": \"/m/lib2.js\"}}}</script>"
               "<script type=module>import { name } from 'lib'; import { inner } from 'pkg/a.js';"
               " window.result = name + ',' + inner;"
               " import('pkg/a.js').then(m => window.dynamic = m.inner);"
               " import('missing').catch(e => window.bare = e.constructor.name);</script>",
               "text/html");
    });
    server.onGet("/shared", [](http::HttpContext& c) {
        c.text("<title>Shared</title>"
               "<script type=module>import('/m/x.js').then(m => window.c = m.v, e => window.c = String(e));</script>"
               "<script type=module>import { v } from '/m/shared.js'; window.a = window.b = v;</script>"
               "<script>import('/m/dep.js').then(m => window.inline = m.d, e => window.inline = String(e));</script>"
               "<script src=/m/classic.js></script>",
               "text/html");
    });
    server.onGet("/m/classic.js", [](http::HttpContext& c) {
        // A classic script imports by its own URL.
        c.text("import('./dep.js').then(m => window.external = m.d, e => window.external = String(e));", "text/javascript");
    });
    server.onGet("/m/shared.js", [](http::HttpContext& c) {
        c.text("import { d } from '/m/dep.js'; export const v = 'shared+' + d;", "text/javascript");
    });
    server.onGet("/m/dep.js", [](http::HttpContext& c) { c.text("export const d = 'dep';", "text/javascript"); });
    server.onGet("/m/x.js", [](http::HttpContext& c) { c.text("export { v } from '/m/shared.js';", "text/javascript"); });
    server.onGet("/m/lib.js", [](http::HttpContext& c) { c.text("export const name = 'lib';", "text/javascript"); });
    server.onGet("/m/lib2.js", [](http::HttpContext& c) { c.text("export const name = 'lib2';", "text/javascript"); });
    server.onGet("/m/pkg/a.js", [](http::HttpContext& c) {
        c.text("import { name } from 'lib'; export const inner = 'a+' + name;", "text/javascript");
    });
    server.onGet("/framed", [](http::HttpContext& c) {
        c.text("<body style='margin:0'><iframe id=f src='/inner' style='border:0;width:200px;height:100px'></iframe>"
               "<script>window.loads = 0; window.order = []; f.onload = () => { loads++; order.push('frame'); };"
               " addEventListener('load', () => order.push('window'));</script>",
               "text/html");
    });
    server.onGet("/talk", [](http::HttpContext& c) {
        // A frame that answers its parent: what it got, its origin, and what it knows of its parent and top.
        c.text("<script>addEventListener('message', (e) => e.source.postMessage({ got: e.data, from: e.origin,"
               " same: e.source === parent && parent === top && top !== window, n: e.data.n + 1 }, '*'));"
               "parent.postMessage('ready', '*');</script>",
               "text/html");
    });
    server.onGet("/inner", [](http::HttpContext& c) {
        c.text("<body style='margin:0'><p style='margin:0;height:50px' onclick='this.textContent = \"clicked \" + innerWidth'>"
               "inner text</p>",
               "text/html");
    });
    // A WebSocket that echoes what it gets, on the subprotocol "chat"; "close-me" closes it with 4001.
    std::vector<std::shared_ptr<http::WebSocketConnection>> sockets;  // (on the server's thread)
    http::WebSocketRouteOptions chat;
    chat.subprotocols = {"chat"};
    server.onWebSocket("/ws", [&sockets](std::shared_ptr<http::WebSocketConnection> c) {
        http::WebSocketConnection* raw = c.get();
        c->onMessage([raw](std::string_view data, bool binary) {
            if (data == "close-me")
                raw->close(4001, "bye");
            else
                raw->send(data, binary);
        });
        sockets.push_back(std::move(c));
    }, chat);
    // What a request had: its cookies, its destination and its referrer.
    server.onGet("/res", [](http::HttpContext& c) {
        const auto& h = c.request().headers;
        c.text("res " + std::string(h.get("cookie")) + "|" + std::string(h.get("sec-fetch-dest")) + "|" + std::string(h.get("referer")));
    });
    // The Referer of each request to /ref-log, by its query. /ref-redirect goes there on the other origin.
    static std::mutex refMutex;
    static std::map<std::string, std::string> refLog;
    server.onGet("/ref-log", [](http::HttpContext& c) {
        std::lock_guard<std::mutex> lock(refMutex);
        refLog[std::string(c.request().queryString)] = std::string(c.request().headers.get("referer"));
        c.text("ok");
    });
    // The names of the request headers in the order they came, and the User-Agent.
    server.onGet("/header-names", [](http::HttpContext& c) {
        std::string names;
        for (const auto& h : c.request().headers.items())
            names += (names.empty() ? "" : ",") + std::string(h.first);
        c.text(names + "|" + std::string(c.request().headers.get("User-Agent")), "text/plain");
    });
    server.onPost("/header-names", [](http::HttpContext& c) {
        std::string names;
        for (const auto& h : c.request().headers.items())
            names += (names.empty() ? "" : ",") + std::string(h.first);
        c.text(names, "text/plain");
    });
    // A page with the Content-Security-Policy of its query "p" and the body of its query "b" (both percent-encoded).
    server.onGet("/csp", [](http::HttpContext& c) {
        const std::string policy = webkit::percentDecode(c.query("p"));
        if (!policy.empty())
            c.header("Content-Security-Policy", policy);
        c.text("<!DOCTYPE html><html><head></head><body>" + webkit::percentDecode(c.query("b")) + "</body></html>", "text/html");
    });
    // A script that uses eval, and tells what it got.
    server.onGet("/csp-eval.js", [](http::HttpContext& c) {
        c.text("try { window.evalResult = String(eval('40 + 2')) } catch (e) { window.evalResult = e.name }"
               "try { window.functionResult = String(new Function('return 7')()) } catch (e) { window.functionResult = e.name }",
               "text/javascript");
    });
    // Documents that say who can have them in a frame; each tells its parent when it loaded. And a script and a style
    // sheet with a type that is not theirs: with "?nosniff", the response says that the type is final.
    {
        auto framed = [&server](const char* path, std::vector<std::pair<std::string, std::string>> headers) {
            server.onGet(path, [headers](http::HttpContext& c) {
                for (const auto& h : headers)
                    c.header(h.first, h.second);
                c.text("<p>framed</p><script>parent.postMessage(location.href, '*')</script>", "text/html");
            });
        };
        framed("/xfo-deny", {{"X-Frame-Options", "DENY"}});
        framed("/xfo-same", {{"X-Frame-Options", "sameorigin"}});
        framed("/fa-none", {{"Content-Security-Policy", "default-src *; frame-ancestors 'none'"}});
        framed("/fa-self", {{"Content-Security-Policy", "frame-ancestors 'self'"}});
        framed("/fa-host", {{"Content-Security-Policy", "frame-ancestors http://127.0.0.1:*"}});
        framed("/fa-wins", {{"X-Frame-Options", "DENY"}, {"Content-Security-Policy", "frame-ancestors *"}});
        server.onGet("/sniff.js", [](http::HttpContext& c) {
            if (c.request().queryString.find("nosniff") != std::string_view::npos)
                c.header("X-Content-Type-Options", "nosniff");
            c.text("window.sniffed = (window.sniffed || '') + '" + std::string(c.request().queryString) + ";';",
                   c.request().queryString.find("typed") != std::string_view::npos ? "text/javascript" : "text/plain");
        });
        server.onGet("/sniff.css", [](http::HttpContext& c) {
            const std::string query(c.request().queryString);
            if (query.find("nosniff") != std::string::npos)
                c.header("X-Content-Type-Options", "nosniff");
            c.text("#" + query + " { color: rgb(1, 2, 3) }", query.find("typed") != std::string::npos ? "text/css" : "text/plain");
        });
    }
    // CORS. Each request to a /cors- path is in the log by its query: the method and some of its headers.
    //   /cors-open     everybody can read it; it shows the header X-Shown and not X-Secret
    //   /cors-closed   no CORS header
    //   /cors-cred     the origin of the request can read it, with credentials
    //   /cors-pre      a preflight allows PUT and the header X-Custom
    //   /cors-nopre    a preflight allows nothing
    server.onRequest([](http::HttpContext& c, std::function<void()> done) {
        const http::HttpRequest& rq = c.request();
        const std::string path(rq.path);
        const auto& h = rq.headers;
        {
            std::lock_guard<std::mutex> lock(refMutex);
            refLog[std::string(rq.queryString)] = std::string(http::methodName(rq.method)) + " origin=" + std::string(h.get("origin")) +
                                                  " cookie=" + std::string(h.get("cookie")) + " referer=" + std::string(h.get("referer")) +
                                                  " custom=" + std::string(h.get("x-custom")) + " agent=" +
                                                  (h.get("user-agent") == "evil" ? "evil" : "ok") + " site=" + std::string(h.get("sec-fetch-site")) +
                                                  " ask=" + std::string(h.get("access-control-request-method")) + "/" +
                                                  std::string(h.get("access-control-request-headers"));
        }
        const std::string origin(h.get("origin"));
        if (path == "/cors-open") {
            c.header("Access-Control-Allow-Origin", "*").header("Access-Control-Expose-Headers", "X-Shown");
            c.header("X-Shown", "yes").header("X-Secret", "no").text("open");
        } else if (path == "/cors-closed") {
            c.text("closed");
        } else if (path == "/cors-cred") {
            c.header("Access-Control-Allow-Origin", origin).header("Access-Control-Allow-Credentials", "true").text("cred");
        } else if (path == "/cors-pre") {
            c.header("Access-Control-Allow-Origin", origin);
            if (rq.method == http::HttpMethod::Options)
                c.header("Access-Control-Allow-Methods", "PUT").header("Access-Control-Allow-Headers", "X-Custom").status(204).text("");
            else
                c.text("pre " + std::string(http::methodName(rq.method)));
        } else if (path == "/cors-nopre") {
            c.header("Access-Control-Allow-Origin", origin).text("nopre");
        } else {
            c.status(404).text("Not Found");
        }
        done();
    });
    // A page that sets the cookie tp to its query, with a picture whose request the log keeps with its Cookie header.
    server.onGet("/tp-frame", [](http::HttpContext& c) {
        const std::string value(c.request().queryString);
        c.header("Set-Cookie", "tp=" + value).text("<img src=\"/cookie-log?log-" + value + "\">", "text/html");
    });
    server.onGet("/cookie-log", [](http::HttpContext& c) {
        std::lock_guard<std::mutex> lock(refMutex);
        refLog[std::string(c.request().queryString)] = std::string(c.request().headers.get("cookie"));
        c.text("ok");
    });
    // A script that says that it ran; the log has its request.
    server.onGet("/mixed.js", [](http::HttpContext& c) {
        std::lock_guard<std::mutex> lock(refMutex);
        refLog[std::string(c.request().queryString)] = "requested";
        c.text("window.mixedRan = (window.mixedRan || 0) + 1;", "text/javascript");
    });
    server.onGet("/ref-redirect", [&server](http::HttpContext& c) {
        c.status(302).header("Location", "http://localhost:" + std::to_string(server.boundPort()) + "/ref-log?redirect").text("");
    });
    server.onGet("/ref-policy", [](http::HttpContext& c) { c.header("Referrer-Policy", "no-referrer").text("<p>policy</p>", "text/html"); });
    // What tracking parameters do: a redirect to an address with one, and the query that a request arrived with.
    server.onGet("/track-redirect", [](http::HttpContext& c) { c.status(302).header("Location", "/track?a=1&gclid=5&b=2").text(""); });
    server.onGet("/track", [](http::HttpContext& c) { c.text("query " + std::string(c.request().queryString), "text/html"); });
    // DNS over HTTPS (P7.8): a resolver that knows doh.test (127.0.0.1, for A); other names: NXDOMAIN. It counts the
    // queries.
    static std::atomic<int> dohQueries{0};
    server.onGet("/dns-query", [](http::HttpContext& c) {
        ++dohQueries;
        std::string encoded(c.query("dns"));
        std::replace(encoded.begin(), encoded.end(), '-', '+');
        std::replace(encoded.begin(), encoded.end(), '_', '/');
        std::string r = http::base64Decode(encoded);
        if (r.size() < 17 || c.request().headers.get("accept") != "application/dns-message") {
            c.status(400).text("");
            return;
        }
        const bool known = r.compare(12, 10, std::string("\x03" "doh\x04" "test", 9) + std::string(1, '\0')) == 0;
        const bool a = r[r.size() - 4] == 0 && r[r.size() - 3] == 1;  // (QTYPE A)
        r[2] = char(0x81);
        r[3] = char(known ? 0x80 : 0x83);
        r[6] = 0;
        r[7] = char(known && a ? 1 : 0);
        if (known && a)
            r += std::string("\xC0\x0C\x00\x01\x00\x01\x00\x00\x00\x3C\x00\x04\x7F\x00\x00\x01", 16);
        c.text(r, "application/dns-message");
    });
    server.onGet("/unstyled", [](http::HttpContext& c) {
        c.text("<!doctype html><link rel=stylesheet href=/slow.css><link rel=stylesheet media=print href=/print.css><p>text</p>",
               "text/html");
    });
    server.onGet("/slow.css", [](http::HttpContext& c) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        c.text("p{color:rgb(1,2,3)}", "text/css");
    });
    server.onGet("/print.css", [](http::HttpContext& c) {
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));
        c.text("p{color:rgb(4,5,6)}", "text/css");
    });
    std::thread serverThread([&] { server.run(); });
    for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::string base = "http://127.0.0.1:" + std::to_string(server.boundPort());
    // A server with https only and a self-signed certificate (for localhost and 127.0.0.1; a key for tests only).
    http::ServerConfig tlsConfig;
    tlsConfig.host = "127.0.0.1";
    tlsConfig.ioThreads = 1;
    tlsConfig.httpEnabled = false;
    tlsConfig.tls = http::TlsConfig{};
    tlsConfig.tls->port = 0;
    tlsConfig.tls->certificatePem =
        "-----BEGIN CERTIFICATE-----\n"
        "MIIBmzCCAUGgAwIBAgIUfSg0+ngwDjkOSR5P2y70jpubqMowCgYIKoZIzj0EAwIw\n"
        "FDESMBAGA1UEAwwJbG9jYWxob3N0MCAXDTI2MTIxOTA4MDAyMFoYDzIxMjYxMTI1\n"
        "MDgwMDIwWjAUMRIwEAYDVQQDDAlsb2NhbGhvc3QwWTATBgcqhkjOPQIBBggqhkjO\n"
        "PQMBBwNCAASIFDUPGSzVzqFDuQ9L61Ew24L6dpnQM+nd/cpiAzvKSyHcyZbYeZD0\n"
        "0VoK+ON20/maEDbBmZerfWfDm5rGrWO4o28wbTAdBgNVHQ4EFgQU4+L0VYhA7ZPY\n"
        "YvM6NTflgN/OGJgwHwYDVR0jBBgwFoAU4+L0VYhA7ZPYYvM6NTflgN/OGJgwDwYD\n"
        "VR0TAQH/BAUwAwEB/zAaBgNVHREEEzARgglsb2NhbGhvc3SHBH8AAAEwCgYIKoZI\n"
        "zj0EAwIDSAAwRQIhAJMgXXCqcMuCyrZ3+Pjw/t6zrPHC6Qw3elVx0RcHv4E7AiBk\n"
        "80zUDwElwwo5WEyeVXt6+7oJVL5sEZKIjYNXLyWznA==\n"
        "-----END CERTIFICATE-----\n";
    tlsConfig.tls->privateKeyPem =
        "-----BEGIN PRIVATE KEY-----\n"
        "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg1LG+1/MuLRP+SDtA\n"
        "UDQmMxEmZEcbuOrcV7azMr9b/lmhRANCAASIFDUPGSzVzqFDuQ9L61Ew24L6dpnQ\n"
        "M+nd/cpiAzvKSyHcyZbYeZD00VoK+ON20/maEDbBmZerfWfDm5rGrWO4\n"
        "-----END PRIVATE KEY-----\n";
    http::Server tlsServer(tlsConfig);
    tlsServer.onGet("/", [](http::HttpContext& c) { c.text("<p>secure</p>", "text/html"); });
    std::thread tlsThread([&] { tlsServer.run(); });
    for (int i = 0; i < 500 && tlsServer.boundTlsPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    const std::filesystem::path dataDir = std::filesystem::temp_directory_path() / ("webkit-test-" + std::to_string(::getpid()));
    {
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = std::make_shared<WebsiteDataStore>(dataDir.string());
        Messages messages;
        cfg.userContentController->addScriptMessageHandler(&messages, "native");
        UserScript early;
        early.source = "window.userEarly = document.readyState;";
        early.injectionTime = UserScriptInjectionTime::AtDocumentStart;
        cfg.userContentController->addUserScript(early);
        UserScript everyFrame;
        everyFrame.source = "window.userEveryFrame = 1;";
        everyFrame.injectionTime = UserScriptInjectionTime::AtDocumentStart;
        everyFrame.forMainFrameOnly = false;
        cfg.userContentController->addUserScript(everyFrame);

        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.uiDelegate = &d;
        view.setFrame(800, 600);

        // Large scripts are parsed on another thread: the order stays, and one with a syntax error does not run.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/large")); });
        CHECK_EQ(eval(view, "order.join()"), std::string("\"blocking,inline 7,deferred,defer,load\""));
        // A page with a stylesheet, a blocking and a deferred script.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/")); });
        CHECK_EQ(view.title(), std::string("Home"));
        CHECK_EQ(view.url(), base + "/");
        CHECK(!view.isLoading());
        CHECK_EQ(eval(view, "order.join()"), std::string("\"app,defer,ready,load\""));
        CHECK_EQ(eval(view, "const p = document.getElementById('p'); getComputedStyle(p).color + ' ' + p.getBoundingClientRect().width"), std::string("\"rgb(1, 2, 3) 120\""));
        // The linked sheet, and its rules.
        CHECK_EQ(eval(view, "const sh = document.styleSheets[0]; [document.styleSheets.length, sh.href.endsWith('/style.css'),"
                            "sh.ownerNode.localName, sh.cssRules.length, sh.cssRules[0].selectorText].join()"),
                 std::string("\"1,true,link,1,#p\""));
        CHECK_EQ(eval(view, "userEarly"), std::string("\"loading\""));
        // A user script with forMainFrameOnly runs only in the main frame.
        eval(view, "window.frameDone = false; const uf = document.createElement('iframe'); uf.src = '/second'; uf.onload = () => frameDone = true;"
                   " document.body.append(uf); 0");
        runUntil([&] { return eval(view, "frameDone") == "true"; });
        CHECK_EQ(eval(view, "[typeof frames[0].userEarly, frames[0].userEveryFrame, window.userEveryFrame].join()"), std::string("\"undefined,1,1\""));
        eval(view, "uf.remove(); 0");
        // A preloaded style sheet: load, then the page makes it a stylesheet; a preload with no `as` is not fetched.
        eval(view, "window.pre = []; const pl = document.createElement('link'); pl.rel = 'preload'; pl.as = 'style'; pl.href = '/late.css';"
                   " pl.onload = () => { pre.push('load'); pl.onload = null; pl.rel = 'stylesheet'; };"
                   " const pn = document.createElement('link'); pn.rel = 'preload'; pn.href = '/late.css'; pn.onload = () => pre.push('no as');"
                   " const pb = document.createElement('link'); pb.rel = 'preload stylesheet'; pb.as = 'style'; pb.href = '/both.css';"
                   " document.head.append(pl, pn, pb); 0");
        runUntil([&] { return eval(view, "getComputedStyle(document.getElementById('p')).backgroundColor") == "\"rgb(4, 5, 6)\""; }, 2000);
        runUntil([&] { return eval(view, "getComputedStyle(document.getElementById('p')).borderTopWidth") == "\"3px\""; }, 2000);
        CHECK_EQ(eval(view, "pre.join() + ' ' + getComputedStyle(document.getElementById('p')).backgroundColor + ' ' +"
                            " getComputedStyle(document.getElementById('p')).borderTopWidth"),
                 std::string("\"load rgb(4, 5, 6) 3px\""));
        CHECK(runUntil([&] { return !messages.bodies.empty(); }));
        CHECK_EQ(messages.bodies[0], std::string("{\"loaded\":true}"));
        CHECK_EQ(d.events.size() >= 3 ? d.events[0] + " " + d.events[1] + " " + d.events[2] : std::string(), std::string("start commit finish"));
        CHECK(view.displayList().items.size() > 0);

        // A click on a link: a new page that sees the cookie the script set.
        loadAndWait(view, d, [&] {
            const char* rect = "document.getElementById('link').getBoundingClientRect()";
            const float x = std::stof(eval(view, std::string(rect) + ".x")) + 2;
            const float y = std::stof(eval(view, std::string(rect) + ".y")) + 2;
            view.mouseMove(x, y, 0);
            view.mouseDown(x, y, MouseButton::Left, 1, 0);
            view.mouseUp(x, y, MouseButton::Left, 1, 0);
        });
        CHECK_EQ(view.title(), std::string("Second"));
        CHECK_EQ(eval(view, "document.getElementById('cookie').textContent"), std::string("\"js=1\""));
        CHECK(view.canGoBack());

        // Back: the first page again, from the server.
        loadAndWait(view, d, [&] { view.goBack(); });
        CHECK_EQ(view.title(), std::string("Home"));
        CHECK(view.canGoForward());

        // Typing into the field and a submit by Enter: a POST with the form's data.
        eval(view, "document.querySelector('input').focus(); document.querySelector('input').select()");
        CHECK(view.hasEditableFocus());
        view.insertText("x&y");
        loadAndWait(view, d, [&] {
            KeyEventInfo enter;
            enter.key = "Enter";
            enter.code = "Enter";
            enter.keyCode = 13;
            view.keyDown(enter);
        });
        CHECK_EQ(view.title(), std::string("Posted"));
        CHECK_EQ(eval(view, "document.getElementById('body').textContent"), std::string("\"q=x%26y&c=on\""));
        CHECK(!view.canGoForward());

        // A redirect, a canceled navigation, a download and a failure.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/redirect")); });
        CHECK_EQ(view.url(), base + "/second");
        const std::size_t before = d.events.size();
        view.load(URLRequest(base + "/evil"));
        runUntil([] { return false; }, 100);
        CHECK(d.events.size() == before);
        CHECK_EQ(view.url(), base + "/second");
        loadAndWait(view, d, [&] { view.load(URLRequest("http://127.0.0.1:1/")); });
        CHECK(d.events.back().rfind("fail ", 0) == 0);
        CHECK_EQ(view.url(), base + "/second");

        // History from script and same-document navigations.
        CHECK_EQ(eval(view, "history.pushState({n: 1}, '', '#one'); location.hash"), std::string("\"#one\""));
        CHECK_EQ(view.url(), base + "/second#one");
        eval(view, "window.popped = ''; addEventListener('popstate', e => popped = JSON.stringify(e.state)); history.back()");
        runUntil([&] { return eval(view, "popped") != "\"\""; });
        CHECK_EQ(view.url(), base + "/second");

        // An alert and an HTML string.
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<title>Inline</title><script>alert('hi')</script><script id=cs>window.cs = [document.currentScript.id];"
                                " Promise.resolve().then(() => cs.push(document.currentScript && document.currentScript.id));"
                                " setTimeout(() => cs.push(String(document.currentScript)))</script>",
                                base + "/inline");
        });
        CHECK_EQ(view.title(), std::string("Inline"));
        CHECK_EQ(d.alerts, std::string("hi;"));
        CHECK_EQ(eval(view, "location.href"), "\"" + base + "/inline\"");
        // The microtasks of a script see it as the current script; a timer does not.
        runUntil([&] { return eval(view, "cs.length") == "3"; }, 2000);
        CHECK_EQ(eval(view, "cs.join()"), std::string("\"cs,cs,null\""));
        // An image out of the tree loads as well (new Image() preloads it); load comes after the source is set.
        eval(view, "window.seen = []; const svg = \"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='7' height='3'/>\";"
                   " const a = new Image(); a.onload = () => { seen.push('a ' + a.naturalWidth);"
                   " const b = document.createElement('img'); b.src = svg; seen.push('b set');"
                   " b.addEventListener('load', () => seen.push('b ' + b.naturalHeight)); }; a.src = svg; 0");
        runUntil([&] { return eval(view, "seen.length") == "3"; }, 2000);
        CHECK_EQ(eval(view, "seen.join()"), std::string("\"a 7,b set,b 3\""));
        // A video shows its poster, at the poster's size; with none it is 300 x 150.
        eval(view, "window.vp = document.body.appendChild(document.createElement('video'));"
                   " window.vn = document.body.appendChild(document.createElement('video'));"
                   " vp.poster = \"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='40' height='20'/>\"; 0");
        runUntil([&] { return eval(view, "vp.getBoundingClientRect().width") == "40"; }, 2000);
        CHECK_EQ(eval(view, "[vp.getBoundingClientRect().width, vp.getBoundingClientRect().height, vn.getBoundingClientRect().width,"
                            " vn.getBoundingClientRect().height].join()"),
                 std::string("\"40,20,300,150\""));
        // An intersection observer with the document as its root sees the viewport.
        eval(view, "window.ios = []; const io = new IntersectionObserver((es) => es.forEach((e) => ios.push(e.isIntersecting)), { root: document });"
                   " const iot = document.body.appendChild(document.createElement('p')); iot.textContent = 'x'; io.observe(iot); 0");
        runUntil([&] { return eval(view, "ios.length") == "1"; }, 2000);
        CHECK_EQ(eval(view, "ios.join()"), std::string("\"true\""));
        // CSS animations run: the page does not ask for reduced motion.
        CHECK_EQ(eval(view, "matchMedia('(prefers-reduced-motion: reduce)').matches + ' ' + matchMedia('(prefers-reduced-motion)').matches"),
                 std::string("\"false false\""));
        // The dark color scheme: the media feature, light-dark() and the system colors of an element that takes it.
        eval(view, "document.body.innerHTML = '<style>.dk{color-scheme:light dark;color:CanvasText;background:light-dark(#fff,#222)}"
                   " .lt{color-scheme:light;color:CanvasText}</style><p class=dk id=dk>a<span class=lt id=lt>b</span></p><p id=pl>c</p>';"
                   " window.dks = () => [matchMedia('(prefers-color-scheme: dark)').matches, getComputedStyle(dk).color,"
                   " getComputedStyle(dk).backgroundColor, getComputedStyle(lt).color, getComputedStyle(pl).color,"
                   " getComputedStyle(dk).colorScheme].join('|'); 0");
        CHECK_EQ(eval(view, "dks()"), std::string("\"false|rgb(0, 0, 0)|rgb(255, 255, 255)|rgb(0, 0, 0)|rgb(0, 0, 0)|light dark\""));
        view.setPrefersDarkColorScheme(true);
        CHECK_EQ(eval(view, "dks()"), std::string("\"true|rgb(255, 255, 255)|rgb(34, 34, 34)|rgb(0, 0, 0)|rgb(0, 0, 0)|light dark\""));
        view.setPrefersDarkColorScheme(false);
        // font-feature-settings is kept and inherited; a <source> reflects its attributes.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<p style=\"font-feature-settings:\\'numr\\', \\'tnum\\' 0\"><b id=ffb>1</b></p>"
                            "<picture><source id=psrc media=\"(min-width:1px)\" srcset=\"a.png 2x\"><img></picture>';"
                            " getComputedStyle(ffb).fontFeatureSettings + '|' + psrc.srcset + '|' + psrc.media"),
                 std::string("\"\\\"numr\\\", \\\"tnum\\\" 0|a.png 2x|(min-width:1px)\""));
        // An image with candidates by width takes the one for the width of its place, which `sizes` gives; it and the
        // image of a picture choose again when the viewport changes.
        const auto sources = [&] {
            return eval(view, "[...document.querySelectorAll('img')].map((i) => i.currentSrc.split('/').pop()).join()");
        };
        view.setFrame(800, 600);
        eval(view, "document.body.innerHTML = '<img srcset=\"s.png 200w, m.png 400w, l.png 800w\" sizes=\"(max-width: 500px) 50vw, 100vw\">"
                   "<img srcset=\"s.png 400w, l.png 1600w\"><img srcset=\"s.png 300w, m.png 600w\" sizes=\"calc(50vw - 100px)\">"
                   "<picture><source media=\"(max-width: 500px)\" srcset=\"narrow.png\"><img src=\"wide.png\"></picture>'; 0");
        CHECK_EQ(sources(), std::string("\"l.png,l.png,s.png,wide.png\""));
        view.setFrame(400, 600);
        CHECK_EQ(sources(), std::string("\"s.png,s.png,s.png,narrow.png\""));
        view.setFrame(800, 600);
        // The bounds of the shapes and the groups of an <svg>: on the page, and in their own user space (getBBox).
        CHECK_EQ(eval(view, "document.body.innerHTML = '<svg id=sv width=200 height=100 viewBox=\"0 0 100 50\" style=\"position:absolute;left:20px;top:30px\">"
                            "<g id=sg transform=\"translate(10,5)\"><rect id=sr x=5 y=5 width=20 height=10 transform=\"translate(1,1)\"/>"
                            "<circle id=sc cx=50 cy=20 r=10 /></g><g id=se></g></svg>';"
                            "const bb = (e, f) => { const r = e[f](); return [r.x, r.y, r.width, r.height].map((v) => Math.round(v * 10) / 10).join(' '); };"
                            "[bb(sr, 'getBoundingClientRect'), bb(sr, 'getBBox'), bb(sg, 'getBBox'), bb(sg, 'getBoundingClientRect'),"
                            " bb(sc, 'getBBox'), bb(se, 'getBBox'), bb(sv, 'getBBox'), bb(sv, 'getBoundingClientRect')].join('|')"),
                 std::string("\"52 52 40 20|5 5 20 10|6 6 54 24|52 52 108 48|40 10 20 20|0 0 0 0|16 11 54 24|20 30 200 100\""));
        // A <textPath>: each character is on the path of its href, turned as the path goes (here: down).
        {
            eval(view, "document.body.innerHTML = '<svg width=200 height=300 style=\"position:absolute;left:0;top:0\"><path id=tpp d=\"M 50 10 L 50 110\"/>"
                       "<text font-size=20><textPath id=tpt href=\"#tpp\" startOffset=\"20\">AB<tspan id=tps>C</tspan> DEFGHIJKLM</textPath></text></svg>'; 0");
            int turned = 0, letters = 0;
            float last = 0;
            bool down = true;
            const DisplayList& list = view.displayList();
            for (std::size_t i = 0; i + 1 < list.items.size(); ++i) {
                const DisplayItem& item = list.items[i];
                if (item.kind != DisplayItem::Kind::Transform || list.items[i + 1].kind != DisplayItem::Kind::Text)
                    continue;
                ++turned;
                letters += list.items[i + 1].textLength;
                down = down && std::fabs(item.m[0]) < 1e-4f && std::fabs(item.m[1] - 1) < 1e-4f && std::fabs(item.m[4] - 50) < 1e-3f &&
                       item.m[5] > last && item.m[5] <= 110;
                last = item.m[5];
            }
            // (The path has room for some of the 13 characters; the space is not drawn.)
            CHECK(turned >= 5 && turned < 12);
            CHECK(letters == turned);
            CHECK(down);
            // The bounds are those of the turned characters; the point of a character gives its element.
            CHECK_EQ(eval(view, "const tpb = tpt.getBBox(); [tpb.x < 50 && tpb.x + tpb.width > 50, tpb.width < 30, tpb.y >= 29 && tpb.y < 31, tpb.height > 60].join()"),
                     std::string("\"true,true,true,true\""));
            CHECK_EQ(eval(view, "const tph = []; for (let y = 32; y < 100; y += 2) { const id = document.elementFromPoint(52, y).id; if (tph.at(-1) != id) tph.push(id); }"
                                "tph.join() + ',' + document.elementFromPoint(90, 37).localName"),
                     std::string("\"tpt,tps,tpt,svg\""));
        }
        // The scroll bar of a box that scrolls is over its positioned descendants, those with a z-index too.
        {
            eval(view, "document.body.innerHTML = '<div id=sb style=\"width:100px;height:100px;overflow:auto\"><div style=\"height:400px\">"
                       "<p style=\"position:relative;z-index:3;width:100px;height:300px;margin:0;background:rgb(1,2,3)\"></p></div></div>'; 0");
            view.scrollWheel(50, 50, 0, 10);
            const DisplayList& list = view.displayList();
            std::size_t child = 0, bar = 0;
            for (std::size_t i = 0; i < list.items.size(); ++i) {
                const DisplayItem& item = list.items[i];
                if (item.kind != DisplayItem::Kind::Rect)
                    continue;
                if (item.color.r == 1 && item.color.g == 2 && item.color.b == 3)
                    child = i;
                else if (item.color.a == 128 && item.w == 7)
                    bar = i;
            }
            CHECK(child > 0);
            CHECK(bar > child);
            // scrollbar-width: none and a ::-webkit-scrollbar without a size take the bars away.
            const auto bars = [&] {
                view.scrollWheel(50, 50, 0, 10);
                int count = 0;
                for (const DisplayItem& item : view.displayList().items)
                    count += item.kind == DisplayItem::Kind::Rect && item.color.a == 128 && item.w == 7;
                return count;
            };
            CHECK(bars() == 1);
            eval(view, "sb.style.scrollbarWidth = 'none'; 0");
            CHECK(bars() == 0);
            CHECK_EQ(eval(view, "sb.style.scrollbarWidth = ''; getComputedStyle(sb).scrollbarWidth"), std::string("\"auto\""));
            CHECK(bars() == 1);
            eval(view, "document.head.insertAdjacentHTML('beforeend', '<style id=nb>#sb::-webkit-scrollbar { display: none }</style>'); 0");
            CHECK(bars() == 0);
            eval(view, "nb.textContent = '#sb::-webkit-scrollbar { width: 0; height: 0 }'; 0");
            CHECK(bars() == 0);
            // A ::-webkit-scrollbar with a size: the bar has the look of the page (nothing without styles for its
            // parts) and takes room from the content.
            eval(view, "nb.textContent = '#sb::-webkit-scrollbar { width: 9px }'; 0");
            CHECK(bars() == 0);
            CHECK_EQ(eval(view, "[sb.clientWidth, sb.offsetWidth, sb.firstChild.offsetWidth, sb.scrollHeight].join()"), std::string("\"91,100,91,400\""));
            eval(view, "nb.textContent = '#sb::-webkit-scrollbar { width: 9px; height: 5px; background: rgb(9,9,9) }"
                       " #sb::-webkit-scrollbar-thumb { background: rgb(7,8,9); border-radius: 4px }"
                       " #sb::-webkit-scrollbar-thumb:hover { background: rgb(7,7,7) }'; sb.firstChild.firstChild.style.width = '50px'; sb.scrollTop = 150; 0");
            {
                // The bar is 9 x 100 at the right edge; the thumb is a quarter of it (100 of 400), at the middle.
                struct { float x, y; } at{std::stof(eval(view, "sb.getBoundingClientRect().left")), std::stof(eval(view, "sb.getBoundingClientRect().top"))};
                int lanes = 0, thumbs = 0;
                for (const DisplayItem& item : view.displayList().items) {
                    if (item.kind != DisplayItem::Kind::Rect)
                        continue;
                    if (item.color.r == 9 && item.color.g == 9 && item.w == 9 && item.h == 100 && item.x == at.x + 91)
                        ++lanes;
                    if (item.color.r == 7 && item.color.g == 8 && item.w == 9 && item.h == 25 && item.radii[0] == 4 &&
                        std::fabs(item.y - (at.y + 37.5f)) < 0.01f)
                        ++thumbs;
                }
                CHECK(lanes == 1);
                CHECK(thumbs == 1);
                // A press on the thumb and a move of 25 px: 100 px of scroll. A press in the bar after the thumb: a page.
                view.mouseDown(at.x + 95, at.y + 50);
                view.mouseMove(at.x + 95, at.y + 75);
                view.mouseUp(at.x + 95, at.y + 75);
                CHECK_EQ(eval(view, "sb.scrollTop"), std::string("250"));
                view.mouseDown(at.x + 95, at.y + 2);
                view.mouseUp(at.x + 95, at.y + 2);
                CHECK_EQ(eval(view, "sb.scrollTop"), std::string("160"));
            }
            // overflow: auto gets the horizontal bar when the content is wider than the port, and loses it after.
            CHECK_EQ(eval(view, "sb.firstChild.style.width = '200px'; [sb.clientWidth, sb.clientHeight, sb.scrollWidth].join()"), std::string("\"91,95,200\""));
            CHECK_EQ(eval(view, "sb.firstChild.style.width = ''; [sb.clientWidth, sb.clientHeight, sb.scrollWidth].join()"), std::string("\"91,100,91\""));
            // overflow: scroll has both bars also with nothing to scroll; box-sizing: border-box keeps the box.
            // (Content of 100 px that needs no vertical bar any more needs no horizontal bar.)
            CHECK_EQ(eval(view, "sb.firstChild.firstChild.style.width = '100px'; [sb.clientWidth, sb.clientHeight].join()"), std::string("\"91,95\""));
            CHECK_EQ(eval(view, "sb.firstChild.style.height = '10px'; sb.firstChild.firstChild.style.height = '10px'; [sb.clientWidth, sb.clientHeight].join()"), std::string("\"100,100\""));
            CHECK_EQ(eval(view, "sb.style.overflow = 'scroll'; sb.style.boxSizing = 'border-box'; sb.style.padding = '10px';"
                                "[sb.clientWidth, sb.clientHeight, sb.offsetWidth, sb.firstChild.offsetWidth].join()"), std::string("\"91,95,100,71\""));
            eval(view, "nb.remove(); 0");
            // The bars of the viewport have the styles of the root (or the body): the bar takes room from the page
            // when the page is higher than the view. A fixed box ends at the bar.
            eval(view, "document.head.insertAdjacentHTML('beforeend', '<style id=vb>html::-webkit-scrollbar { width: 12px }"
                       " html::-webkit-scrollbar-thumb { background: rgb(5,6,7) }</style>');"
                       "document.body.insertAdjacentHTML('beforeend', '<div id=tall style=\"height:5000px\"></div>"
                       "<div id=fx style=\"position:fixed;right:0;top:0;width:10px;height:10px\"></div>'); 0");
            const char* room = "[innerWidth - document.documentElement.clientWidth, innerWidth - document.documentElement.offsetWidth,"
                               " innerWidth - fx.getBoundingClientRect().right].join()";
            CHECK_EQ(eval(view, room), std::string("\"12,12,12\""));
            int thumbs = 0;
            for (const DisplayItem& item : view.displayList().items)
                thumbs += item.kind == DisplayItem::Kind::Rect && item.color.r == 5 && item.color.g == 6 && item.w == 12;
            CHECK(thumbs == 1);
            CHECK_EQ(eval(view, std::string("tall.remove(); ") + room), std::string("\"0,0,0\""));
            eval(view, "vb.remove(); fx.remove(); 0");
        }
        // The container query units take the size of the nearest query container; without one, the viewport's.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div style=\"container-type:inline-size;width:300px\"><p id=cq1 style=\"font-size:10cqw;width:50cqi;margin:0\">a</p>"
                            "<div style=\"container-type:size;width:200px;height:80px\"><p id=cq2 style=\"width:50cqw;height:50cqh;font-size:10cqmin\">b</p></div></div>"
                            "<p id=cq3 style=\"width:10cqw\">c</p>';"
                            "const cs1 = getComputedStyle(cq1), cs2 = getComputedStyle(cq2);"
                            "[cs1.fontSize, cs1.width, cs2.width, cs2.height, cs2.fontSize, getComputedStyle(cq3).width].join()"),
                 std::string("\"30px,150px,100px,40px,8px,80px\""));
        // The width of a box that fits its content: the space at the start of a line (after a float too) and the space
        // at its end do not count.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div style=\"font:20px Menlo\"><div class=fw style=\"display:inline-block\"> x </div>"
                            "<div class=fw style=\"float:left\"> x </div><div class=fw style=\"display:inline-block\"><i style=\"float:left;width:10px;height:5px\"></i> y </div>"
                            "<div class=fw style=\"display:inline-block\">a <b>y</b> </div><div class=fw style=\"display:inline-block;white-space:pre\"> x </div>"
                            "<div class=fw style=\"display:inline-block;white-space:nowrap\"> x </div>"
                            "<div class=fw id=fwn style=\"display:inline-block;white-space:nowrap\"><i style=\"float:left;width:10px;height:5px\"></i> <b id=fwb>y</b> </div></div>';"
                            "const one = document.querySelector('.fw').getBoundingClientRect().width;"
                            "[...document.querySelectorAll('.fw')].map((e) => Math.round(e.getBoundingClientRect().width / one * 10) / 10).join()"
                            " + '|' + (fwb.getBoundingClientRect().top - fwn.getBoundingClientRect().top < 5) + ',' + (fwb.getBoundingClientRect().left - fwn.getBoundingClientRect().left)"),
                 std::string("\"1,1,2,3,3,1,2|true,10\""));
        // What pages test for: the style properties of a border image and of a text stroke, and the makers of an <svg>.
        CHECK_EQ(eval(view, "const fs = document.createElement('div').style, fsvg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');"
                            "[typeof fs.borderImage, typeof fs.webkitTextStroke, typeof fs.WebkitBorderImage, typeof fs.noSuchThing,"
                            " fsvg.createSVGRect().width, fsvg.createSVGPoint().x, fsvg.createSVGMatrix().a].join()"),
                 std::string("\"string,string,string,undefined,0,0,1\""));
        // A border box is not narrower than its padding and borders, also where a box fits it.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=bb1 style=\"display:inline-block\"><i style=\"display:inline-block;box-sizing:border-box;width:0;height:0;border:4px solid\"></i></div>"
                            "<div id=bb2 style=\"display:inline-flex\"><i style=\"box-sizing:border-box;width:5px;height:0;padding:0 4px\"></i></div>';"
                            "[bb1.getBoundingClientRect().width, bb2.getBoundingClientRect().width].join()"),
                 std::string("\"8,8\""));
        // The text of a relatively positioned inline-block moves with its box, one time.
        {
            eval(view, "document.body.innerHTML = '<div style=\"display:inline-block;position:relative;left:190px;top:30px\">moved</div>'; 0");
            float x = -1;
            for (const DisplayItem& item : view.displayList().items)
                if (item.kind == DisplayItem::Kind::Text)
                    x = item.x;
            CHECK(x == 198);
        }
        // The static position of a positioned box after inline content: a block starts below the line at the left edge,
        // an inline box stays in the line.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div style=\"position:relative;font:20px/30px Menlo\">ab<div id=sp1 style=\"position:absolute;width:5px;height:5px\"></div>"
                            "<span id=sp2 style=\"position:absolute;width:5px;height:5px\"></span></div>"
                            "<div style=\"position:relative;font:20px/30px Menlo\"><div id=sp3 style=\"position:absolute;width:5px;height:5px\"></div>ab</div>';"
                            "[sp1, sp2, sp3].map((e) => e.offsetLeft + ' ' + e.offsetTop).join()"),
                 std::string("\"0 30,20 0,0 0\""));
        // The height of a table cell is its least height: taller content makes the row taller, and less content is
        // aligned in the cell. The rows share the extra of a table height, a taller row gets more.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<table cellpadding=0 cellspacing=0><tr><td id=tc1 style=\"height:10px\"><div style=\"height:30px;width:5px\"></div></td></tr></table>"
                            "<table cellpadding=0 cellspacing=0><tr><td id=tc2 style=\"height:60px\"><div id=tc3 style=\"height:10px;width:5px\"></div></td></tr></table>"
                            "<table cellpadding=0 cellspacing=0 style=\"height:90px\"><tr><td id=tc4><div style=\"height:20px;width:5px\"></div></td></tr>"
                            "<tr><td id=tc5><div style=\"height:10px;width:5px\"></div></td></tr></table>';"
                            "[tc1.offsetHeight, tc2.offsetHeight, tc3.getBoundingClientRect().top - tc2.getBoundingClientRect().top, tc4.offsetHeight, tc5.offsetHeight].join()"),
                 std::string("\"30,60,25,60,30\""));
        // text-overflow: ellipsis cuts the text of a line that does not fit (the scroll width stays); -webkit-line-clamp
        // ends the text at its last line.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=te style=\"font:10px/10px Menlo;width:50px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis\">abcdefghijklmnopqrst</div>"
                            "<div id=tl style=\"font:10px/10px Menlo;width:50px;display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:2;overflow:hidden\">"
                            "<p style=\"margin:0\">aaaa bbbb cccc dddd eeee</p><p style=\"margin:0\">ffff</p></div>';"
                            "[te.scrollWidth, te.offsetHeight, tl.offsetHeight].join()"),
                 std::string("\"100,10,20\""));
        {
            const std::string painted = view.displayList().text;
            CHECK(painted.find("abcdefghi\xE2\x80\xA6") != std::string::npos && painted.find("abcdefghij") == std::string::npos);
            CHECK(painted.find("cccc dddd\xE2\x80\xA6") != std::string::npos && painted.find("eeee") == std::string::npos &&
                  painted.find("ffff") == std::string::npos);
        }
        // A menu button is as wide as its widest option and the room of its arrows; the padding of the page does not count.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<select id=sw1 style=\"font-size:20px\"><option>aa</option><option>aaaaaa</option></select>"
                            "<select id=sw2 style=\"font-size:20px;border:0;background:none;padding:9px\"><option>aaaaaa</option></select>"
                            "<select id=sw3 style=\"font-size:20px;appearance:none;border:0;padding:0 5px\"><option>a</option><option>aaaaaa</option></select>';"
                            "[sw1.offsetWidth, sw2.offsetWidth, sw3.offsetWidth].join()"),
                 std::string("\"96,94,70\""));
        // A file field has the room of 34 digits and no border; a button with a look of the page has 2px and 3px of padding.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<input type=file id=fw1 style=\"font-size:10px\">"
                            "<button id=fw2 style=\"background:red\">a</button><button id=fw3 style=\"background:red;padding:7px\">a</button>';"
                            "[fw1.offsetWidth, getComputedStyle(fw1).borderTopWidth, getComputedStyle(fw2).paddingTop, getComputedStyle(fw2).paddingBottom,"
                            " getComputedStyle(fw3).paddingTop].join()"),
                 std::string("\"170,0px,2px,3px,7px\""));
        // A date field has the room of its parts (8 digits, 2 separators, 8px), and 4px more height than a text field.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<input type=date id=dw1 value=2026-03-09 style=\"font-size:10px\">"
                            "<input id=dw2 style=\"font-size:10px\">'; [dw1.offsetWidth, dw1.offsetHeight - dw2.offsetHeight].join()"),
                 std::string("\"72,4\""));
        // Date and time fields show the formats of the user's region (here day.month.year, 24 hours, a space between
        // the date and the time): the text, and the room of the parts (a character is 5px wide here).
        {
            platform::Platform& p = platform::headlessPlatform();
            const platform::DateFormat usual = p.dateFormat;
            p.dateFormat.date = "dd.MM.yyyy";
            p.dateFormat.hour12 = false;
            p.dateFormat.comma = false;
            CHECK_EQ(eval(view, "document.body.innerHTML = '<input type=date id=dl1 value=2026-03-09 style=\"font-size:10px\">"
                                "<input type=time id=dl2 value=14:05 style=\"font-size:10px\">"
                                "<input type=datetime-local id=dl3 value=2026-03-09T14:05 style=\"font-size:10px\">';"
                                "[dl1.offsetWidth, dl2.offsetWidth, dl3.offsetWidth].join()"),
                     std::string("\"72,45,104\""));
            CHECK(view.displayList().text.find("09.03.2026 14:05") != std::string::npos);
            p.dateFormat = usual;
            CHECK_EQ(eval(view, "document.body.innerHTML = '<input type=time id=dl4 value=14:05 style=\"font-size:10px\">"
                                "<input type=datetime-local id=dl5 value=2026-03-09T14:05:09 style=\"font-size:10px\">';"
                                "[dl4.offsetWidth, dl5.offsetWidth].join()"),
                     std::string("\"62,144\""));
            CHECK(view.displayList().text.find("03/09/2026, 02:05:09\xE2\x80\xAFPM") != std::string::npos);
        }
        // A list box (a select with a size above 1, or with multiple) shows its rows: the widest option and 21px wide.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<select id=lb1 size=3 style=\"font-size:10px\"><option>aa</option><option>aaaaaa</option></select>"
                            "<select id=lb2 multiple style=\"font-size:10px\"><option>aa</option></select><input id=lb3 style=\"font-size:10px\">';"
                            "[lb1.offsetWidth, lb2.offsetWidth, (lb2.offsetHeight - 1) / (lb1.offsetHeight - 1)].join()"),
                 std::string("\"51,31,1.3333333333333333\""));
        // A press on a row of a list box selects its option.
        {
            const std::string at = eval(view, "(() => { const r = lb1.getBoundingClientRect(); return (r.top + 1 + (r.height - 1) / 2) })()");
            view.mouseDown(20, std::stof(at));
            view.mouseUp(20, std::stof(at));
            CHECK_EQ(eval(view, "lb1.selectedIndex + lb1.value"), std::string("\"1aaaaaa\""));
        }
        // A width in percent on a cell gives its column that part of the table: in a fixed layout (the first row) and
        // in an auto layout.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<table id=pt1 style=\"table-layout:fixed;width:400px;border-spacing:0\"><tr>"
                            "<td style=\"width:40%;padding:0\"></td><td style=\"padding:0\"></td><td style=\"width:100px;padding:0\"></td></tr></table>"
                            "<table id=pt2 style=\"width:400px;border-spacing:0\"><tr><td style=\"width:25%;padding:0\">a</td>"
                            "<td style=\"padding:0\">b</td></tr></table>';"
                            "[...pt1.rows[0].cells, ...pt2.rows[0].cells].map((c) => c.offsetWidth).join()"),
                 std::string("\"160,140,100,100,300\""));
        // overflow-wrap splits no word in text that does not wrap (white-space: nowrap).
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=ow1 style=\"width:40px;font-size:10px;line-height:10px;white-space:nowrap;"
                            "overflow-wrap:anywhere\">aaaaaaaaaaaaaaaaaaaa</div><div id=ow2 style=\"width:40px;font-size:10px;line-height:10px;"
                            "overflow-wrap:anywhere\">aaaaaaaaaaaaaaaaaaaa</div>'; [ow1.offsetHeight, ow2.offsetHeight].join()"),
                 std::string("\"10,30\""));
        // A box at the top of its line (vertical-align: top) adds no room for a baseline: the line is as tall as the box.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=vt1><span style=\"display:inline-block;width:20px;height:90px;vertical-align:top\">a</span>"
                            "<span style=\"display:inline-block;width:20px;height:90px;vertical-align:top\"></span></div>'; vt1.offsetHeight"),
                 std::string("90"));
        // The text of a style keeps a shorthand as it was written, while all of its longhands are there.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<p id=sht style=\"margin: 1px 2px; color: red; border: 1px solid blue\"></p>';"
                            "(() => { const s = sht.style, out = [s.cssText, s.margin, s.border]; s.marginLeft = '5px';"
                            "out.push(s.cssText); return out.join('|') })()"),
                 std::string("\"margin: 1px 2px; color: red; border: 1px solid blue;|1px 2px|1px solid blue|"
                             "margin-top: 1px; margin-right: 2px; margin-bottom: 1px; color: red; border: 1px solid blue; margin-left: 5px;\""));
        // The rules of a sheet: their kinds, their style and the rules in them; a change of a rule restyles the page.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<style id=crs>.x { color: red } @media (min-width: 1px) { #crp { left: 5px } .y { top: 0 } }"
                            " @keyframes k { from { opacity: 0 } to { opacity: 1 } }</style><p id=crp style=\"position:relative\"></p>';"
                            "(() => { const r = crs.sheet.cssRules, out = [r.length, r[0] instanceof CSSStyleRule, r[0].style.color, r[1] instanceof CSSMediaRule,"
                            "r[1].conditionText, r[1].cssRules.length, r[1].cssRules[0].selectorText, r[2].name, r[2].cssRules[1].keyText, getComputedStyle(crp).left];"
                            "r[1].cssRules[0].style.left = '8px'; out.push(getComputedStyle(crp).left);"
                            "r[1].insertRule('#crp { top: 3px }', 2); out.push(getComputedStyle(crp).top, r[1].cssRules.length);"
                            "r[0].selectorText = '#crp'; out.push(getComputedStyle(crp).color); return out.join() })()"),
                 std::string("\"3,true,red,true,(min-width: 1px),2,#crp,k,100%,5px,8px,3px,3,rgb(255, 0, 0)\""));
        // getBoundingClientRect gives the box as its transforms and those of the boxes around it show it.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=gta style=\"width:100px;height:50px;transform:rotate(90deg)\"></div>"
                            "<div style=\"width:100px;height:50px;transform:scale(2);transform-origin:0 0\"><div id=gtb style=\"width:10px;height:10px;transform:translateX(5px)\"></div></div>';"
                            "(() => { const o = gta.offsetLeft, p = gta.offsetTop, a = gta.getBoundingClientRect(), b = gtb.getBoundingClientRect();"
                            "return [a.left - o, a.top - p, a.width, a.height, b.left - o, b.top - p - 50, b.width, b.height].map(Math.round).join() })()"),
                 std::string("\"25,-25,50,100,10,0,20,20\""));
        // A range gives the rectangles of its text on the lines, and of the elements that are whole in it.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<p id=rga style=\"font:10px/10px Menlo;width:100px;margin:0\">aaaa bbbb cccc dddd eeee ffff</p>';"
                            "(() => { const t = rga.firstChild, r = document.createRange(); r.setStart(t, 5); r.setEnd(t, 9);"
                            "const a = r.getBoundingClientRect(); r.setEnd(t, 24); const b = r.getClientRects(); r.selectNode(rga);"
                            "return [a.left - rga.offsetLeft, a.width, a.height, b.length, b[1].width, r.getClientRects().length].join() })()"),
                 std::string("\"25,20,10,2,20,3\""));
        // A text field is as wide as its size and a text area as its cols and rows ask, in characters of the font; the
        // padding grows with the font.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<input id=tfa style=\"font:20px Menlo\"><input id=tfb size=10 style=\"font:20px Menlo\">"
                            "<textarea id=tfc cols=30 rows=3 style=\"font:20px/20px Menlo\"></textarea>';"
                            "[tfa.offsetWidth, tfa.clientHeight - parseFloat(getComputedStyle(tfa).height), tfb.offsetWidth, tfc.offsetWidth, tfc.offsetHeight].join()"),
                 std::string("\"226,10,126,322,72\""));
        // min-width: fit-content, min-content and max-content come from the content, not from the box's own width.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div style=\"width:400px;font:10px/10px Menlo\">"
                            "<div id=mwa style=\"max-width:300px;min-width:fit-content\">aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa aaaa</div>"
                            "<div id=mwb style=\"width:10px;min-width:min-content\">aaaa bb</div><div id=mwc style=\"width:10px;min-width:max-content\">aaaa bb</div></div>';"
                            "[mwa.offsetWidth, mwb.offsetWidth, mwc.offsetWidth].join()"),
                 std::string("\"400,20,35\""));
        // An SVG with a viewBox and height: 100% in a grid or a flex box of a known height: the width follows the ratio.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div style=\"display:grid;place-items:center;height:26px;width:600px\">"
                            "<svg id=sga viewBox=\"0 0 104 27\" style=\"display:block;width:auto;height:100%\"></svg></div>"
                            "<div style=\"display:flex;height:26px\"><svg id=sgb viewBox=\"0 0 104 27\" style=\"height:100%\"></svg></div>';"
                            "[sga, sgb].map(e => { const r = e.getBoundingClientRect(); return [r.left, r.width, r.height].map(Math.round).join('/') }).join()"),
                 std::string("\"258/100/26,8/100/26\""));
        // A line height from the style is cut to whole px.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=lha style=\"font:13px/1.5 Menlo\">x</div><div id=lhb style=\"font:13px/19.9px Menlo\">x<br>x</div>"
                            "<div id=lhc style=\"font:13px/1.30769231 Menlo\">x</div>';"
                            "[lha.offsetHeight, lhb.offsetHeight, lhc.offsetHeight].join()"),
                 std::string("\"19,38,16\""));
        // caption-side on the caption itself: the caption is below the rows.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=cf style=\"display:table\"><div id=cr style=\"height:20px;width:30px\"></div>"
                            "<div id=cc style=\"display:table-caption;caption-side:bottom;height:10px\"></div></div>';"
                            "[cr.getBoundingClientRect().top - cf.getBoundingClientRect().top, cc.getBoundingClientRect().top - cf.getBoundingClientRect().top].join()"),
                 std::string("\"0,20\""));
        // CompressionStream and DecompressionStream: the data comes back as it was; gzip data starts with 1f 8b.
        eval(view, "window.zs = null; (async () => { const pipe = async (bytes, stream) => new Uint8Array(await new Response(new Blob([bytes]).stream().pipeThrough(stream)).arrayBuffer());"
                   " const text = 'abc'.repeat(100); const packed = await pipe(new TextEncoder().encode(text), new CompressionStream('gzip'));"
                   " const back = new TextDecoder().decode(await pipe(packed, new DecompressionStream('gzip')));"
                   " const raw = await pipe(await pipe(new Uint8Array([1, 2, 3]), new CompressionStream('deflate-raw')), new DecompressionStream('deflate-raw'));"
                   " let bad = ''; try { new CompressionStream('lz4'); } catch (e) { bad = e.name; }"
                   " zs = [packed[0], packed[1], packed.length < 60, back === text, raw.join(''), bad].join(); })().catch((e) => { zs = String(e); }); 0");
        runUntil([&] { return eval(view, "zs !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "zs"), std::string("\"31,139,true,true,123,TypeError\""));
        // Buttons, selects and search fields size their border box; a meter is 5em wide.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<button id=zbb style=\"width:80px;height:30px;padding:4px 12px\">x</button><select id=bs style=\"width:80px\"><option>a</select>"
                            "<input type=search id=bi style=\"width:80px\"><input type=submit id=bu style=\"width:80px\"><meter id=bm></meter>';"
                            "[zbb.offsetWidth, zbb.offsetHeight, bs.offsetWidth, bi.offsetWidth, bu.offsetWidth, bm.offsetWidth].join()"),
                 std::string("\"80,30,80,80,80,80\""));
        // exportparts: a host passes the parts of its tree on, under their name or a new one.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<style>#xo::part(label) { width: 11px } #xo::part(renamed) { width: 22px } #xo::part(kept) { width: 33px }</style><div id=xo></div>';"
                            "(() => { const outer = xo.attachShadow({mode: 'open'}); outer.innerHTML = '<div id=xi exportparts=\"label, inner: renamed\"></div>';"
                            "const inner = outer.getElementById('xi').attachShadow({mode: 'open'});"
                            "inner.innerHTML = '<p part=label></p><p part=inner></p><p part=kept></p>';"
                            "return [...inner.querySelectorAll('p')].map(p => p.offsetWidth === 11 || p.offsetWidth === 22 ? p.offsetWidth : 'auto').join() })()"),
                 std::string("\"11,22,auto\""));
        // ::part(): a rule of the host's tree styles the parts of the shadow tree, above the rules of that tree.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<style>#ph::part(a) { width: 33px } #ph::part(a b) { height: 9px } #ph::part(nope) { width: 99px }</style><div id=ph></div>';"
                            "ph.attachShadow({ mode: 'open' }).innerHTML = '<style>i { display: block; width: 7px; height: 5px }</style><i part=a></i><i part=\"b a\"></i><i></i>';"
                            "[...ph.shadowRoot.querySelectorAll('i')].map((e) => e.offsetWidth + 'x' + e.offsetHeight).join()"),
                 std::string("\"33x5,33x9,7x5\""));
        // A min-content grid track counts the negative margins of its items.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=gm style=\"display:grid;grid-template-columns:min-content 1fr;width:300px\"><div style=\"width:50px;height:5px;margin-left:-20px\"></div><div></div></div>';"
                            "getComputedStyle(gm).gridTemplateColumns"),
                 std::string("\"30px 270px\""));
        // A <br> that clears: the next line starts below the floats (the clear attribute and the property).
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div id=bc0 style=\"font:10px/10px Menlo\"><div style=\"float:left;width:30px;height:30px\"></div>x<br clear=all><span id=bc1>a</span>"
                            "<div style=\"float:left;width:30px;height:30px\"></div>x<br style=\"clear:left\"><span id=bc2>a</span><br><span id=bc3>a</span></div>';"
                            "[bc1, bc2, bc3].map((e) => e.getBoundingClientRect().left - bc0.getBoundingClientRect().left + ' ' + (e.getBoundingClientRect().top - bc0.getBoundingClientRect().top)).join()"),
                 std::string("\"30 30,0 60,0 70\""));
        // The scroll size of the root is the size the page scrolls over.
        CHECK_EQ(eval(view, "document.body.innerHTML = '<div style=\"height:3000px;width:2000px\"></div>';"
                            "const de = document.documentElement; [de.scrollWidth, de.scrollHeight, document.body.scrollHeight].join()"),
                 std::string("\"2008,3016,3000\""));
        // @container: the rules hold by the size of the nearest container (of the name) in the last layout.
        CHECK_EQ(eval(view,
                      "document.body.innerHTML = '<style>.k{container-type:inline-size;container-name:card} .w{width:600px}"
                      " .n{width:300px} .x{display:block;width:10px;height:5px} @container card (width >= 400px) { .x { width: 20px } }"
                      " @container (min-width: 500px) { @container card (inline-size < 1000px) { .x { height: 7px } } }"
                      " @container other (width > 0) { .x { width: 1px } } .s{container: card / size; width:500px; height:50px}"
                      " @container (height > 40px) { .y { display:block; width:30px } }</style>"
                      "<div class=\"k w\"><i class=x id=x1></i></div><div class=\"k n\"><i class=x id=x2></i></div>"
                      "<div class=s><b class=y id=y></b></div>';"
                      "const box = id => { const r = document.getElementById(id).getBoundingClientRect(); return r.width + 'x' + r.height; };"
                      "const cs = getComputedStyle(document.querySelector('.s'));"
                      "[box('x1'), box('x2'), box('y'), cs.containerType, cs.containerName].join(' ')"),
                 std::string("\"20x7 10x5 30x0 size card\""));
        // slotchange: at a slot whose nodes change, after the changes (a new slot with nodes, text in the default slot,
        // a node that goes to another slot); none for a slot that stays the same.
        eval(view, "window.sc = null; (async () => { const out = [], tick = () => new Promise(r => setTimeout(r));"
                   " const host = document.createElement('div'); host.innerHTML = '<b slot=x>1</b>'; document.body.append(host);"
                   " const root = host.attachShadow({ mode: 'open' });"
                   " root.addEventListener('slotchange', e => out.push(e.target.name || 'default'));"
                   " root.innerHTML = '<slot name=x></slot><slot></slot><slot name=y></slot>'; await tick(); out.push('|');"
                   " host.append('t'); await tick(); out.push('|'); host.querySelector('b').slot = 'y'; await tick();"
                   " sc = out.join(); })(); 0");
        runUntil([&] { return eval(view, "sc !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "sc"), std::string("\"x,|,default,|,x,y\""));
        // A message goes from one port of a channel to the other.
        eval(view, "window.mc = null; const ch = new MessageChannel(); ch.port2.addEventListener('message', e => { mc = e.data; });"
                   " MessagePort.prototype.postMessage.call(ch.port1, 'hi'); 0");
        runUntil([&] { return eval(view, "mc !== null") == "true"; }, 2000);
        // A worker: its own global, messages both ways (copies of structured data; a transferred buffer moves), importScripts,
        // errors, close and terminate, module workers and workers from blobs.
        eval(view, "window.wk = []; window.ww = new Worker('/worker.js', { name: 'n1' }); ww.onmessage = (e) => wk.push(e.data);"
                   " const o = { m: new Map([[1, new Date(5)]]), b: new Uint8Array([1, 2, 3]), n: NaN, u: undefined, r: /a/g, z: -0 }; o.o = o;"
                   " ww.postMessage('what'); ww.postMessage(o); window.tb = new ArrayBuffer(8); ww.postMessage(tb, [tb]); 0");
        runUntil([&] { return eval(view, "wk.length") == "3"; }, 5000);
        CHECK_EQ(eval(view, "const g = wk[1]; [wk[0], g.m.get(1).getTime(), g.b[2], g.b instanceof Uint8Array, Number.isNaN(g.n), 'u' in g,"
                            " g.r.flags, Object.is(g.z, -0), g.o === g, tb.byteLength, wk[2].byteLength].join(' ')"),
                 std::string("\"undefined,undefined,true,n1,/worker.js,42,[object DedicatedWorkerGlobalScope] 5 3 true true true g true true 0 8\""));
        eval(view, "window.we = []; const bad = new Worker('/bad.js'); bad.onerror = (e) => we.push(e.message);"
                   " const gone = new Worker('/missing.js'); gone.addEventListener('error', (e) => we.push(e.constructor.name));"
                   " const mod = new Worker('/mod.js', { type: 'module' }); mod.onmessage = (e) => we.push(e.data);"
                   " const fromBlob = new Worker(URL.createObjectURL(new Blob(['postMessage(7)']))); fromBlob.onmessage = (e) => we.push(e.data);"
                   " let f = 0; try { ww.postMessage(() => 1); } catch (e) { f = e.name; } we.push(f); 0");
        eval(view, "const fw = new Worker('/fetcher.js'); fw.onmessage = (e) => we.push(e.data); 0");
        runUntil([&] { return eval(view, "we.length") == "6"; }, 5000);
        CHECK_EQ(eval(view, "we.slice().sort().join()"),
                 std::string("\"7,DataCloneError,Event,Uncaught Error: boom,module,var imported = 42;|var imported = 42;\""));
        // A worker from a blob has the page's origin and IndexedDB: the page reads what it wrote.
        eval(view, "window.wi = []; const iw = new Worker(URL.createObjectURL(new Blob([\"const r = indexedDB.open('wdb', 1);"
                   " r.onupgradeneeded = () => r.result.createObjectStore('s'); r.onsuccess = () => { const t = r.result.transaction('s', 'readwrite');"
                   " t.objectStore('s').put('v', 'k'); t.oncomplete = () => postMessage(location.protocol + (self.origin === origin)); };\"])));"
                   " iw.onmessage = (e) => { wi.push(e.data);"
                   "   const r = indexedDB.open('wdb'); r.onupgradeneeded = () => wi.push('upgrade'); r.onerror = () => wi.push(r.error.name);"
                   "   r.onsuccess = () => { try { const g = r.result.transaction('s').objectStore('s').get('k');"
                   "   g.onsuccess = () => wi.push(g.result); } catch (x) { wi.push(x.name); } }; }; 0");
        runUntil([&] { return eval(view, "wi.length") == "2"; }, 5000);
        CHECK_EQ(eval(view, "wi.join()"), std::string("\"blob:true,v\""));
        // After close() and terminate() no message comes (the worker answers 'close' before it closes).
        eval(view, "ww.postMessage('close'); ww.postMessage('after'); window.wt = new Worker('/worker.js'); wt.onmessage = (e) => wk.push(e.data);"
                   " wt.terminate(); wt.postMessage('x'); 0");
        runUntil([&] { return false; }, 300);
        CHECK_EQ(eval(view, "wk.slice(3).join()"), std::string("\"close\""));
        // Ports of a MessageChannel go to a worker and from it: their messages go both ways. A port must be transferred.
        eval(view, "window.pm = []; const pc = new MessageChannel(); pc.port1.onmessage = (e) => { pm.push(e.data); if (e.data === 'hitrue') pc.port1.postMessage('x'); };"
                   " const pw = new Worker(URL.createObjectURL(new Blob(['onmessage = (e) => { const p = e.ports[0];"
                   " p.onmessage = (m) => p.postMessage(\"echo:\" + m.data); p.postMessage(\"hi\" + (e.data.port === p));"
                   " const c = new MessageChannel(); c.port1.onmessage = (m) => c.port1.postMessage(\"back:\" + m.data); postMessage(\"port\", [c.port2]); };'])));"
                   " pw.onmessage = (e) => { pm.push(e.data + e.ports.length); e.ports[0].onmessage = (m) => pm.push(m.data); e.ports[0].postMessage('y'); };"
                   " pw.postMessage({ port: pc.port2 }, [pc.port2]);"
                   " try { pw.postMessage(new MessageChannel().port1); } catch (e) { pm.push(e.name); } 0");
        runUntil([&] { return eval(view, "pm.length") == "5"; }, 5000);
        CHECK_EQ(eval(view, "pm.slice().sort().join()"), std::string("\"DataCloneError,back:y,echo:x,hitrue,port1\""));
        // checkVisibility: no box, opacity 0 above, visibility.
        CHECK_EQ(eval(view, "document.body.insertAdjacentHTML('beforeend', '<div id=cv1 style=display:none><b>x</b></div><div id=cv2 style=opacity:0><b>x</b></div>"
                            "<i id=cv3 style=visibility:hidden>x</i><span id=cv4 style=display:contents></span><u id=cv5>x</u>');"
                            " const cv = (s) => document.querySelector(s);"
                            " const r = [cv('#cv1 b').checkVisibility(), cv('#cv2 b').checkVisibility(), cv('#cv2 b').checkVisibility({ checkOpacity: true }),"
                            " cv('#cv3').checkVisibility(), cv('#cv3').checkVisibility({ visibilityProperty: true }), cv('#cv4').checkVisibility(),"
                            " cv('#cv5').checkVisibility(), document.createElement('p').checkVisibility()].join();"
                            " for (const n of ['cv1', 'cv2', 'cv3', 'cv4', 'cv5']) cv('#' + n).remove(); r"),
                 std::string("\"false,true,false,true,false,false,true,false\""));
        // The navigation has an entry with the times of the document's events.
        CHECK_EQ(eval(view, "const nv = performance.getEntriesByType('navigation')[0];"
                            " [nv.type, nv.entryType, nv.name === location.href, nv instanceof PerformanceNavigationTiming, nv instanceof PerformanceResourceTiming,"
                            " nv.domInteractive > 0, nv.domContentLoadedEventStart >= nv.domInteractive, nv.loadEventEnd >= nv.domContentLoadedEventStart,"
                            " nv.duration === nv.loadEventEnd, nv.fetchStart, performance.getEntries()[0] === nv, JSON.parse(JSON.stringify(nv)).type,"
                            " performance.getEntriesByName(location.href).length].join()"),
                 std::string("\"navigate,navigation,true,true,true,true,true,true,true,0,true,navigate,1\""));
        // performance is an event target.
        CHECK_EQ(eval(view, "let pe = 0; performance.addEventListener('x', () => ++pe); performance.dispatchEvent(new Event('x'));"
                            " Performance.prototype.setResourceTimingBufferSize.call(performance, 10); performance.clearResourceTimings();"
                            " [pe, performance instanceof EventTarget, performance instanceof Performance, typeof performance.now()].join()"),
                 std::string("\"1,true,true,number\""));
        CHECK_EQ(eval(view, "mc"), std::string("\"hi\""));
        // Popovers: hidden until shown; an auto popover closes the others; a button toggles its target; a click outside
        // closes auto popovers; toggle events come after.
        eval(view, "window.pv = null; document.body.insertAdjacentHTML('beforeend', '<div popover id=pa>a</div><div popover=bogus id=pm>m</div>"
                   "<div popover id=pb>b</div><button id=pt popovertarget=pb>t</button>');"
                   " const pa = document.getElementById('pa'), pb = document.getElementById('pb'), pm = document.getElementById('pm'), log = [];"
                   " pa.addEventListener('beforetoggle', e => log.push('before:' + e.newState)); pa.addEventListener('toggle', e => log.push('toggle:' + e.newState));"
                   " const h = el => el.getBoundingClientRect().height > 0;"
                   " const r = [pa.popover, pm.popover, h(pa), pa.matches(':popover-open')];"
                   " pa.showPopover(); pm.showPopover(); r.push(h(pa), pa.matches(':popover-open'), getComputedStyle(pa).position);"
                   " document.getElementById('pt').click(); r.push(pa.matches(':popover-open'), pb.matches(':popover-open'), pm.matches(':popover-open'));"
                   " document.getElementById('pt').click(); r.push(pb.matches(':popover-open'), pb.togglePopover(), pb.togglePopover(true));"
                   " document.body.click(); r.push(pb.matches(':popover-open'), pm.matches(':popover-open'));"
                   " try { document.body.showPopover(); } catch (e) { r.push(e.name); }"
                   " setTimeout(() => { pv = r.join() + '|' + log.join(); }, 20); 0");
        runUntil([&] { return eval(view, "pv !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "pv"), std::string("\"auto,manual,false,false,true,true,fixed,false,true,true,false,true,true,false,true,"
                                               "NotSupportedError|before:open,before:closed,toggle:closed\""));
        // document.fonts.ready waits for the font files of the page (here one that does not come).
        eval(view, "window.fr = null; document.head.insertAdjacentHTML('beforeend', '<style>@font-face { font-family: Late; src: url(/nofont.woff2) }"
                   " @font-face { font-family: Part; src: url(/nopart.woff2); font-weight: 200 700; unicode-range: U+0-FF, U+131, U+2000-206F }</style>');"
                   " getComputedStyle(document.body).color; const st = document.fonts.status;"
                   " document.fonts.ready.then((s) => { fr = st + ' ' + (s === document.fonts) + ' ' + document.fonts.status; }); 0");
        runUntil([&] { return eval(view, "fr !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "fr"), std::string("\"loading true loaded\""));
        // FontFace.unicodeRange: the range of the rule, or all characters.
        CHECK_EQ(eval(view, "[...document.fonts].map((f) => f.family + ' ' + f.weight + ' ' + f.unicodeRange).sort().join('; ')"),
                 std::string("\"Late normal U+0-10FFFF; Part 200 700 U+0-ff, U+131, U+2000-206f\""));
        CHECK_EQ(eval(view, "new FontFace('A', 'url(a.woff2)', { unicodeRange: 'U+41-5A' }).unicodeRange + ' ' + new FontFace('A', '').unicodeRange"),
                 std::string("\"U+41-5A U+0-10FFFF\""));
        // A change of a link's media loads nothing again: the sheet that sets media from its load event loads once.
        eval(view, "window.ml = 0; document.body.insertAdjacentHTML('beforeend', '<i id=ml style=display:block></i>"
                   "<link rel=stylesheet media=print onload=\"this.media=\\'all\\'; ++ml\" href=/media.css>'); 0");
        runUntil([&] { return eval(view, "ml > 0") == "true"; }, 2000);
        runUntil([] { return false; }, 200);
        CHECK_EQ(eval(view, "ml + ' ' + getComputedStyle(document.getElementById('ml')).width"), std::string("\"1 33px\""));
        CHECK(mediaLoads.load() == 1);
        // Changes to nodes out of the document do not compute the document's styles again.
        {
            eval(view, "window.off = document.createElement('div'); off.attachShadow({ mode: 'open' }); document.body.offsetWidth");
            const std::uint64_t passes = view.page().fullStylePasses;
            CHECK_EQ(eval(view, "off.setAttribute('class', 'x'); off.appendChild(document.createElement('p')).textContent = 't';"
                                " off.firstChild.firstChild.data = 'u'; off.removeChild(off.firstChild); document.body.offsetWidth > 0"),
                     std::string("true"));
            CHECK(view.page().fullStylePasses == passes);
        }
        // A change in the document computes the styles of the elements below its parent (its host's in a shadow tree):
        // siblings, classes, states, text, shadow trees and slots. A new sheet computes all of them.
        {
            eval(view, "document.body.insertAdjacentHTML('beforeend', '<style>#pr1 + p { width: 11px } .on > b { width: 13px }"
                       " input:checked + span { width: 14px } .e:empty { width: 5px } p, b, span, .e { display: block }</style>"
                       "<div id=pr><p id=pr2></p><div id=pr3><b></b></div><input type=checkbox><span></span><div class=e></div>"
                       "<div id=prh><i slot=a>i</i><u slot=b>u</u></div></div>'); document.body.offsetWidth");
            const std::uint64_t passes = view.page().fullStylePasses;
            CHECK_EQ(eval(view, "const q = (s) => document.querySelector(s), w = (e) => e.getBoundingClientRect().width, out = [];"
                                " q('#pr').insertBefore(document.createElement('i'), q('#pr2')).id = 'pr1'; out.push(w(q('#pr2')));"
                                " q('#pr3').className = 'on'; out.push(w(q('#pr3 b')));"
                                " q('#pr input').checked = true; out.push(w(q('#pr span')));"
                                " q('.e').textContent = 'x'; out.push(w(q('.e')) > 5);"
                                " const sr = q('#prh').attachShadow({ mode: 'open' }); sr.innerHTML = '<slot name=a></slot>';"
                                " const sheet = new CSSStyleSheet(); sheet.replaceSync('::slotted(*) { display: block; width: 15px }');"
                                " sr.adoptedStyleSheets = [sheet]; out.push(w(q('#prh i')), w(q('#prh u')));"
                                " sr.firstChild.name = 'b'; out.push(w(q('#prh i')), w(q('#prh u')));"
                                " out.join(' ')"),
                     std::string("\"11 13 14 true 15 0 0 15\""));
            CHECK(view.page().fullStylePasses == passes);
            CHECK_EQ(eval(view, "document.head.appendChild(document.createElement('style')).textContent = '#pr #pr2 { width: 16px }';"
                                " document.getElementById('pr2').getBoundingClientRect().width"),
                     std::string("16"));
            CHECK(view.page().fullStylePasses == passes + 1);
            eval(view, "document.getElementById('pr').remove(); document.head.lastChild.remove(); document.body.lastChild.remove()");
        }
        // With :has(), a change computes the styles below the parent of the highest element above it (or before it) that
        // a compound with :has() can match. A compound with :has() and no id, class or tag can match any element, so a
        // change that its argument reads computes all of them; another change does not.
        {
            eval(view, "document.body.insertAdjacentHTML('beforeend', '<style>.card:has(.hot) .title { width: 21px }"
                       " .sib:has(+ :empty) { width: 23px } .title, .sib { display: block }</style><div id=hs><div class=card>"
                       "<p class=title></p><div id=hin></div></div><div id=hp><div class=sib></div><div id=s2></div></div><div id=ho></div></div>');"
                       " document.body.offsetWidth");
            const std::uint64_t passes = view.page().fullStylePasses;
            CHECK_EQ(eval(view, "const q = (s) => document.querySelector(s), w = (e) => e.getBoundingClientRect().width, out = [];"
                                " q('#hin').appendChild(document.createElement('b')).className = 'hot'; out.push(w(q('.title')));"
                                " q('#ho').appendChild(document.createElement('i')); out.push(w(q('.title')), w(q('.sib')));"
                                " q('#s2').textContent = 'x'; out.push(w(q('.sib')) > 23);"
                                " q('.hot').remove(); out.push(w(q('.title')) > 21); out.join(' ')"),
                     std::string("\"21 21 23 true true\""));
            CHECK(view.page().fullStylePasses == passes);
            CHECK_EQ(eval(view, "document.head.appendChild(document.createElement('style')).textContent = ':has(> .zz) > .z2 { width: 24px }';"
                                " q('#ho').innerHTML = '<i class=z2 style=display:block></i>'; const z0 = w(q('.z2'));"
                                " q('#ho').appendChild(document.createElement('b')).className = 'zz'; [z0 > 24, w(q('.z2'))].join()"),
                     std::string("\"true,24\""));
            CHECK(view.page().fullStylePasses == passes + 2);
            CHECK_EQ(eval(view, "q('#ho').appendChild(document.createElement('u')).className = 'z3'; q('#hin').title = 't';"
                                " q('.z3').className = 'z4'; q('.z4').textContent = 'x'; w(q('.z2'))"),
                     std::string("24"));
            CHECK(view.page().fullStylePasses == passes + 2);
            eval(view, "q('#hs').remove(); document.head.lastChild.remove(); document.body.lastChild.remove()");
        }
        // Constructed sheets that the document and shadow roots adopt style them; a change of the sheet shows.
        CHECK_EQ(eval(view, "document.body.insertAdjacentHTML('beforeend', '<b id=ad1>x</b><div id=ad2></div>');"
                            " const cs1 = new CSSStyleSheet(); cs1.replaceSync('#ad1 { width: 41px; display: block }');"
                            " document.adoptedStyleSheets = [...document.adoptedStyleSheets, cs1];"
                            " const sr = document.getElementById('ad2').attachShadow({ mode: 'open' }); sr.innerHTML = '<i>y</i>';"
                            " const cs2 = new CSSStyleSheet(); cs2.replaceSync('i { display: block; width: 42px }'); sr.adoptedStyleSheets.push(cs2);"
                            " const w = () => document.getElementById('ad1').getBoundingClientRect().width + ',' + sr.firstChild.getBoundingClientRect().width;"
                            " const r = [w()]; cs1.insertRule('#ad1 { width: 43px }', 1); r.push(w()); document.adoptedStyleSheets = [];"
                            " r.push(getComputedStyle(document.getElementById('ad1')).display);"
                            " let bad = ''; try { document.adoptedStyleSheets = [document.styleSheets[0]]; } catch (e) { bad = e.name; }"
                            " r.concat(bad, sr.adoptedStyleSheets.length).join(' ')"),
                 std::string("\"41,42 43,42 inline NotAllowedError 1\""));
        // insertRule and deleteRule on the sheet of a <style> change the style, not the DOM: no mutation record.
        eval(view, "window.ir = []; window.ist = document.createElement('style'); ist.textContent = '#ad1 { width: 44px; display: block }';"
                   " document.head.append(ist); new MutationObserver((l) => ir.push(l.length)).observe(ist, { subtree: true,"
                   " childList: true, characterData: true }); 0");
        CHECK_EQ(eval(view, "const iw = () => document.getElementById('ad1').getBoundingClientRect().width; const r2 = [iw()];"
                            " ist.sheet.insertRule('#ad1 { width: 45px }', 1); r2.push(iw()); ist.sheet.deleteRule(1); r2.push(iw());"
                            " r2.concat(ist.childNodes.length, ist.textContent).join(' ')"),
                 std::string("\"44 45 44 1 #ad1 { width: 44px; display: block }\""));
        runUntil([] { return false; }, 100);
        CHECK_EQ(eval(view, "ir.length"), std::string("0"));
        // A rejection that nothing handles fires unhandledrejection at window.
        eval(view, "window.ur = null; addEventListener('unhandledrejection', e => { ur = [e.reason.message, e instanceof PromiseRejectionEvent,"
                   " e.cancelable].join(); e.preventDefault(); }); Promise.reject(new Error('boom')); 0");
        runUntil([&] { return eval(view, "ur !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "ur"), std::string("\"boom,true,true\""));
        // cookieStore reads and writes the cookies of document.cookie.
        eval(view, "window.ck2 = null; (async () => { await cookieStore.set('k', 'v1'); await cookieStore.set({ name: 'm', value: '2' });"
                   " const a = (await cookieStore.get('k')).value, b = (await cookieStore.getAll()).length >= 2;"
                   " await cookieStore.delete('k'); ck2 = [a, b, await cookieStore.get('k'), document.cookie.includes('m=2')].join(); })(); 0");
        runUntil([&] { return eval(view, "ck2 !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "ck2"), std::string("\"v1,true,,true\""));
        // Its changes fire change events with the cookies that changed or went.
        eval(view, "window.cs3 = null; const seen = []; cookieStore.addEventListener('change', e => seen.push(e instanceof CookieChangeEvent,"
                   " e.changed.map(c => c.name + '=' + c.value).join(), e.deleted.map(c => c.name).join()));"
                   " (async () => { await cookieStore.set('q', '7'); await cookieStore.delete('q'); cs3 = seen.join('|'); })(); 0");
        runUntil([&] { return eval(view, "cs3 !== null") == "true"; }, 2000);
        CHECK_EQ(eval(view, "cs3"), std::string("\"true|q=7||true||q\""));
        // A change of inline styles computes the element and the ones below it again: inherited values, custom
        // properties, display none and back, and rem after a change of the root.
        CHECK_EQ(eval(view,
                      "document.body.innerHTML = '<style>.c{width:var(--w,1px);height:1rem;display:block}</style>"
                      "<div id=p><i class=c id=c><i class=c id=g></i></i></div><div id=h style=\"display:none\"><i class=c id=k></i></div>';"
                      "const w = id => document.getElementById(id).getBoundingClientRect().width;"
                      "const out = [w('c'), w('k')]; const p = document.getElementById('p');"
                      "p.style.color = 'red'; p.style.setProperty('--w', '9px'); document.getElementById('h').style.display = '';"
                      "out.push(getComputedStyle(document.getElementById('g')).color, w('c'), w('g'), w('k'));"
                      "p.style.display = 'none'; out.push(w('c')); p.style.display = '';"
                      "document.documentElement.style.fontSize = '20px'; out.push(document.getElementById('g').getBoundingClientRect().height);"
                      "document.documentElement.style.fontSize = ''; out.join(' ')"),
                 std::string("\"1 0 rgb(255, 0, 0) 9 9 1 0 20\""));
        // A selector that tests the style attribute: a change of it can change other elements.
        CHECK_EQ(eval(view,
                      "document.body.innerHTML = '<style>[style*=lime] + b{display:block;width:3px}</style><u id=q></u><b id=r></b>';"
                      "const r = document.getElementById('r'), before = r.getBoundingClientRect().width;"
                      "document.getElementById('q').style.color = 'lime'; before + ' ' + r.getBoundingClientRect().width"),
                 std::string("\"0 3\""));
        // An SVG attribute gives the element presentation hints; a selector that tests one sees its change too.
        CHECK_EQ(eval(view,
                      "document.body.innerHTML = '<style>[stroke=red] + rect{opacity:.5}</style><svg id=v width=10 height=10>"
                      "<rect id=s width=5 height=5 opacity=.5></rect><rect id=t width=5 height=5></rect></svg>';"
                      "const s = document.getElementById('s'), v = document.getElementById('v'), t = document.getElementById('t');"
                      "const before = getComputedStyle(s).opacity + ' ' + getComputedStyle(t).opacity + ' ' + v.getBoundingClientRect().width;"
                      "s.setAttribute('opacity', '.25'); v.setAttribute('width', '30'); const mid = getComputedStyle(s).opacity + ' ' +"
                      " v.getBoundingClientRect().width; s.setAttribute('stroke', 'red');"
                      "before + ' / ' + mid + ' / ' + getComputedStyle(t).opacity"),
                 std::string("\"0.5 1 10 / 0.25 30 / 0.5\""));
        // element.click(): a checkbox changes before the listeners run (and back when one cancels), a summary opens
        // its details, a label clicks its control.
        CHECK_EQ(eval(view,
                      "document.body.innerHTML = '<input type=checkbox id=c><input type=checkbox id=k><details id=d>"
                      "<summary id=s>x</summary>y</details><label id=l for=c2>L</label><input type=checkbox id=c2>"
                      "<input type=radio name=r id=r1 checked><input type=radio name=r id=r2>';"
                      "const g = id => document.getElementById(id); const seen = [];"
                      "g('c').addEventListener('click', e => seen.push(g('c').checked, e.isTrusted));"
                      "g('c').addEventListener('change', () => seen.push('change'));"
                      "g('k').addEventListener('click', e => e.preventDefault());"
                      "g('r2').addEventListener('click', e => { seen.push(g('r1').checked, g('r2').checked); e.preventDefault() });"
                      "g('c').click(); g('k').click(); g('s').click(); g('l').click(); g('r2').click();"
                      "[seen.join(' '), g('c').checked, g('k').checked, g('d').open, g('c2').checked, g('r1').checked,"
                      "g('r2').checked].join()"),
                 "\"true false change false true,true,false,true,true,true,false\"");
        // An event that the page fires while a script runs (change, from click()): its microtasks wait for the
        // script's end.
        CHECK_EQ(eval(view, "const log = []; g('c2').addEventListener('change', () => { log.push('C');"
                            "queueMicrotask(() => log.push('inner')) }); queueMicrotask(() => log.push('m1'));"
                            "g('c2').click(); log.push('after'); log.join()"),
                 "\"C,after\"");
        CHECK_EQ(eval(view, "log.join()"), "\"C,after,m1,inner\"");

        // Cookies from the server, and storage, kept in the data store.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/set")); });
        eval(view, "localStorage.setItem('k', 'v')");
        std::vector<HTTPCookie> cookies;
        cfg.websiteDataStore->httpCookieStore().getAllCookies([&](std::vector<HTTPCookie> all) { cookies = std::move(all); });
        bool server = false;
        for (const HTTPCookie& c : cookies)
            server |= c.name == "server" && c.value == "yes";
        CHECK(server);

        // An import map: exact and prefix keys, a scope, dynamic import(), and a bare name that nothing maps.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/modules")); });
        CHECK(runUntil([&] { return eval(view, "window.bare") != "null" && eval(view, "window.dynamic") != "null"; }));
        CHECK_EQ(eval(view, "window.result"), std::string("\"lib,a+lib2\""));
        CHECK_EQ(eval(view, "window.dynamic"), std::string("\"a+lib2\""));
        CHECK_EQ(eval(view, "window.bare"), std::string("\"TypeError\""));

        // Module scripts that share a module, which is on its way while the second one asks for it.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/shared")); });
        CHECK(runUntil([&] { return eval(view, "window.c") != "null"; }));
        CHECK_EQ(eval(view, "[window.a, window.b, window.c].join()"), std::string("\"shared+dep,shared+dep,shared+dep\""));
        // import() in classic scripts.
        CHECK(runUntil([&] { return eval(view, "window.inline") != "null" && eval(view, "window.external") != "null"; }));
        CHECK_EQ(eval(view, "[window.inline, window.external].join()"), std::string("\"dep,dep\""));

        // A snapshot of the headless platform fails cleanly.
        bool snapshot = false;
        view.takeSnapshot({}, [&](const platform::Bitmap*, const Error*) { snapshot = true; });
        CHECK(snapshot);
        cfg.websiteDataStore->hstsList().set("kept.test", "max-age=1000; includeSubDomains", std::time(nullptr));
        cfg.websiteDataStore->save();
    }
    {
        // A new store from the same folder: the persistent cookie and the storage are back, the session cookie is not.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = std::make_shared<WebsiteDataStore>(dataDir.string());
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/second")); });
        CHECK_EQ(eval(view, "document.getElementById('cookie').textContent"), std::string("\"server=yes\""));
        CHECK_EQ(eval(view, "localStorage.getItem('k')"), std::string("\"v\""));
        CHECK(cfg.websiteDataStore->hstsList().has("www.kept.test", std::time(nullptr)));  // (the HSTS list is back too)
        cfg.websiteDataStore->removeAllData(nullptr);
        CHECK(!cfg.websiteDataStore->hstsList().has("www.kept.test", std::time(nullptr)));
    }
    {
        // A navigation sends its fetch metadata: a load that the host starts, a frame of the page, a link.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/meta")); });
        CHECK_EQ(eval(view, "document.title"), std::string("\"document navigate none\""));
        eval(view, "window.mf = document.createElement('iframe'); mf.src = '/meta?frame'; document.body.append(mf); 0");
        runUntil([&] { return eval(view, "mf.contentDocument && mf.contentDocument.title !== ''") == "true"; }, 2000);
        CHECK_EQ(eval(view, "mf.contentDocument.title"), std::string("\"iframe navigate same-origin\""));
        loadAndWait(view, d, [&] { eval(view, "document.body.innerHTML = '<a id=ml href=/meta>x</a>'; ml.click(); 0"); });
        CHECK_EQ(eval(view, "document.title"), std::string("\"document navigate same-origin\""));
        // fetch and the resources of the page send them too.
        eval(view, "window.mt = ''; fetch('/meta').then(r => r.text()).then(t => { mt = t }); 0");
        runUntil([&] { return eval(view, "mt !== ''") == "true"; }, 2000);
        CHECK_EQ(eval(view, "mt"), std::string("\"<title>empty cors same-origin</title>\""));
        eval(view, "window.ms = document.createElement('link'); ms.rel = 'stylesheet'; ms.href = '/meta?style'; document.head.append(ms);"
                   "window.mi = new Image(); mi.src = '/meta?image'; 0");
        runUntil([&] { return metaSeen().find("style") != std::string::npos && metaSeen().find("image") != std::string::npos; }, 2000);
        CHECK(metaSeen().find("style no-cors same-origin") != std::string::npos);
        CHECK(metaSeen().find("image no-cors same-origin") != std::string::npos);
    }
    {
        // An <iframe> shows the page of its source in its box; the page gets the clicks in the box and has the box's
        // size; the element fires one load event; srcdoc gives the document; a removed frame goes away.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/framed")); });
        const auto painted = [&](const char* text) { return view.displayList().text.find(text) != std::string::npos; };
        CHECK(runUntil([&] { return painted("inner text"); }, 3000));
        runUntil([&] { return eval(view, "loads") == "1"; }, 2000);
        runUntil([] { return false; }, 100);
        CHECK_EQ(eval(view, "loads"), std::string("1"));
        // The load event of the window waits for the frame. A frame with an empty document fires its load event when
        // it goes into the document.
        CHECK_EQ(eval(view, "order.join()"), std::string("\"frame,window\""));
        CHECK_EQ(eval(view, "const q = document.createElement('iframe'); let n = 0; q.onload = () => n++; document.body.append(q);"
                            " const got = n + ' ' + q.contentDocument.URL; q.remove(); got"),
                 std::string("\"1 about:blank\""));
        view.mouseDown(10, 10);
        view.mouseUp(10, 10);
        CHECK(runUntil([&] { return painted("clicked 200"); }, 2000));
        eval(view, "const s = document.createElement('iframe'); s.srcdoc = '<b>from srcdoc</b>'; document.body.append(s); 0");
        CHECK(runUntil([&] { return painted("from srcdoc"); }, 2000));
        eval(view, "f.remove(); 0");
        CHECK(runUntil([&] { return !painted("clicked"); }, 2000));
        CHECK(painted("from srcdoc"));
        // Messages between frames: to a frame through contentWindow and back through event.source; parent and top;
        // a target origin that is not the frame's stops the message; location navigates the frame.
        eval(view, "window.log = []; window.t = document.createElement('iframe'); t.src = '/talk'; document.body.append(t);"
                   " addEventListener('message', (e) => { log.push(e.data === 'ready' ? 'ready ' + (e.source === t.contentWindow)"
                   " : JSON.stringify(e.data)); if (e.data === 'ready') { t.contentWindow.postMessage({ n: 1 }, 'http://other.test');"
                   " t.contentWindow.postMessage({ n: 41 }, '*'); } }); [length, top === window, parent === window].join()");
        CHECK(runUntil([&] { return eval(view, "log.length") == "2"; }, 3000));
        CHECK_EQ(eval(view, "log.join(' ')"),
                 "\"ready true {\\\"got\\\":{\\\"n\\\":41},\\\"from\\\":\\\"" + base + "\\\",\\\"same\\\":true,\\\"n\\\":42}\"");
        // A frame of the page's origin has a realm in the page's script context: each reaches the objects of the other,
        // and each has built-in objects of its own.
        CHECK_EQ(eval(view, "[length, t.contentWindow.length, t.contentWindow.closed, t.contentDocument === t.contentWindow.document,"
                            " t.contentDocument instanceof t.contentWindow.Document, t.contentDocument instanceof Document,"
                            " t.contentWindow.frameElement === t, t.contentWindow.parent === window, t.contentWindow.Array !== Array,"
                            " t.contentWindow === t.contentWindow.window, s.contentDocument.querySelector('b').textContent].join()"),
                 std::string("\"2,0,false,true,true,false,true,true,true,true,from srcdoc\""));
        // window[i] and frames[i]: the windows of the frames, of this window and of another one.
        CHECK_EQ(eval(view, "[frames[0] === s.contentWindow, window[1] === t.contentWindow, 0 in window, 2 in window, window[2],"
                            " frames[1][0], 0 in frames[1], Object.keys(window).includes('0')].join()"),
                 std::string("\"true,true,true,false,,,false,false\""));
        // A shadow realm (libscript's) has the built-in objects of the language and nothing of the page.
        CHECK_EQ(eval(view, "const sr = new ShadowRealm(); const twice = sr.evaluate('(f) => f(21) * 2');"
                            " [sr.evaluate('typeof document + typeof window + typeof Array'), twice((n) => n),"
                            " (() => { try { sr.evaluate('({})'); } catch (e) { return e instanceof TypeError; } })()].join()"),
                 std::string("\"undefinedundefinedfunction,42,true\""));
        // An element inside a subtree that is not shown has a computed style too.
        CHECK_EQ(eval(view, "window.hd = document.createElement('div'); hd.style.display = 'none'; document.body.append(hd);"
                            " hd.innerHTML = '<p style=\"display:flex;width:50%\"><b id=hb style=\"color:rgb(1, 2, 3)\">x</b></p>';"
                            " [getComputedStyle(hb.parentNode).display, getComputedStyle(hb.parentNode).width,"
                            " getComputedStyle(hb).color, getComputedStyle(hb).display].join('|')"),
                 std::string("\"flex|50%|rgb(1, 2, 3)|block\""));
        // It stays until the next style pass: a change of the element, of one above it, or of the rules gives another.
        CHECK_EQ(eval(view, "const seen = []; const see = () => seen.push(getComputedStyle(hb).color); hb.style.color = 'rgb(4, 5, 6)'; see();"
                            " hb.style.color = ''; hb.parentNode.style.color = 'rgb(7, 8, 9)'; see(); see();"
                            " const hs = document.createElement('style'); hs.textContent = '#hb { color: rgb(9, 9, 9) }';"
                            " document.head.append(hs); see(); hs.remove(); see();"
                            " const hn = document.createElement('b'); hn.id = 'hn'; hn.style.color = 'rgb(3, 3, 3)'; hb.replaceWith(hn);"
                            " seen.push(getComputedStyle(hn).color); seen.join('|')"),
                 std::string("\"rgb(4, 5, 6)|rgb(7, 8, 9)|rgb(7, 8, 9)|rgb(9, 9, 9)|rgb(7, 8, 9)|rgb(3, 3, 3)\""));
        eval(view, "hd.remove(); 0");
        // A frame has an empty document (about:blank, of the origin of its parent) until its own comes; that document
        // gives no load event and no history entry.
        CHECK_EQ(eval(view, "window.bf = document.createElement('iframe'); bf.src = '" + base + "/second'; window.bfLoads = 0;"
                            " bf.onload = () => bfLoads++; document.body.append(bf);"
                            " [bf.contentDocument.URL, bf.contentDocument.readyState, bf.contentWindow.origin === origin,"
                            " bf.contentDocument.body.childNodes.length].join()"),
                 std::string("\"about:blank,complete,true,0\""));
        CHECK(runUntil([&] { return eval(view, "bfLoads") == "1"; }, 3000));
        CHECK_EQ(eval(view, "[bfLoads, bf.contentDocument.URL.endsWith('/second'), bf.contentWindow.history.length].join()"),
                 std::string("\"1,true,1\""));
        // A property that a script gave the window of the frame while it showed the empty document is there after.
        eval(view, "window.bg = document.createElement('iframe'); bg.src = '" + base + "/second'; window.bgLoads = 0;"
                   " bg.onload = () => bgLoads++; document.body.append(bg); bg.contentWindow.kept = 7; 0");
        CHECK(runUntil([&] { return eval(view, "bgLoads") == "1"; }, 3000));
        CHECK_EQ(eval(view, "bg.contentWindow.kept"), std::string("7"));
        eval(view, "bf.remove(); bg.remove(); 0");
        // importValue loads a module into the shadow realm and gives one of its exports; a missing export rejects.
        eval(view, "window.iv = []; sr.importValue('" + base + "/dep.js', 'v').then((v) => iv.push(v), (e) => iv.push('E' + e));"
                   " sr.importValue('" + base + "/dep.js', 'none').then((v) => iv.push(v), (e) => iv.push(e instanceof TypeError)); 0");
        CHECK(runUntil([&] { return eval(view, "iv.length") == "2"; }, 3000));
        CHECK_EQ(eval(view, "iv.sort().join()"), std::string("\"module,true\""));
        // The page writes the document of an empty frame; a script of that markup runs in the frame.
        CHECK_EQ(eval(view, "window.w = document.createElement('iframe'); document.body.append(w);"
                            " w.contentDocument.write('<p id=wp>written</p><script>window.inner = parent.log.length + 40<\\/script>');"
                            " const made = w.contentDocument.createElement('i'); w.contentDocument.body.append(made);"
                            " [w.contentDocument.getElementById('wp').textContent, w.contentWindow.inner,"
                            " made instanceof w.contentWindow.HTMLElement, made instanceof HTMLElement].join()"),
                 std::string("\"written,42,true,false\""));
        CHECK(runUntil([&] { return painted("written"); }, 2000));
        // document.open() of the loaded document: the next write is the whole new document, and its scripts run.
        eval(view, "window.old = 0; w.contentWindow.addEventListener('gone', () => ++old);"
                   " w.contentDocument.addEventListener('gone', () => ++old); w.contentDocument.dispatchEvent(new w.contentWindow.Event('gone', {bubbles: true})); 0");
        CHECK_EQ(eval(view, "old"), std::string("2"));
        CHECK_EQ(eval(view, "const wd = w.contentDocument; wd.open(); wd.write('<head><title>W</title></head><body class=k><p id=np>new"
                            " content</p><script>window.again = document.body.className + document.title<\\/script>'); wd.close();"
                            " [wd === w.contentDocument, wd.getElementById('wp'), wd.getElementById('np').textContent,"
                            " w.contentWindow.again, w.contentWindow.inner].join()"),
                 std::string("\"true,,new content,kW,42\""));
        CHECK(runUntil([&] { return painted("new content") && !painted("written"); }, 2000));
        // (document.open() removed the listeners of the document and of its window.)
        CHECK_EQ(eval(view, "wd.dispatchEvent(new w.contentWindow.Event('gone', {bubbles: true})); old"), std::string("2"));
        // A listener and a timer of the frame's window, set from the page.
        eval(view, "window.heard = []; w.contentWindow.addEventListener('ping', (e) => heard.push(e.type));"
                   " w.contentWindow.dispatchEvent(new w.contentWindow.Event('ping'));"
                   " w.contentWindow.setTimeout(() => heard.push('timer'), 0); 0");
        CHECK(runUntil([&] { return eval(view, "heard.join()") == "\"ping,timer\""; }, 2000));
        // A sandboxed frame has an origin of its own: its document is out of reach, messages go both ways.
        eval(view, "window.x = document.createElement('iframe'); x.setAttribute('sandbox', 'allow-scripts'); x.src = '/talk';"
                   " document.body.append(x); 0");
        CHECK(runUntil([&] { return eval(view, "log.length") == "4"; }, 3000));
        CHECK_EQ(eval(view, "[log[2], x.contentDocument, (() => { try { x.contentWindow.document; } catch (e) { return e.name; } })()].join()"),
                 std::string("\"ready false,,SecurityError\""));
        // A frame that loads another document gets a new realm: a function of the language of the old one still runs, one
        // of its document throws.
        eval(view, "window.kept = t.contentWindow.Array; window.keptDoc = t.contentDocument; t.contentWindow.location.href = '/inner'; 0");
        CHECK(runUntil([&] { return painted("inner text"); }, 3000));
        CHECK_EQ(eval(view, "[(() => { try { return new kept(2).length; } catch (e) { return e.name; } })(),"
                            " (() => { try { return keptDoc.createElement('p').localName; } catch (e) { return e.name; } })(),"
                            " t.contentDocument !== keptDoc, t.contentWindow.Array !== kept].join()"),
                 std::string("\"2,TypeError,true,true\""));
        // A frame that goes: the same, and its window is gone.
        eval(view, "window.keptW = w.contentWindow; window.keptFn = w.contentWindow.setTimeout; window.keptText = w.contentWindow.Function.prototype.toString;"
                   " window.keptOwn = w.contentWindow.eval('(function (a) { return a.map((x) => x + 1).join() })'); w.remove(); 0");
        runUntil([] { return false; }, 100);
        CHECK_EQ(eval(view, "[(() => { try { keptFn(() => 0, 0); return 'ran'; } catch (e) { return e.name; } })(), keptW.closed,"
                            " w.contentWindow, keptText.call(function () {}), keptOwn([1, 2])].join()"),
                 std::string("\"TypeError,true,,function () {},2,3\""));
        // A listener given to the window of a frame before its document came is a listener of that document's window.
        eval(view, "window.early = []; window.e2 = document.createElement('iframe'); e2.src = '/inner'; document.body.append(e2);"
                   " e2.contentWindow.addEventListener('load', () => early.push('load')); 0");
        CHECK(runUntil([&] { return eval(view, "early.join()") == "\"load\""; }, 3000));
        eval(view, "e2.remove(); 0");
        // A lazy frame far below loads when the page scrolls near it.
        eval(view, "window.lz = document.createElement('iframe'); lz.loading = 'lazy'; lz.src = '/inner';"
                   " lz.style.marginTop = '5000px'; document.body.append(lz); 0");
        runUntil([] { return false; }, 300);
        CHECK_EQ(eval(view, "lz.contentWindow === null"), std::string("true"));
        eval(view, "scrollTo(0, 4000); 0");
        CHECK(runUntil([&] { return eval(view, "lz.contentWindow !== null") == "true"; }, 2000));
        // A WebSocket (an http: URL becomes a ws: one): the subprotocol the server chose, text and binary messages both
        // ways, a close from the server; one that cannot connect fails with error and close 1006; bad uses throw.
        eval(view, "window.wl = []; window.ws = new WebSocket('/ws', ['x', 'chat']); ws.binaryType = 'arraybuffer';"
                   " ws.onopen = () => { wl.push('open ' + ws.protocol + ' ' + ws.readyState); ws.send('hi');"
                   " ws.send(new Uint8Array([1, 2, 3])); ws.send(new Blob(['bl'])); ws.send('close-me'); };"
                   " ws.onmessage = (e) => wl.push(typeof e.data === 'string' ? 't:' + e.data : 'b:' + new Uint8Array(e.data).join('.'));"
                   " ws.onerror = () => wl.push('error');"
                   " ws.onclose = (e) => wl.push(['close', e.code, e.reason, e.wasClean, ws.readyState, e instanceof CloseEvent].join(' '));"
                   " window.wf = []; const bad = new WebSocket('ws://127.0.0.1:1/'); bad.onerror = () => wf.push('error');"
                   " bad.onclose = (e) => wf.push(e.code + ' ' + e.wasClean); 0");
        CHECK(runUntil([&] { return eval(view, "wl.length > 4 && wf.length > 1") == "true"; }, 3000));
        CHECK_EQ(eval(view, "wl.join()"), std::string("\"open chat 1,t:hi,b:1.2.3,b:98.108,close 4001 bye true 3 true\""));
        CHECK_EQ(eval(view, "wf.join()"), std::string("\"error,1006 false\""));
        CHECK_EQ(eval(view, "const we = []; for (const f of [() => new WebSocket('ftp://x/'), () => new WebSocket('/ws#a'),"
                            " () => new WebSocket('/ws', ['a', 'a']), () => new WebSocket('/ws').send('x'),"
                            " () => new WebSocket('/ws').close(1001)]) { try { f(); we.push('none'); } catch (e) { we.push(e.name); } }"
                            " [ws.url.startsWith('ws://127.0.0.1:'), WebSocket.OPEN, ws.CLOSED, we.join(' ')].join()"),
                 std::string("\"true,1,3,SyntaxError SyntaxError SyntaxError InvalidStateError InvalidAccessError\""));
    }
    std::filesystem::remove_all(dataDir);

    {
        // The pointer capture: the element that has it gets the moves and the release, wherever the pointer is.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body style='margin:0'><div id=s style='width:10px;height:10px'></div><script>window.log = [];"
                                " s.onpointerdown = e => { s.setPointerCapture(e.pointerId); log.push('down ' + s.hasPointerCapture(e.pointerId)); };"
                                " s.onpointermove = e => log.push('move ' + e.clientX); s.onpointerup = e => log.push('up ' + e.clientX);</script>",
                                base + "/capture");
        });
        view.mouseDown(5, 5);
        eval(view, "document.body.append(document.createElement('p')); document.querySelector('p').remove(); 0");  // (another node leaves)
        view.mouseMove(300, 200, 0);
        view.mouseUp(400, 200);
        view.mouseMove(410, 200, 0);
        CHECK_EQ(eval(view, "log.join() + ' ' + s.hasPointerCapture(1)"), std::string("\"down true,move 300,up 400 false\""));
    }
    {
        // CSS animations and transitions: the values change over time, and the events come.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<style>@keyframes fade { from { opacity: 0 } to { opacity: 0.5 } }"
                                " @keyframes turn { to { transform: rotate(360deg) } }"
                                " #a { animation: fade 0.3s linear forwards } #r { width: 10px; height: 10px; animation: turn 0.4s linear infinite }"
                                " #t { width: 100px; height: 10px; transition: width 0.3s linear, color 1s } #t.on { width: 300px }"
                                " #n { width: 100px } #n.on { width: 300px }</style>"
                                "<div id=a></div><div id=r></div><div id=t></div><div id=n></div><script>window.log = []; window.mid = {};"
                                " for (const n of ['animationstart', 'animationend', 'transitionrun', 'transitionstart', 'transitionend'])"
                                " document.addEventListener(n, e => log.push(n + ' ' + (e.animationName || e.propertyName) + ' ' + e.elapsedTime));"
                                " function watch() { const o = +getComputedStyle(a).opacity, w = parseFloat(getComputedStyle(t).width);"
                                " if (o > 0 && o < 0.5) mid.o = 1; if (w > 100 && w < 300) mid.w = 1;"
                                " if (getComputedStyle(r).transform.indexOf('matrix(-') == 0) mid.r = 1; requestAnimationFrame(watch); } watch();"
                                " requestAnimationFrame(() => { t.className = 'on'; n.className = 'on'; window.jump = n.getBoundingClientRect().width; });</script>",
                                base + "/animations");
        });
        runUntil([&] { return eval(view, "log.filter(x => x.indexOf('end') > 0).length") == "2"; }, 3000);
        // (The order of the events of one frame is not fixed.)
        CHECK_EQ(eval(view, "log.sort().join()"),
                 std::string("\"animationend fade 0.3,animationstart fade 0,animationstart turn 0,transitionend width 0.3,"
                             "transitionrun width 0,transitionstart width 0\""));
        // Values between the ends were there; a rotation goes through the half turn; the ends stay.
        CHECK_EQ(eval(view, "[mid.o, mid.w, mid.r, getComputedStyle(a).opacity, getComputedStyle(t).width, jump].join()"),
                 std::string("\"1,1,1,0.5,300px,300\""));
    }
    {
        // What the Angular Material pages need of the script interfaces.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body style='margin:0'><div id=h style='width:50px;height:50px'></div>"
                                "<div id=c style='height:100px;overflow:auto'><div style='height:500px'></div><p id=t style='margin:0;height:20px'></p>"
                                "<div style='height:500px'></div></div><select id=a style='appearance:none'><option>One</select>"
                                "<select id=b><option>One</select><script>window.log = [];"
                                " for (const n of ['pointerover', 'pointerenter', 'mouseover', 'mouseenter', 'pointerout', 'pointerleave', 'mouseout', 'mouseleave'])"
                                " h.addEventListener(n, () => log.push(n));</script>",
                                base + "/material");
        });
        // An operation of an interface is enumerable (zone.js lists them with for-in).
        CHECK_EQ(eval(view, "(() => { const l = []; for (const k in MutationObserver.prototype) l.push(k); return l.includes('observe'); })()"),
                 std::string("true"));
        // No touch handlers on a desktop.
        CHECK_EQ(eval(view, "'ontouchstart' in window || 'ontouchstart' in document.body"), std::string("false"));
        // scrollIntoView scrolls the scroll container of the element.
        CHECK_EQ(eval(view, "t.scrollIntoView(); c.scrollTop + ' ' + Math.round(t.getBoundingClientRect().top - c.getBoundingClientRect().top)"),
                 std::string("\"500 0\""));
        CHECK_EQ(eval(view, "c.scrollTop = 0; t.scrollIntoView({block: 'end'}); c.scrollTop"), std::string("420"));
        // The pointer events of a hover change go before its mouse events.
        view.mouseMove(10, 10, 0);
        view.mouseMove(10, 400, 0);
        CHECK_EQ(eval(view, "log.join()"),
                 std::string("\"pointerover,pointerenter,mouseover,mouseenter,pointerout,pointerleave,mouseout,mouseleave\""));
        // getComputedStyle has the shorthands, the logical names and the properties the engine does not use.
        CHECK_EQ(eval(view, "(() => { h.style.cssText = 'width:50px;height:50px;overflow:auto;border:2px solid red;border-radius:4px;"
                            "margin:1px 2px;padding:3px;box-shadow:0 1px 2px rgba(0,0,0,.5);transition:opacity .2s';"
                            " const s = getComputedStyle(h); return [s.overflow, s.border, s.borderRadius, s.margin, s.padding, s.boxShadow,"
                            " s.transition, s.inlineSize, s.willChange, s.transformOrigin, s.getPropertyValue('border-radius')].join('|'); })()"),
                 std::string("\"auto|2px solid rgb(255, 0, 0)|4px|1px 2px|3px|rgba(0, 0, 0, 0.5) 0px 1px 2px 0px|opacity 0.2s|50px|auto|"
                             "30px 30px|4px\""));
        // The computed min-width "auto" is 0px for a box that is not a flex or grid item.
        CHECK_EQ(eval(view, "(() => { const f = document.createElement('div'); f.style.display = 'flex'; const i = document.createElement('div');"
                            " f.appendChild(i); document.body.appendChild(f); const out = [getComputedStyle(h).minWidth, getComputedStyle(h).minHeight,"
                            " getComputedStyle(i).minWidth].join(); f.remove(); return out; })()"),
                 std::string("\"0px,0px,auto\""));
        // The rectangle of an SVG shape has the CSS transforms of the boxes around the <svg>.
        CHECK_EQ(eval(view, "(() => { const d = document.createElement('div'); d.style.cssText = 'position:absolute;left:0;top:0;"
                            "transform:translate(30px,40px) scale(2);transform-origin:0 0';"
                            " d.innerHTML = '<svg width=50 height=50 style=\"display:block\"><rect x=10 y=10 width=20 height=10 /></svg>';"
                            " document.body.appendChild(d); const r = d.querySelector('rect').getBoundingClientRect(); d.remove();"
                            " return [r.left, r.top, r.width, r.height].join(); })()"),
                 std::string("\"50,60,40,20\""));
        // appearance: none: a select without the arrow of the engine is narrower.
        CHECK_EQ(eval(view, "a.getBoundingClientRect().width < b.getBoundingClientRect().width"), std::string("true"));
    }

    {
        // A range input: its value is in the limits and on a step; a press and a drag move it, the arrow keys step it;
        // `input` comes at each change and `change` at the end.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body style='margin:0'><input id=r type=range min=0 max=200 step=10 style='display:block;margin:0;width:116px'>"
                                "<input id=v type=range value=37 step=10><input id=o type=range min=10 max=20 value=99>"
                                "<script>window.log = []; r.oninput = () => log.push('i' + r.value); r.onchange = () => log.push('c' + r.value);</script>",
                                base + "/range");
        });
        CHECK_EQ(eval(view, "[r.value, r.valueAsNumber, v.value, o.value].join()"), std::string("\"100,100,40,20\""));
        view.mouseDown(8, 10);
        view.mouseMove(58, 10, 0);
        view.mouseMove(63, 10, 0);
        view.mouseMove(64, 10, 0);
        view.mouseUp(64, 10);
        CHECK_EQ(eval(view, "log.join()"), std::string("\"i0,i100,i110,c110\""));
        for (const char* name : {"ArrowRight", "Home", "ArrowLeft"}) {
            KeyEventInfo key;
            key.key = key.code = name;
            view.keyDown(key);
            view.keyUp(key);
        }
        CHECK_EQ(eval(view, "log.slice(4).join()"), std::string("\"i120,c120,i0,c0\""));
    }
    {
        // position: sticky keeps a box in its scroll port; scroll bars show for a moment after a scroll, and a drag of
        // a thumb scrolls; the scroll extent of a box with borders has no room for them.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body style='margin:0'><div id=c style='width:200px;height:100px;overflow:auto;border:1px solid'>"
                                "<div id=s style='position:sticky;top:0;height:20px'></div><div style='height:500px'></div></div>"
                                "<div id=p style='position:sticky;top:10px;height:20px'></div><div style='height:2000px'></div>",
                                base + "/sticky");
        });
        const auto thumbs = [&] {
            int count = 0;
            for (const DisplayItem& item : view.displayList().items)
                count += item.kind == DisplayItem::Kind::Rect && item.color.a == 128 && (item.w == 7 || item.h == 7);
            return count;
        };
        CHECK_EQ(eval(view, "[c.scrollWidth, c.clientWidth, p.getBoundingClientRect().top].join()"), std::string("\"200,200,102\""));
        CHECK(thumbs() == 0);
        {
            // A range field that the page draws: the thumb is a box with the style of ::-webkit-slider-thumb, in the
            // middle of the field for the middle value.
            eval(view, "document.head.appendChild(document.createElement('style')).textContent = '#r { appearance: none; "
                       "position: fixed; left: 300px; top: 300px; width: 120px; height: 6px; margin: 0 }"
                       " #r::-webkit-slider-thumb { appearance: none; width: 20px; height: 20px; background: rgb(1, 2, 3) }';"
                       "document.body.insertAdjacentHTML('beforeend', '<input id=r type=range>'); 0");
            int found = 0;
            for (const DisplayItem& item : view.displayList().items)
                found += item.kind == DisplayItem::Kind::Rect && item.color.r == 1 && item.color.g == 2 && item.color.b == 3 &&
                         item.x == 350 && item.y == 293 && item.w == 20 && item.h == 20;
            CHECK(found == 1);
            eval(view, "r.remove(); 0");
            // The arrows of a number field step its value (the upper half: up), and the clear button of a search
            // field takes its value away; both tell the page.
            eval(view, "document.body.insertAdjacentHTML('beforeend', '<input id=n type=number value=5 max=6 "
                       "style=\"position:fixed;left:300px;top:300px;width:80px;margin:0\"><input id=q type=search value=abc "
                       "style=\"position:fixed;left:300px;top:400px;width:100px;margin:0\">');"
                       "window.seen = ''; n.oninput = n.onchange = q.oninput = function (e) { seen += e.type + ' ' }; 0");
            for (float y : {304.f, 304.f, 316.f}) {
                view.mouseDown(385, y);
                view.mouseUp(385, y);
            }
            CHECK_EQ(eval(view, "n.value + ' ' + seen"), std::string("\"5 input change input change \""));
            view.mouseDown(398, 410);
            view.mouseUp(398, 410);
            CHECK_EQ(eval(view, "'[' + q.value + '] ' + seen"), std::string("\"[] input change input change input \""));
            eval(view, "n.remove(); q.remove(); 0");
            // The baseline of a list box is 7 px above its bottom: list boxes on a line have their bottoms level.
            CHECK_EQ(eval(view, "document.body.insertAdjacentHTML('beforeend', '<div id=lb style=\"position:fixed;left:0;top:300px\">"
                                "<select id=l1 size=3><option>a<option>b<option>c<option>d</select><select id=l2 size=5><option>a</select>"
                                "<span id=l3 style=\"display:inline-block;width:5px;height:1px\"></span></div>');"
                                "const bottom = e => e.getBoundingClientRect().bottom;"
                                "[bottom(l1) - bottom(l2), bottom(l1) - bottom(l3)].join()"),
                     std::string("\"0,7\""));
            eval(view, "lb.remove(); 0");
            // A text field that is taller than its text has the text in its middle (the baseline is below the middle).
            eval(view, "document.body.insertAdjacentHTML('beforeend', '<input id=tall value=mid "
                       "style=\"position:fixed;left:300px;top:300px;height:60px;margin:0;font:16px sans-serif\">'); 0");
            float baseline = 0;
            for (const DisplayItem& item : view.displayList().items)
                if (item.kind == DisplayItem::Kind::Text && item.x > 300 && item.x < 320)
                    baseline = item.y;
            CHECK(baseline > 332 && baseline < 342);
            eval(view, "tall.remove(); 0");
        }
        CHECK_EQ(eval(view, "c.scrollTop = 50; s.getBoundingClientRect().top - c.getBoundingClientRect().top"), std::string("1"));
        CHECK(thumbs() == 1);
        CHECK_EQ(eval(view, "scrollTo(0, 300); [p.getBoundingClientRect().top, s.getBoundingClientRect().top].join()"),
                 std::string("\"10,-299\""));
        CHECK(thumbs() == 1);
        // (The thumb of the viewport is at the right edge, about 86 px down.)
        view.mouseDown(795, 100);
        view.mouseMove(795, 200, 0);
        view.mouseUp(795, 200);
        CHECK_EQ(eval(view, "scrollY > 600 && scrollY < 700"), std::string("true"));
        // A press in the track of a bar that shows, off its thumb, scrolls one page toward the press.
        eval(view, "scrollTo(0, 0); 0");
        view.mouseDown(795, 500);
        view.mouseUp(795, 500);
        CHECK_EQ(eval(view, "scrollY"), std::string("540"));
        view.mouseDown(795, 5);
        view.mouseUp(795, 5);
        CHECK_EQ(eval(view, "scrollY"), std::string("0"));
        eval(view, "c.scrollTop = 0; c.scrollTop = 1; 0");
        view.mouseDown(196, 90);
        view.mouseUp(196, 90);
        CHECK_EQ(eval(view, "c.scrollTop"), std::string("91"));
        CHECK(runUntil([&] { return thumbs() == 0; }, 3000));
        // A bar that does not show takes no press.
        view.mouseDown(795, 500);
        view.mouseUp(795, 500);
        CHECK_EQ(eval(view, "scrollY"), std::string("0"));
        // focus() scrolls the element into view; focus({preventScroll: true}) does not.
        eval(view, "document.body.insertAdjacentHTML('beforeend', '<input id=far style=\"position:absolute;left:0;top:1500px\">'); 0");
        CHECK_EQ(eval(view, "far.focus({preventScroll: true}); [document.activeElement.id, scrollY].join()"), std::string("\"far,0\""));
        CHECK_EQ(eval(view, "far.blur(); far.focus(); scrollY > 0"), std::string("true"));
        eval(view, "far.remove(); scrollTo(0, 0); 0");
        // A fixed box: a scroll of the page does not move it, so its focus does not scroll the page.
        eval(view, "document.body.insertAdjacentHTML('beforeend', '<div id=pinned tabindex=0 style=\"position:fixed;left:0;top:500px;"
                   "width:50px;height:300px\"><input id=inner></div>'); 0");
        CHECK_EQ(eval(view, "pinned.focus(); inner.focus(); [document.activeElement.id, scrollY].join()"), std::string("\"inner,0\""));
        eval(view, "pinned.remove(); 0");
    }

    {
        // The scroll bar mode of the configuration: Always takes the room of a bar also where the system would not (a
        // content process draws as the browser in another process).
        for (const bool always : {false, true}) {
            WebViewConfiguration cfg;
            cfg.platform = &platform::headlessPlatform();
            cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
            if (always)
                cfg.scrollbarMode = WebViewConfiguration::ScrollbarMode::Always;
            WebView view(cfg);
            Delegate d;
            view.navigationDelegate = &d;
            view.setFrame(400, 300);
            loadAndWait(view, d, [&] { view.loadHTMLString("<body style='margin:0'><div style='height:2000px'></div>", "about:blank"); });
            CHECK_EQ(eval(view, "document.documentElement.clientWidth"), always ? "383" : "400");
        }
    }
    {
        // A stylesheet that loads before the first paint blocks the paint: the page never shows without its style. A
        // sheet for print does not block it.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(400, 300);
        bool unstyled = false, shown = false;
        const auto start = std::chrono::steady_clock::now();
        view.load(URLRequest(base + "/unstyled"));
        runUntil([&] {
            for (const DisplayItem& item : view.displayList().items)
                if (item.kind == DisplayItem::Kind::Text)
                    (item.color.r == 1 && item.color.g == 2 ? shown : unstyled) = true;
            return shown;
        }, 5000);
        CHECK(shown && !unstyled);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2500));
    }
    {
        // loadResource: a load with the loader of the view, for the application. It sends no cookies; a failure is an
        // error; a data: URL needs no request.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        HTTPCookie cookie;
        cookie.name = "k";
        cookie.value = "v";
        cookie.domain = "127.0.0.1";
        cfg.websiteDataStore->httpCookieStore().setCookie(cookie);
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/res")); });
        CHECK_EQ(eval(view, "document.body.textContent"), std::string("\"res k=v|document|\""));
        CHECK_EQ(eval(view, "[navigator.globalPrivacyControl, navigator.doNotTrack].join()"), std::string("\"true,\""));
        std::vector<std::string> got;
        URLRequest request(base + "/res");
        request.headers.emplace_back("Sec-Fetch-Dest", "image");
        view.loadResource(request, [&](const URLResponse& response, const std::string& body, const Error* error) {
            got.push_back(std::to_string(response.statusCode) + " " + response.mimeType + " " + body + (error ? " error" : ""));
        });
        view.loadResource(URLRequest("http://127.0.0.1:1/none"), [&](const URLResponse& response, const std::string& body, const Error* error) {
            got.push_back(std::to_string(response.statusCode) + " " + body + (error && error->code == ErrorNetwork ? "network error" : "?") +
                          (error ? " " + error->failingUrl : ""));
        });
        view.loadResource(URLRequest("data:text/plain,a%20b"), [&](const URLResponse& response, const std::string& body, const Error* error) {
            got.push_back(response.mimeType + " " + body + (error ? " error" : ""));
        });
        CHECK(runUntil([&] { return got.size() == 3; }));
        std::sort(got.begin(), got.end());
        CHECK_EQ(got.size() == 3 ? got[0] + ";" + got[1] + ";" + got[2] : std::string(),
                 std::string("0 network error http://127.0.0.1:1/none;200 text/plain res |image|;text/plain a b"));
    }
    {
        // The referrer. Another origin gets only the origin of the page; the same origin gets the address without the
        // fragment. An element, a header and a <meta> can ask for less.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());  // (the same server, another origin)
        auto sent = [&](const std::string& key) {
            std::string value = "(no request)";
            runUntil([&] {
                std::lock_guard<std::mutex> lock(refMutex);
                auto it = refLog.find(key);
                if (it == refLog.end())
                    return false;
                value = it->second;
                return true;
            }, 3000);
            return value;
        };
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?x=1#part")); });
        eval(view, "document.body.innerHTML = '<img src=\"" + other + "/ref-log?cross\"><img src=\"/ref-log?same\">"
                   "<img referrerpolicy=no-referrer src=\"/ref-log?attribute\"><img src=\"/ref-redirect\">'; 0");
        CHECK_EQ(sent("cross"), base + "/");
        CHECK_EQ(sent("same"), base + "/track?x=1");
        CHECK_EQ(sent("attribute"), std::string());
        CHECK_EQ(sent("redirect"), base + "/");
        eval(view, "fetch('" + other + "/ref-log?fetch', {mode: 'no-cors'}).catch(() => {}); 0");
        CHECK_EQ(sent("fetch"), base + "/");
        // A link: the next document sees what the server received. rel=noreferrer sends nothing.
        loadAndWait(view, d, [&] { eval(view, "document.body.innerHTML = '<a id=l1 href=\"/track?y=2\">x</a>'; l1.click(); 0"); });
        CHECK_EQ(eval(view, "document.referrer"), "\"" + base + "/track?x=1\"");
        loadAndWait(view, d, [&] { eval(view, "document.body.innerHTML = '<a id=l2 rel=noreferrer href=\"/res\">x</a>'; l2.click(); 0"); });
        CHECK_EQ(eval(view, "document.body.textContent"), std::string("\"res |document|\""));
        CHECK_EQ(eval(view, "document.referrer"), std::string("\"\""));
        // The header of the document, and a <meta>.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/ref-policy")); });
        eval(view, "document.body.innerHTML = '<img src=\"/ref-log?header\">'; 0");
        CHECK_EQ(sent("header"), std::string());
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?z=3")); });
        eval(view, "document.head.innerHTML = '<meta name=referrer content=origin>'; document.body.innerHTML = '<img src=\"/ref-log?meta\">'; 0");
        CHECK_EQ(sent("meta"), base + "/");
    }
    {
        // The source expressions of a policy.
        const Url self = Url::parse("https://a.test/page");
        auto matches = [&](const char* source, const char* url) { return csp::matchesSource(source, Url::parse(url), self); };
        CHECK(matches("'self'", "https://a.test/x"));
        CHECK(!matches("'self'", "https://b.test/x"));
        CHECK(!matches("'self'", "http://a.test/x"));
        CHECK(!matches("'none'", "https://a.test/x"));
        CHECK(matches("*", "https://b.test/x"));
        CHECK(!matches("*", "data:text/plain,x"));
        CHECK(matches("https:", "https://b.test/x"));
        CHECK(!matches("https:", "http://b.test/x"));
        CHECK(matches("data:", "data:text/plain,x"));
        CHECK(matches("b.test", "https://b.test/x"));
        CHECK(!matches("b.test", "http://b.test/x"));       // (the scheme of the page, which is https)
        CHECK(!matches("b.test", "https://www.b.test/x"));
        CHECK(!matches("b.test", "https://b.test:8443/x"));
        CHECK(matches("*.b.test", "https://www.b.test/x"));
        CHECK(!matches("*.b.test", "https://b.test/x"));
        CHECK(matches("https://b.test:*", "https://b.test:8443/x"));
        CHECK(matches("http://B.test", "https://b.test/x"));  // (http allows https too)
        CHECK(matches("https://b.test/dir/", "https://b.test/dir/x"));
        CHECK(!matches("https://b.test/dir/", "https://b.test/other"));
        CHECK(matches("https://b.test/file.js", "https://b.test/file.js"));
        CHECK(!matches("https://b.test/file.js", "https://b.test/file.jsx"));
        std::vector<std::string> sources;
        CHECK(csp::directive("default-src 'self'; Frame-Ancestors  'self'  https://x.test ;img-src *", "frame-ancestors", sources));
        CHECK(sources.size() == 2 && sources[0] == "'self'" && sources[1] == "https://x.test");
        CHECK(!csp::directive("default-src 'self'", "frame-ancestors", sources));
        CHECK(csp::directive("frame-ancestors", "frame-ancestors", sources) && sources.empty());
    }
    {
        // The sites with data, and removing the data of one site (P7.5): cookies (also those of a third party under
        // the site), web storage, IndexedDB, and HSTS.
        WebsiteDataStore store;
        store.cookieJar().set(Url::parse("https://www.a.test/"), "x=1; Max-Age=600");
        store.cookieJar().set(Url::parse("https://b.test/"), "y=2; Max-Age=600");
        Cookie tracker;
        tracker.name = "t";
        tracker.value = "3";
        tracker.domain = "c.test";
        tracker.path = "/";
        tracker.partition = "a.test";
        store.cookieJar().insert(tracker);
        store.localStorage("a.test^https://www.a.test").push_back({"k", "v"});
        store.localStorage("d.test^https://frame.e.test").push_back({"k", "v"});
        store.indexedDatabases("b.test^https://b.test").push_back({"db", "{}"});
        store.hstsList().set("www.a.test", "max-age=600", std::time(nullptr));
        auto joined = [](const std::vector<std::string>& v) {
            std::string s;
            for (const auto& x : v)
                s += (s.empty() ? "" : " ") + x;
            return s;
        };
        CHECK_EQ(joined(store.sitesWithData()), std::string("a.test b.test c.test d.test e.test"));
        store.removeData({"a.test", "e.test"});
        CHECK_EQ(joined(store.sitesWithData()), std::string("b.test"));  // (the only data under d.test was that of e.test)
        CHECK(store.cookieJar().all().size() == 1);
        CHECK(!store.hstsList().has("www.a.test", std::time(nullptr)));
        CHECK(store.indexedDatabases("b.test^https://b.test").size() == 1);
    }
    {
        // A storage backend (Motor: a database, or the main process for a content process): the items go to an empty
        // backend first; a page reads the items of the backend, and each change goes there; document.cookie too.
        struct Memory final : StorageBackend
        {
            std::map<std::string, Items> areas[4];  ///< by Area
            std::vector<std::string> log;
            std::string cookieLine;
            bool keepsCookies = false;
            Items load(Area area, const std::string& key) override
            {
                if (area == Area::LocalStorage)
                    log.push_back("load " + key);
                return areas[int(area)][key];
            }
            void set(Area area, const std::string& key, const std::string& name, const std::string* value) override
            {
                Items& items = areas[int(area)][key];
                auto it = std::find_if(items.begin(), items.end(), [&](const auto& kv) { return kv.first == name; });
                if (!value) {
                    if (it != items.end())
                        items.erase(it);
                } else if (it != items.end()) {
                    it->second = *value;
                } else {
                    items.emplace_back(name, *value);
                }
            }
            void clear(Area area, const std::string& key) override { areas[int(area)].erase(key); }
            std::vector<std::string> keys(Area area) override
            {
                std::vector<std::string> out;
                for (const auto& [key, items] : areas[int(area)])
                    if (!items.empty())
                        out.push_back(key);
                return out;
            }
            std::optional<std::string> scriptCookies(const std::string& url, const std::string& firstParty) override
            {
                if (!keepsCookies)
                    return std::nullopt;
                log.push_back("cookies " + url + " " + firstParty);
                return std::string("remote=1");
            }
            bool setScriptCookie(const std::string&, const std::string& firstParty, const std::string& line) override
            {
                if (keepsCookies)
                    cookieLine = firstParty + " " + line;
                return keepsCookies;
            }
        };
        const std::string key = "127.0.0.1^" + base;
        {
            // The items of the store go to an empty backend.
            WebsiteDataStore store;
            store.localStorage("a.test^https://a.test").push_back({"k", "v"});
            store.indexedDatabases("b.test^https://b.test").push_back({"db", "{}"});
            auto memory = std::make_shared<Memory>();
            store.setStorageBackend(memory);
            CHECK(memory->areas[0]["a.test^https://a.test"].size() == 1 && memory->areas[1]["b.test^https://b.test"].size() == 1);
            CHECK(store.localStorage("a.test^https://a.test").size() == 1);
        }
        auto memory = std::make_shared<Memory>();
        memory->areas[0][key] = {{"k", "from the backend"}, {"gone", "x"}};
        memory->areas[0]["old.test^https://old.test"] = {{"o", "1"}};
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        cfg.websiteDataStore->localStorage("stale.test^https://stale.test").push_back({"s", "1"});
        cfg.websiteDataStore->setStorageBackend(memory);  // (a backend with items: the items of the store are not kept)
        CHECK(cfg.websiteDataStore->localStorage("stale.test^https://stale.test").empty());
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/second")); });
        CHECK_EQ(eval(view, "localStorage.getItem('k')"), std::string("\"from the backend\""));
        eval(view, "localStorage.setItem('n', '1'); localStorage.setItem('k', 'new'); localStorage.removeItem('gone')");
        CHECK(memory->areas[0][key] == StorageBackend::Items({{"k", "new"}, {"n", "1"}}));
        CHECK(std::count(memory->log.begin(), memory->log.end(), "load " + key) == 1);  // (read once)
        eval(view, "sessionStorage.setItem('s', '1')");  // (not in the backend)
        CHECK(memory->areas[0][key].size() == 2);
        eval(view, "const r = indexedDB.open('d', 1); r.onupgradeneeded = () => r.result.createObjectStore('s');"
                   "r.onsuccess = () => { const t = r.result.transaction('s', 'readwrite'); t.objectStore('s').put(1, 'a');"
                   "t.oncomplete = () => window.idbDone = true; }");
        CHECK(runUntil([&] { return eval(view, "window.idbDone") == "true"; }));
        CHECK(runUntil([&] { return !memory->areas[1][key].empty(); }));  // (the prelude writes a database 1 s later)
        CHECK(memory->areas[1][key].size() == 1 && memory->areas[1][key][0].first == "d");
        auto joined = [](const std::vector<std::string>& v) {
            std::string s;
            for (const auto& x : v)
                s += (s.empty() ? "" : " ") + x;
            return s;
        };
        CHECK_EQ(joined(cfg.websiteDataStore->sitesWithData()), std::string("127.0.0.1 old.test"));
        cfg.websiteDataStore->removeData({"old.test"});
        CHECK(memory->areas[0].count("old.test^https://old.test") == 0);
        eval(view, "localStorage.clear()");
        CHECK(memory->areas[0].count(key) == 0);
        // document.cookie from a backend that keeps the cookies.
        CHECK_EQ(eval(view, "document.cookie"), std::string("\"\""));
        memory->keepsCookies = true;
        CHECK_EQ(eval(view, "document.cookie"), std::string("\"remote=1\""));
        CHECK(std::count(memory->log.begin(), memory->log.end(), "cookies " + base + "/second 127.0.0.1") == 1);
        eval(view, "document.cookie = 'a=b'");
        CHECK_EQ(memory->cookieLine, "127.0.0.1 a=b");
        CHECK(cfg.websiteDataStore->cookieJar().all().empty());
        cfg.websiteDataStore->removeAllData(nullptr);
        CHECK(cfg.websiteDataStore->sitesWithData().empty());
    }
    {
        // Downloads (P7.1): the engine writes the file as it comes, first as <name>.download, with progress. A cancel
        // deletes the file. A link with the download attribute downloads what the page could show, with that name.
        const std::filesystem::path folder = std::filesystem::temp_directory_path() / ("webkit-test-downloads-" + std::to_string(::getpid()));
        std::filesystem::create_directories(folder);
        struct Downloads final : NavigationDelegate
        {
            std::filesystem::path folder;
            std::vector<std::shared_ptr<Download>> all;
            std::vector<std::string> log;
            int progress = 0;
            int finished = 0;
            void didStartDownload(WebView&, std::shared_ptr<Download> d) override
            {
                all.push_back(d);
                const std::string name = d->suggestedFilename().empty() ? "dl" + std::to_string(all.size()) : d->suggestedFilename();
                log.push_back("start " + std::to_string(d->expectedLength()) + " " + name + " " + d->response().url.substr(d->response().url.rfind('/')));
                d->onProgress = [this](Download&) { ++progress; };
                d->onFinish = [this](Download& x, const Error* e) {
                    log.push_back(e ? "fail " + e->description : "done " + std::to_string(x.receivedLength()));
                    ++finished;
                };
                CHECK(d->setDestination((folder / name).string()));
            }
            void didFailProvisionalNavigation(WebView&, const Navigation&, const Error&) override { ++finished; }
        };
        // File names of Content-Disposition: filename* (RFC 5987) goes first; no folders.
        CHECK_EQ(dispositionFilename("attachment; filename=\"a b.txt\""), std::string("a b.txt"));
        CHECK_EQ(dispositionFilename("attachment; filename=plain.zip; size=3"), std::string("plain.zip"));
        CHECK_EQ(dispositionFilename("attachment; filename=\"x.pdf\"; filename*=UTF-8''%E2%82%AC%20rates.pdf"), std::string("\xe2\x82\xac rates.pdf"));
        CHECK_EQ(dispositionFilename("attachment; filename*=iso-8859-1'en'%A3.txt"), std::string("\xc2\xa3.txt"));
        CHECK_EQ(dispositionFilename("attachment; filename=\"../../etc/passwd\""), std::string("passwd"));
        CHECK_EQ(dispositionFilename("attachment; filename=\"..\""), std::string());
        CHECK_EQ(dispositionFilename("inline"), std::string());
        Downloads dl;
        dl.folder = folder;
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        view.navigationDelegate = &dl;
        auto fileSize = [&](const char* name) {
            std::error_code ec;
            const auto n = std::filesystem::file_size(folder / name, ec);
            return ec ? std::string("none") : std::to_string(n);
        };
        view.load(URLRequest(base + "/file.bin"));
        runUntil([&] { return dl.finished == 2; }, 10000);  // (the navigation fails, the download ends)
        CHECK_EQ(dl.log.size() == 2 ? dl.log[0] + "|" + dl.log[1] : std::string("log: ") + std::to_string(dl.log.size()),
                 std::string("start 3145728 file.bin /file.bin|done 3145728"));
        CHECK_EQ(fileSize("file.bin") + " " + fileSize("file.bin.download"), std::string("3145728 none"));
        CHECK(dl.progress > 0);
        // A body that does not end: the file grows as <name>.download, and a cancel deletes it.
        view.load(URLRequest(base + "/endless"));
        runUntil([&] { return dl.all.size() == 2 && dl.all[1]->receivedLength() >= 3; }, 5000);
        CHECK_EQ(fileSize("dl2.download"), std::string("3"));
        dl.all[1]->cancel();
        runUntil([&] { return dl.log.size() == 4; }, 5000);
        CHECK_EQ(dl.log.size() == 4 ? dl.log[3] : std::string("no end"), std::string("fail canceled"));
        CHECK_EQ(fileSize("dl2") + " " + fileSize("dl2.download"), std::string("none none"));
        // The download goes on when its view closes.
        {
            WebView other(cfg);
            other.navigationDelegate = &dl;
            other.load(URLRequest(base + "/endless"));
            runUntil([&] { return dl.all.size() == 3; }, 5000);
        }
        CHECK(dl.all.size() == 3);
        if (dl.all.size() == 3) {
            runUntil([&] { return dl.all[2]->receivedLength() >= 3; }, 5000);
            CHECK_EQ(fileSize("dl3.download"), std::string("3"));
            dl.all[2]->cancel();
            CHECK_EQ(fileSize("dl3.download"), std::string("none"));
        }
        dl.log.resize(4);  // (drops the two lines of the third download)
        // <a download>: the page stays, the file has the name of the attribute.
        dl.finished = 0;
        view.load(URLRequest(base + "/dl-link"));
        runUntil([&] { return dl.finished == 1; });
        view.evaluateJavaScript("document.getElementById('a').click()", nullptr);
        runUntil([&] { return dl.log.size() == 6; }, 5000);
        CHECK(dl.log.size() == 6 && dl.log[4].find(" saved.html /second") != std::string::npos && dl.log[5].rfind("done ", 0) == 0);
        CHECK(fileSize("saved.html") != "none");
        CHECK_EQ(view.url(), base + "/dl-link");
        std::filesystem::remove_all(folder);
    }
    {
        // Script levels: JavaScript, the JIT and WebAssembly can be off, for all pages or for the site of a top page.
        auto run = [&](const std::string& url, const std::function<void(WebViewConfiguration&)>& set) {
            WebViewConfiguration cfg;
            cfg.platform = &platform::headlessPlatform();
            cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
            set(cfg);
            WebView view(cfg);
            Delegate d;
            view.navigationDelegate = &d;
            loadAndWait(view, d, [&] {
                view.load(URLRequest(url + "/csp?b=%3Cscript%3Edocument.title%3D%27x%27%3B%20window.wasm%20%3D%20typeof%20WebAssembly%3C%2Fscript%3E"
                                           "%3Cbutton%20id%3Db%20onclick%3D%22document.title%3D%27clicked%27%22%3Eb%3C%2Fbutton%3E"));
            });
            const std::string before = eval(view, "[document.title, window.wasm].join()");
            eval(view, "document.getElementById('b').click(); 0");
            return before + "|" + eval(view, "document.title");
        };
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());
        CHECK_EQ(run(base, [](WebViewConfiguration&) {}), std::string("\"x,object\"|\"clicked\""));
        CHECK_EQ(run(base, [](WebViewConfiguration& c) { c.webAssemblyEnabled = false; c.jitEnabled = false; }),
                 std::string("\"x,undefined\"|\"clicked\""));
        CHECK_EQ(run(base, [](WebViewConfiguration& c) { c.javaScriptEnabled = false; }), std::string("\",\"|\"\""));
        // The settings of a site: No Script for localhost, Safer for the others.
        auto bySite = [](WebViewConfiguration& c) {
            c.siteScriptSettings = [](const std::string& url) {
                WebViewConfiguration::ScriptSettings s;
                s.jit = s.webAssembly = false;
                s.javaScript = url.find("//localhost:") == std::string::npos;
                return s;
            };
        };
        CHECK_EQ(run(base, bySite), std::string("\"x,undefined\"|\"clicked\""));
        CHECK_EQ(run(other, bySite), std::string("\",\"|\"\""));
    }
    {
        // Strict fingerprint protection: canvas pixels that script reads have a pattern of each site (the same for one
        // site in one run), and time has a precision of 1 ms. Off: the same pixels for each site.
        auto run = [&](bool strict, const std::string& site) {
            WebViewConfiguration cfg;
            cfg.platform = &platform::headlessPlatform();
            cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
            cfg.strictFingerprintProtection = strict;
            WebView view(cfg);
            Delegate d;
            view.navigationDelegate = &d;
            loadAndWait(view, d, [&] { view.load(URLRequest(site + "/csp")); });
            return eval(view, "const c = document.createElement('canvas'); c.width = 16; c.height = 8; const x = c.getContext('2d');"
                              "x.fillStyle = 'rgb(100, 150, 200)'; x.fillRect(0, 0, 16, 8);"
                              "const d = x.getImageData(0, 0, 16, 8).data; let sum = 0; for (const v of d) sum = (sum * 31 + v) % 1000003;"
                              "let times = 0; for (let i = 0; i < 20; ++i) times += performance.now() % 1 === 0 ? 1 : 0;"
                              "const e = new Event('x'); [c.toDataURL().length > 20 ? c.toDataURL().slice(-40) : 'none', sum, times === 20, e.timeStamp % 1 === 0].join('|')");
        };
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());
        const std::string a1 = run(true, base), a2 = run(true, base), b = run(true, other), offA = run(false, base), offB = run(false, other);
        CHECK_EQ(a1, a2);                 // one site, one run: one pattern
        CHECK(a1 != b);                   // two sites: two patterns
        CHECK(a1 != offA);                // the pattern changes the pixels
        CHECK_EQ(offA, offB);             // no protection: the same pixels
        CHECK(a1.find("|true|true") != std::string::npos);
    }
    {
        // Interfaces that identify the device do not exist; those that remain tell little.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/csp")); });
        // (Each option adds its own names.)
        std::string place, devices, classes;
#if WEBKIT_WITH_WEBRTC && defined(_WIN32)
        classes += ",RTCPeerConnection,webkitRTCPeerConnection";
#endif
#if WEBKIT_WITH_NOTIFICATIONS
        classes += ",Notification";
#endif
#if WEBKIT_WITH_MEDIA_CAPTURE && defined(_WIN32)
        devices = "mediaDevices,";
        classes += ",MediaDevices";
#endif
#if WEBKIT_WITH_GEOLOCATION && defined(_WIN32)
        place = "geolocation,";
        classes += ",Geolocation";
#endif
        CHECK_EQ(eval(view, "[...new Set([...Object.getOwnPropertyNames(navigator), ...Object.getOwnPropertyNames(Object.getPrototypeOf(navigator))])]"
                            ".filter((n) => n !== 'constructor' && n !== '__proto__' && !(n in Object.prototype)).sort().join()"),
                 "\"appCodeName,appName,appVersion,canShare,clipboard,cookieEnabled,doNotTrack," + place + "getGamepads,globalPrivacyControl,"
                 "hardwareConcurrency,javaEnabled,language,languages,maxTouchPoints," + devices + "mimeTypes,onLine,pdfViewerEnabled,permissions,"
                 "platform,plugins,product,productSub,registerProtocolHandler,sendBeacon,serviceWorker,share,storage,"
                 "userActivation,userAgent,vendor,vendorSub,vibrate,webdriver\"");
        CHECK_EQ(eval(view, "['', 'RTCPeerConnection', 'webkitRTCPeerConnection', 'Notification', 'BatteryManager', 'NetworkInformation', 'Bluetooth', 'USB',"
                            " 'MediaDevices', 'Geolocation'].filter((n) => !n || n in window).join()"),
                 "\"" + classes + "\"");
        CHECK(eval(view, "navigator.hardwareConcurrency <= 8") == "true");
    }
    {
        // Tracker blocking: a request of a third party to a host of the list fails with "blocked" and sends nothing. A
        // request of the first party and a top-level navigation go. A site of the exceptions has no blocking.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        cfg.blockTrackers = true;
        cfg.trackerHosts = "localhost\n";
        cfg.trackerBlockingExceptions = std::make_shared<std::set<std::string>>();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        const std::string tracker = "http://localhost:" + std::to_string(server.boundPort());
        auto logged = [&](const std::string& key) {
            std::lock_guard<std::mutex> lock(refMutex);
            return refLog.count(key) != 0;
        };
        auto tryLoads = [&](const std::string& key) {
            eval(view, "window.ev = []; const i = new Image(); i.onload = () => ev.push('img load'); i.onerror = () => ev.push('img error');"
                       "i.src = '" + tracker + "/mixed.js?" + key + "-img';"
                       "fetch('" + tracker + "/cors-open?" + key + "-fetch').then(() => ev.push('fetch load'), (e) => ev.push('fetch ' + e.name)); 0");
            runUntil([&] { return eval(view, "ev.length") == "2"; }, 4000);
            return eval(view, "ev.sort().join()");
        };
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/csp")); });
        CHECK_EQ(tryLoads("trk1"), std::string("\"fetch TypeError,img error\""));
        CHECK(!logged("trk1-img") && !logged("trk1-fetch"));
        const auto blocked = view.blockedTrackers();
        CHECK(blocked.size() == 1 && blocked[0].first == "localhost" && blocked[0].second == 2);
        // The first party: the page of the tracker's own site loads from it; a top-level navigation goes.
        loadAndWait(view, d, [&] { view.load(URLRequest(tracker + "/csp")); });
        CHECK(view.url().rfind(tracker, 0) == 0);
        CHECK(tryLoads("trk2") != "\"fetch TypeError,img error\"" && logged("trk2-img"));
        CHECK(view.blockedTrackers().empty());
        // An exception for the site of the page.
        cfg.trackerBlockingExceptions->insert("127.0.0.1");
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/csp")); });
        tryLoads("trk3");
        CHECK(logged("trk3-img") && view.blockedTrackers().empty());
    }
    {
        // The request headers: the same order for each request, one User-Agent for each Mac (no OS version, no CPU), and
        // navigator agrees with it. No client hints.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/header-names")); });
        const std::string ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15";
#if defined(__APPLE__)
        CHECK_EQ(eval(view, "document.body.textContent"),
                 "\"Accept,Sec-Fetch-Site,Sec-Fetch-Mode,Sec-Fetch-Dest,Accept-Language,User-Agent,Accept-Encoding,Sec-GPC,Host,Connection|" + ua + "\"");
        CHECK_EQ(eval(view, "navigator.userAgent"), "\"" + ua + "\"");
        CHECK_EQ(eval(view, "navigator.platform"), std::string("\"MacIntel\""));
#endif
        CHECK_EQ(eval(view, "[typeof navigator.userAgentData, document.body.textContent.toLowerCase().includes('sec-ch')].join()"),
                 std::string("\"undefined,false\""));
        // A fetch with headers of the page, and a body: the headers of the engine first, in the same order, then those of the page.
        eval(view, "window.got = null; fetch('/header-names', { method: 'POST', body: 'b', headers: { 'X-B': '1', 'Content-Type': 'text/plain', 'X-A': '2' } })"
                   ".then((r) => r.text()).then((t) => got = t); 0");
        runUntil([&] { return eval(view, "window.got") != "null"; }, 4000);
        // (The Headers of a fetch give their names in lower case, sorted. The loader writes the names it knows as usual.)
        CHECK_EQ(eval(view, "window.got"), std::string("\"Accept,Sec-Fetch-Site,Sec-Fetch-Mode,Sec-Fetch-Dest,Content-Type,Accept-Language,"
                                                       "User-Agent,Referer,Accept-Encoding,Sec-GPC,x-a,x-b,Host,Content-Length,Connection\""));
    }
    {
        // Limits for one page: 30 open WebSockets and 20 workers; one more throws QuotaExceededError. When one ends, one
        // more can start.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/csp")); });
        CHECK_EQ(eval(view, "window.made = (make) => { const list = [], errors = []; for (let i = 0; i < 35; ++i) {"
                            " try { list.push(make()) } catch (e) { errors.push(e.name) } } return [list, errors] };"
                            "window.socks = made(() => new WebSocket('ws://127.0.0.1:" + std::to_string(server.boundPort()) + "/ws', 'chat'));"
                            "window.works = made(() => new Worker('/worker.js'));"
                            "[socks[0].length, socks[1].length, socks[1][0], works[0].length, works[1].length, works[1][0]].join()"),
                 std::string("\"30,5,QuotaExceededError,20,15,QuotaExceededError\""));
        eval(view, "socks[0][0].close(); works[0][0].terminate(); 0");
        runUntil([&] { return eval(view, "socks[0][0].readyState") == "3"; }, 4000);
        CHECK_EQ(eval(view, "try { new WebSocket('ws://127.0.0.1:" + std::to_string(server.boundPort()) + "/ws', 'chat'); new Worker('/worker.js'); 'ok' }"
                            " catch (e) { e.name }"),
                 std::string("\"ok\""));
        eval(view, "for (const s of socks[0]) s.close(); for (const w of works[0]) w.terminate(); 0");
    }
    {
        // A certificate that the system does not trust: the navigation fails with ErrorCertificate and says why. A page
        // with no https has no TLS facts.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest("https://127.0.0.1:" + std::to_string(tlsServer.boundTlsPort()) + "/")); });
        CHECK_EQ(d.events.back(), std::string("fail -1202"));
        CHECK(d.lastError.find("self-signed") != std::string::npos);
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/ref-policy")); });
        CHECK(view.tlsInfo().version.empty() && view.tlsInfo().issuer.empty());
    }
    {
        // Storage is in parts by the site of the top page: a frame of origin C in a page of A does not see what the
        // frame of C in a page of B wrote. (A: 127.0.0.1, B: 0.0.0.0, C: localhost.)
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        auto enc = [](const std::string& text) {
            static const char kHex[] = "0123456789ABCDEF";
            std::string out;
            for (unsigned char ch : text) {
                if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
                    out += char(ch);
                } else {
                    out += '%';
                    out += kHex[ch >> 4];
                    out += kHex[ch & 15];
                }
            }
            return out;
        };
        const std::string port = std::to_string(server.boundPort());
        const std::string frameC = "http://localhost:" + port + "/csp?b=" +
                                   enc("<script>parent.postMessage(String(localStorage.getItem('k')) + ' ' + "
                                                         "String(sessionStorage.getItem('k')), '*'); localStorage.setItem('k', document.referrer);"
                                                         "sessionStorage.setItem('k', 's')</script>");
        auto visit = [&](const std::string& top) {
            loadAndWait(view, d, [&] {
                view.load(URLRequest(top + "/csp?b=" + enc("<script>window.got = null; addEventListener('message', e => got = e.data)"
                                                                            "</script><iframe src='" + enc(frameC) + "'></iframe>")));
            });
            runUntil([&] { return eval(view, "window.got") != "null"; }, 4000);
            return eval(view, "window.got");
        };
        CHECK_EQ(visit("http://127.0.0.1:" + port), std::string("\"null null\""));
#if !defined(_WIN32)  // (Windows does not connect to 0.0.0.0, and this computer has no third name there)
        CHECK_EQ(visit("http://0.0.0.0:" + port), std::string("\"null null\""));
#endif
        CHECK_EQ(visit("http://127.0.0.1:" + port), "\"http://127.0.0.1:" + port + "/ null\"");
        // The key of the data store: the site of the top page, "^", the origin.
        CHECK(!cfg.websiteDataStore->localStorage("127.0.0.1^http://localhost:" + port).empty());
#if !defined(_WIN32)
        CHECK(!cfg.websiteDataStore->localStorage("0.0.0.0^http://localhost:" + port).empty());
#endif
        CHECK(cfg.websiteDataStore->localStorage("http://localhost:" + port).empty());
    }
    {
        // Saved storage with the old key (the origin) gets the key of a top page of its own site.
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / "webkit_test_partition";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "localstorage.tsv") << "https://www.example.co.uk\tk\tv\nexample.org^https://a.example.com\tk\tw\n";
        std::ofstream(dir / "indexeddb.tsv") << "http://127.0.0.1:8080\tdb\ttext\n";
        auto store = std::make_shared<WebsiteDataStore>(dir.string());
        CHECK(store->localStorage("example.co.uk^https://www.example.co.uk").size() == 1);
        CHECK(store->localStorage("example.org^https://a.example.com").size() == 1);
        CHECK(store->indexedDatabases("127.0.0.1^http://127.0.0.1:8080").size() == 1);
        CHECK(store->localStorage("https://www.example.co.uk").empty());
        store.reset();
        std::filesystem::remove_all(dir);
    }
    {
        // Content-Security-Policy.
        struct Console final : WebViewHost
        {
            std::vector<std::string> errors;
            void consoleMessage(WebView&, int level, const std::string& text) override
            {
                if (level == 3)
                    errors.push_back(text);
            }
        } console;
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.host = &console;
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());
        auto enc = [](const std::string& text) {
            static const char kHex[] = "0123456789ABCDEF";
            std::string out;
            for (unsigned char ch : text) {
                if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
                    out += char(ch);
                } else {
                    out += '%';
                    out += kHex[ch >> 4];
                    out += kHex[ch & 15];
                }
            }
            return out;
        };
        // Load a page with the policy and the body; `add(tag, name, attributes, text)` puts an element in and keeps its events.
        auto open = [&](const std::string& policy, const std::string& body = std::string()) {
            console.errors.clear();
            loadAndWait(view, d, [&] { view.load(URLRequest(base + "/csp?p=" + enc(policy) + "&b=" + enc(body))); });
            eval(view, "window.ev = []; window.O = '" + other + "'; window.add = (tag, name, attributes, text) => { const e = document.createElement(tag);"
                       "e.onload = () => ev.push(name + ' load'); e.onerror = () => ev.push(name + ' error');"
                       "for (const k in attributes) e.setAttribute(k, attributes[k]); if (text) e.textContent = text;"
                       "(tag == 'link' || tag == 'style' ? document.head : document.body).append(e); return e }; 0");
        };
        auto events = [&](int count) {
            runUntil([&] { return eval(view, "ev.length") == std::to_string(count); }, 4000);
            return eval(view, "ev.sort().join()");
        };
        auto logged = [&](const std::string& key) {
            std::lock_guard<std::mutex> lock(refMutex);
            return refLog.count(key) != 0;
        };
        auto refusals = [&](const std::string& directive) {
            return std::count_if(console.errors.begin(), console.errors.end(), [&](const std::string& e) {
                return e.find("Content-Security-Policy directive \"" + directive) != std::string::npos;
            });
        };

        // script-src 'self': a script of the page's origin runs. One of another origin, an inline script, an event handler
        // attribute, a javascript: URL and eval do not.
        open("script-src 'self'", "<script>window.parserInline = 1</script><button id=b onclick='window.clicked = 1'>b</button>"
                                   "<a id=j href='javascript:window.viaLink = 1'>j</a>");
        eval(view, "add('script', 'own', {src: '/mixed.js?csp-own'}); add('script', 'far', {src: O + '/mixed.js?csp-far'});"
                   "add('script', 'inline', {}, 'window.scriptInline = 1'); add('script', 'eval', {src: '/csp-eval.js'});"
                   "document.getElementById('b').click(); document.getElementById('j').click(); 0");
        CHECK_EQ(events(3), std::string("\"eval load,far error,own load\""));
        CHECK_EQ(eval(view, "[window.mixedRan, window.parserInline, window.scriptInline, window.clicked, window.viaLink, window.evalResult, window.functionResult].join()"),
                 std::string("\"1,,,,,EvalError,EvalError\""));
        CHECK(logged("csp-own") && !logged("csp-far"));
        CHECK(refusals("script-src 'self'") == 5);  // the far script, two inline scripts, the handler, the javascript: URL
        // With 'unsafe-inline' and 'unsafe-eval', they run.
        open("script-src 'self' 'unsafe-inline' 'unsafe-eval'", "<script>window.parserInline = 1</script><button id=b onclick='window.clicked = 1'>b</button>");
        eval(view, "add('script', 'eval', {src: '/csp-eval.js'}); document.getElementById('b').click(); 0");
        CHECK_EQ(events(1), std::string("\"eval load\""));
        CHECK_EQ(eval(view, "[window.parserInline, window.clicked, window.evalResult, window.functionResult].join()"), std::string("\"1,1,42,7\""));
        CHECK(console.errors.empty());

        // A nonce allows the element that has it, also a script of another origin. 'unsafe-inline' does not count then.
        open("script-src 'nonce-abc' 'unsafe-inline'", "<script nonce=abc>window.withNonce = 1</script><script>window.noNonce = 1</script>"
                                                        "<script nonce=other>window.wrongNonce = 1</script>");
        eval(view, "add('script', 'far', {src: O + '/mixed.js?csp-nonce', nonce: 'abc'}); add('script', 'own', {src: '/mixed.js?csp-no-nonce'}); 0");
        CHECK_EQ(events(2), std::string("\"far load,own error\""));
        CHECK_EQ(eval(view, "[window.withNonce, window.noNonce, window.wrongNonce, window.mixedRan].join()"), std::string("\"1,,,1\""));
        CHECK(logged("csp-nonce") && !logged("csp-no-nonce"));

        // A hash allows the inline script with that text.
        open("script-src 'sha256-cg2JpTCV9Uu+UL0c70kKf1QYFBgkR6PrJ9PqTSnjAvw='", "<script>window.hashed = 1</script><script>window.hashed = 2</script>");
        CHECK_EQ(eval(view, "window.hashed"), std::string("1"));
        open("script-src 'sha384-bqw9Nfa8dq4T4kTc01SVpeIl2T6WT8ONzwgax3r3sP6p6h/6C1LKrPbaRdv7vGw7'", "<script>window.hashed = 1</script>");
        CHECK_EQ(eval(view, "window.hashed"), std::string("1"));

        // 'strict-dynamic': a script that script made loads from each origin; a script of the parser needs the nonce.
        open("script-src 'nonce-n' 'strict-dynamic' https: 'self'", "<script src='/mixed.js?csp-parser'></script><script nonce=n>window.trusted = 1</script>");
        eval(view, "add('script', 'made', {src: O + '/mixed.js?csp-made'}); 0");
        CHECK_EQ(events(1), std::string("\"made load\""));
        CHECK_EQ(eval(view, "[window.trusted, window.mixedRan].join()"), std::string("\"1,1\""));
        CHECK(logged("csp-made") && !logged("csp-parser"));

        // style-src 'self': a style sheet of the origin applies; <style> and a style attribute do not. Script can set a style.
        open("style-src 'self'", "<style>#a { color: rgb(9, 9, 9) }</style><p id=a>a</p><p id=b style='color: rgb(7, 7, 7)'>b</p>"
                                  "<p id=typed-csp>c</p><p id=d>d</p>");
        eval(view, "add('link', 'sheet', {rel: 'stylesheet', href: '/sniff.css?typed-csp'}); add('link', 'far', {rel: 'stylesheet', href: O + '/sniff.css?typed-far'});"
                   "document.getElementById('d').style.color = 'rgb(8, 8, 8)'; document.getElementById('a').setAttribute('style', 'color: rgb(6, 6, 6)'); 0");
        CHECK_EQ(events(2), std::string("\"far error,sheet load\""));
        CHECK_EQ(eval(view, "['a', 'b', 'typed-csp', 'd'].map(id => getComputedStyle(document.getElementById(id)).color).join(';')"),
                 std::string("\"rgb(0, 0, 0);rgb(0, 0, 0);rgb(1, 2, 3);rgb(8, 8, 8)\""));
        CHECK(refusals("style-src 'self'") >= 2);
        open("style-src 'unsafe-inline'", "<style>#a { color: rgb(9, 9, 9) }</style><p id=a>a</p><p id=b style='color: rgb(7, 7, 7)'>b</p>");
        CHECK_EQ(eval(view, "['a', 'b'].map(id => getComputedStyle(document.getElementById(id)).color).join(';')"),
                 std::string("\"rgb(9, 9, 9);rgb(7, 7, 7)\""));
        open("style-src 'nonce-s'", "<style nonce=s>#a { color: rgb(9, 9, 9) }</style><style>#b { color: rgb(7, 7, 7) }</style><p id=a>a</p><p id=b>b</p>");
        CHECK_EQ(eval(view, "['a', 'b'].map(id => getComputedStyle(document.getElementById(id)).color).join(';')"),
                 std::string("\"rgb(9, 9, 9);rgb(0, 0, 0)\""));

        // img-src, connect-src, frame-src; default-src is the fallback.
        open("img-src 'self' data:; connect-src 'self'; frame-src 'none'");
        eval(view, "add('img', 'own', {src: '/mixed.js?csp-img-own'}); add('img', 'far', {src: O + '/mixed.js?csp-img-far'});"
                   "add('iframe', 'frame', {src: '/mixed.js?csp-frame'});"
                   "fetch(O + '/cors-open?csp-connect').then(() => ev.push('fetch load'), () => ev.push('fetch error'));"
                   "fetch('/mixed.js?csp-connect-own').then(() => ev.push('own-fetch load'), () => ev.push('own-fetch error')); 0");
        CHECK_EQ(events(5), std::string("\"far error,fetch error,frame load,own error,own-fetch load\""));  // (own: the file is not a picture)
        CHECK(logged("csp-img-own") && !logged("csp-img-far") && !logged("csp-frame") && !logged("csp-connect") && logged("csp-connect-own"));
        CHECK(refusals("img-src 'self' data:") == 1 && refusals("connect-src 'self'") == 1 && refusals("frame-src 'none'") == 1);
        open("default-src 'none'");
        eval(view, "add('img', 'own', {src: '/mixed.js?csp-default'}); 0");
        CHECK_EQ(events(1), std::string("\"own error\""));
        CHECK(!logged("csp-default") && refusals("default-src 'none'") == 1);

        // Each policy must allow the thing: two headers in one, and a <meta> after the header.
        open("img-src *, img-src 'none'");
        eval(view, "add('img', 'own', {src: '/mixed.js?csp-two'}); 0");
        CHECK_EQ(events(1), std::string("\"own error\""));
        CHECK(!logged("csp-two"));
        open("");
        eval(view, "document.head.innerHTML = '<meta http-equiv=\"Content-Security-Policy\" content=\"img-src \\'none\\'\">'; add('img', 'own', {src: '/mixed.js?csp-meta'}); 0");
        CHECK_EQ(events(1), std::string("\"own error\""));
        CHECK(!logged("csp-meta"));

        // form-action and base-uri.
        open("form-action 'self'; base-uri 'none'", "<form id=f action='" + other + "/track'><input name=q value=1></form>");
        eval(view, "document.head.innerHTML = '<base href=\"" + other + "/\">'; 0");
        CHECK_EQ(eval(view, "document.baseURI.split('?')[0]"), "\"" + base + "/csp\"");
        eval(view, "document.getElementById('f').submit(); 0");
        runUntil([] { return false; }, 300);
        CHECK(view.url().rfind(base + "/csp", 0) == 0);
        CHECK(refusals("form-action 'self'") == 1 && refusals("base-uri 'none'") == 1);
    }
    {
        // Who can have a document in a frame: X-Frame-Options and frame-ancestors of Content-Security-Policy.
        struct Console final : WebViewHost
        {
            std::vector<std::string> errors;
            void consoleMessage(WebView&, int level, const std::string& text) override
            {
                if (level == 3)
                    errors.push_back(text);
            }
        } console;
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.host = &console;
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?framing")); });
        eval(view, "window.got = []; window.loads = 0; addEventListener('message', e => got.push(e.data));"
                   "for (const src of ['/xfo-deny', '/xfo-same', '" + other + "/xfo-same', '" + other + "/fa-none', '/fa-self', '" + other +
                   "/fa-self', '" + other + "/fa-host', '" + other + "/fa-wins']) {"
                   "const f = document.createElement('iframe'); f.onload = () => ++loads; f.src = src; document.body.append(f) } 0");
        runUntil([&] { return eval(view, "loads") == "8" && eval(view, "got.length") == "4"; }, 5000);
        runUntil([] { return false; }, 200);  // (a message of a frame that must not load would come now)
        CHECK_EQ(eval(view, "loads"), std::string("8"));
        CHECK_EQ(eval(view, "got.sort().join(' ')"),
                 "\"" + base + "/fa-self " + base + "/xfo-same " + other + "/fa-host " + other + "/fa-wins\"");
        CHECK_EQ(eval(view, "document.querySelector('iframe').contentDocument.body.innerHTML"), std::string("\"\""));
        CHECK(console.errors.size() == 4);
        auto reported = [&](const std::string& what, const std::string& url) {
            return std::find_if(console.errors.begin(), console.errors.end(), [&](const std::string& e) {
                return e.find(what) != std::string::npos && e.find(url) != std::string::npos;
            }) != console.errors.end();
        };
        CHECK(reported("X-Frame-Options", base + "/xfo-deny"));
        CHECK(reported("X-Frame-Options", other + "/xfo-same"));
        CHECK(reported("frame-ancestors", other + "/fa-none"));
        CHECK(reported("frame-ancestors", other + "/fa-self"));
        // The same documents load as the page itself.
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/xfo-deny")); });
        CHECK_EQ(eval(view, "document.querySelector('p').textContent"), std::string("\"framed\""));

        // X-Content-Type-Options: nosniff. A script must have a JavaScript type, and a style sheet text/css.
        console.errors.clear();
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?sniff")); });
        eval(view, "window.ev = []; const add = (tag, name, attributes) => { const e = document.createElement(tag);"
                   "e.onload = () => ev.push(name + ' load'); e.onerror = () => ev.push(name + ' error'); Object.assign(e, attributes); document.head.append(e) };"
                   "add('script', 'plain', {src: '/sniff.js?plain'}); add('script', 'strict', {src: '/sniff.js?nosniff'});"
                   "add('script', 'typed', {src: '/sniff.js?nosniff-typed'});"
                   "add('link', 'css-plain', {rel: 'stylesheet', href: '/sniff.css?plain'}); add('link', 'css-strict', {rel: 'stylesheet', href: '/sniff.css?nosniff'});"
                   "add('link', 'css-typed', {rel: 'stylesheet', href: '/sniff.css?nosniff-typed'});"
                   "document.body.innerHTML = '<p id=plain>a</p><p id=nosniff>b</p><p id=nosniff-typed>c</p>'; 0");
        runUntil([&] { return eval(view, "ev.length") == "6"; }, 5000);
        CHECK_EQ(eval(view, "ev.sort().join()"),
                 std::string("\"css-plain load,css-strict error,css-typed load,plain load,strict error,typed load\""));
        CHECK_EQ(eval(view, "window.sniffed.split(';').sort().join()"), std::string("\",nosniff-typed,plain\""));
        CHECK_EQ(eval(view, "['plain', 'nosniff', 'nosniff-typed'].map(id => getComputedStyle(document.getElementById(id)).color == 'rgb(1, 2, 3)').join()"),
                 std::string("\"true,false,true\""));
        CHECK(reported("nosniff", base + "/sniff.js?nosniff"));
        CHECK(reported("nosniff", base + "/sniff.css?nosniff"));
    }
    {
        // CORS: the engine does the checks, not the script of fetch. Script of the page cannot go around them.
        struct Console final : WebViewHost
        {
            std::vector<std::string> errors;
            void consoleMessage(WebView&, int level, const std::string& text) override
            {
                if (level == 3)
                    errors.push_back(text);
            }
        } console;
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.host = &console;
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());
        auto logged = [&](const std::string& key) {
            std::lock_guard<std::mutex> lock(refMutex);
            auto it = refLog.find(key);
            return it == refLog.end() ? std::string("(no request)") : it->second;
        };
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?cors")); });
        // `run(name, promise)` keeps what the promise gave, or "error: ...".
        eval(view, "window.out = {}; window.O = '" + other + "';"
                   "window.run = (name, p) => p.then(v => { out[name] = v }, e => { out[name] = 'error: ' + e.name }); 0");
        auto result = [&](const std::string& name) {
            runUntil([&] { return eval(view, "'" + name + "' in out") == "true"; }, 4000);
            return eval(view, "String(out['" + name + "'])");
        };
        // A read that the server allows: the body, and only the headers that it shows.
        eval(view, "run('open', fetch(O + '/cors-open?open').then(async r => [r.type, await r.text(), r.headers.get('x-shown'), r.headers.get('x-secret')].join())); 0");
        CHECK_EQ(result("open"), std::string("\"cors,open,yes,\""));
        CHECK_EQ(logged("open"), "GET origin=" + base + " cookie= referer=" + base + "/ custom= agent=ok site=cross-site ask=/");
        // A read that the server does not allow: an error, for fetch and for XMLHttpRequest.
        eval(view, "run('closed', fetch(O + '/cors-closed?closed').then(r => r.text())); 0");
        CHECK_EQ(result("closed"), std::string("\"error: TypeError\""));
        eval(view, "run('xhr', new Promise(done => { const x = new XMLHttpRequest(); x.open('GET', O + '/cors-closed?xhr');"
                   "x.onerror = () => done('error ' + x.status + ' [' + x.responseText + ']'); x.onload = () => done('load ' + x.responseText); x.send() })); 0");
        CHECK_EQ(result("xhr"), std::string("\"error 0 []\""));
        // The native function of fetch, called by the page: the same check.
        eval(view, "run('native', new Promise(done => __load('GET', O + '/cors-closed?native', [], null, true,"
                   "(status, text, headers, bytes, url, redirected, error) => done([status, bytes ? bytes.length : 0, headers ? headers.length : 0, !!error].join())))); 0");
        CHECK_EQ(result("native"), std::string("\"0,0,0,true\""));
        CHECK(logged("native").rfind("GET origin=" + base, 0) == 0);
        // no-cors: a response that script cannot read.
        eval(view, "run('opaque', fetch(O + '/cors-closed?opaque', {mode: 'no-cors'}).then(async r => [r.type, r.status, (await r.text()).length, [...r.headers].length].join())); 0");
        CHECK_EQ(result("opaque"), std::string("\"opaque,0,0,0\""));
        eval(view, "run('same', fetch(O + '/cors-open?same-mode', {mode: 'same-origin'}).then(r => r.text())); 0");
        CHECK_EQ(result("same"), std::string("\"error: TypeError\""));
        CHECK_EQ(logged("same-mode"), std::string("(no request)"));
        // Credentials: the server must name the origin and allow credentials. "*" is not enough.
        eval(view, "run('cred', fetch(O + '/cors-cred?cred', {credentials: 'include'}).then(r => r.text())); 0");
        CHECK_EQ(result("cred"), std::string("\"cred\""));
        eval(view, "run('star', fetch(O + '/cors-open?star', {credentials: 'include'}).then(r => r.text())); 0");
        CHECK_EQ(result("star"), std::string("\"error: TypeError\""));
        // A preflight for a method and a header that are not simple.
        eval(view, "run('pre', fetch(O + '/cors-pre?pre', {method: 'PUT', headers: {'X-Custom': '7'}, body: 'b'}).then(r => r.text())); 0");
        CHECK_EQ(result("pre"), std::string("\"pre PUT\""));
        CHECK(logged("pre").rfind("PUT origin=" + base, 0) == 0);
        CHECK(logged("pre").find(" custom=7 ") != std::string::npos);
        eval(view, "run('nopre', fetch(O + '/cors-nopre?nopre', {method: 'PUT'}).then(r => r.text())); 0");
        CHECK_EQ(result("nopre"), std::string("\"error: TypeError\""));
        CHECK(logged("nopre").rfind("OPTIONS origin=" + base, 0) == 0);  // (only the preflight went out)
        CHECK(logged("nopre").find(" ask=PUT/") != std::string::npos);
        eval(view, "run('header', fetch(O + '/cors-nopre?header', {headers: {'X-Custom': '7'}}).then(r => r.text())); 0");
        CHECK_EQ(result("header"), std::string("\"error: TypeError\""));
        CHECK(logged("header").find(" ask=GET/x-custom") != std::string::npos);
        // Headers that script cannot set.
        eval(view, "run('forbidden', fetch('/cors-closed?forbidden', {headers: {'Cookie': 'evil=1', 'Referer': 'http://evil.test/', 'User-Agent': 'evil',"
                   "'Sec-Fetch-Site': 'none', 'Origin': 'http://evil.test', 'Host': 'evil.test', 'X-Custom': 'kept'}}).then(r => r.text())); 0");
        CHECK_EQ(result("forbidden"), std::string("\"closed\""));
        CHECK_EQ(logged("forbidden"), "GET origin= cookie= referer=" + base + "/track?cors custom=kept agent=ok site=same-origin ask=/");
        CHECK(std::find_if(console.errors.begin(), console.errors.end(), [](const std::string& e) {
            return e.find("CORS") != std::string::npos && e.find("/cors-closed?closed") != std::string::npos;
        }) != console.errors.end());
    }
    {
        // Cookies of a third party: a frame of another site has its cookies in the partition of the page. The site
        // itself, as the page in the address field, does not get them, and its own cookie does not go to the frame.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        const std::string other = "http://localhost:" + std::to_string(server.boundPort());
        auto sent = [&](const std::string& key) {
            std::string value = "(no request)";
            runUntil([&] {
                std::lock_guard<std::mutex> lock(refMutex);
                auto it = refLog.find(key);
                if (it == refLog.end())
                    return false;
                value = it->second;
                return true;
            }, 3000);
            return value;
        };
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?frames")); });
        eval(view, "document.body.innerHTML = '<iframe src=\"" + other + "/tp-frame?framed\"></iframe>'; 0");
        CHECK_EQ(sent("log-framed"), std::string("tp=framed"));
        loadAndWait(view, d, [&] { view.load(URLRequest(other + "/tp-frame?first")); });
        CHECK_EQ(sent("log-first"), std::string("tp=first"));
        CHECK_EQ(eval(view, "document.cookie"), std::string("\"tp=first\""));
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?frames")); });
        eval(view, "document.body.innerHTML = '<iframe src=\"" + other + "/cookie-log?log-frame-request\"></iframe>'; 0");
        CHECK_EQ(sent("log-frame-request"), std::string("tp=framed"));
    }
    {
        // Mixed content. A page with https does not load a script or a fetch with http, and asks for an image with https.
        // This computer (127.0.0.1) is not mixed content.
        struct Console final : WebViewHost
        {
            std::vector<std::string> errors;
            void consoleMessage(WebView&, int level, const std::string& text) override
            {
                if (level == 3)
                    errors.push_back(text);
            }
        } console;
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.host = &console;
        // (The same server by an address that is not a name of this computer.)
        const std::string plain = "http://0.0.0.0:" + std::to_string(server.boundPort());
        loadAndWait(view, d, [&] { view.loadHTMLString("<p>secure</p>", "https://secure.test/"); });
        CHECK(view.hasOnlySecureContent());
        eval(view, "window.ev = []; const add = (tag, src, name) => { const e = document.createElement(tag);"
                   "e.onload = () => ev.push(name + ' load'); e.onerror = () => ev.push(name + ' error'); e.src = src; document.body.append(e) };"
                   "add('script', '" + plain + "/mixed.js?mixed-script', 'script'); add('img', 'http://0.0.0.0:1/mixed.png', 'image');"
                   "fetch('" + plain + "/mixed.js?mixed-fetch').then(() => ev.push('fetch load'), () => ev.push('fetch error')); 0");
        runUntil([&] { return eval(view, "ev.length") == "3"; }, 5000);
        CHECK_EQ(eval(view, "ev.sort().join()"), std::string("\"fetch error,image error,script error\""));
        CHECK_EQ(eval(view, "window.mixedRan"), std::string());
        CHECK(view.hasOnlySecureContent());
        eval(view, "add('script', '" + base + "/mixed.js?mixed-local', 'local'); 0");
        runUntil([&] { return eval(view, "ev.length") == "4"; }, 5000);
        CHECK_EQ(eval(view, "ev.pop() + ' ' + window.mixedRan"), std::string("\"local load 1\""));
        CHECK(!view.hasOnlySecureContent());  // (the script of this computer came with http)
        {
            std::lock_guard<std::mutex> lock(refMutex);
            CHECK(refLog.count("mixed-local") == 1);
            CHECK(refLog.count("mixed-script") == 0);
            CHECK(refLog.count("mixed-fetch") == 0);
        }
        auto reported = [&](const std::string& text) { return std::find(console.errors.begin(), console.errors.end(), text) != console.errors.end(); };
        CHECK(reported("Mixed Content: blocked " + plain + "/mixed.js?mixed-script"));
        CHECK(reported("Mixed Content: blocked " + plain + "/mixed.js?mixed-fetch"));
        CHECK(!reported("Mixed Content: blocked http://0.0.0.0:1/mixed.png"));  // (it went to https, to a port that is closed)
    }
    {
        // Tracking parameters: a navigation of the main frame loses them (a load of the application, a link, a redirect).
        // A form submission and a subresource keep theirs.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track?x=1&utm_source=n&fbclid=abc&y=2#f")); });
        CHECK_EQ(view.url(), base + "/track?x=1&y=2#f");
        CHECK_EQ(eval(view, "document.body.textContent"), std::string("\"query x=1&y=2\""));
        loadAndWait(view, d, [&] { eval(view, "document.body.innerHTML = '<a id=tl href=\"/track?fbclid=1\">x</a>'; tl.click(); 0"); });
        CHECK_EQ(view.url(), base + "/track");
        loadAndWait(view, d, [&] { view.load(URLRequest(base + "/track-redirect")); });
        CHECK_EQ(view.url(), base + "/track?a=1&b=2");
        loadAndWait(view, d, [&] {
            eval(view, "document.body.innerHTML = '<form id=tf action=/track><input name=utm_source value=n><input name=q value=1></form>'; tf.submit(); 0");
        });
        CHECK_EQ(view.url(), base + "/track?utm_source=n&q=1");
        eval(view, "window.tr = ''; fetch('/track?gclid=7').then(r => r.text()).then(t => { tr = t }); 0");
        runUntil([&] { return eval(view, "tr") != "\"\""; }, 2000);
        CHECK_EQ(eval(view, "tr"), std::string("\"query gclid=7\""));
        CHECK_EQ(removeTrackingParameters(base + "/p?x=1&utm_source=n"), base + "/p?x=1");
        CHECK_EQ(removeTrackingParameters("not a url?gclid=1"), std::string("not a url?gclid=1"));
    }
    {
        // countMatches counts what findString finds: the text of the boxes (not of a hidden element), each place where a
        // match starts, without regard to case unless asked.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        view.setFrame(800, 600);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.loadHTMLString("<p>Find me</p><p style='display:none'>find hidden</p><div>to find, to FIND</div><p>aaa</p>"); });
        CHECK(view.countMatches("find") == 3);
        CHECK(view.countMatches("find", true) == 1);
        CHECK(view.countMatches("aa") == 2);
        CHECK(view.countMatches("none") == 0);
        CHECK(view.countMatches("") == 0);
        int found = 0;
        for (int i = 0; i < 3; ++i)
            found += view.findString("find") ? 1 : 0;
        CHECK(found == 3);
    }
    {
        // DNS over HTTPS (P7.8): the names go to the resolver of the configuration (its own name has the address of
        // the configuration); a name that it does not know fails the load, with no lookup by the system.
        WebViewConfiguration dc;
        dc.platform = &platform::headlessPlatform();
        dc.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        const std::string port = std::to_string(server.boundPort());
        dc.dnsOverHttps.url = "http://resolver.test:" + port + "/dns-query";
        dc.dnsOverHttps.address = "127.0.0.1";
        WebView view(dc);
        view.setFrame(800, 600);
        Delegate d;
        view.navigationDelegate = &d;
        const int before = dohQueries;
        loadAndWait(view, d, [&] { view.load(URLRequest("http://doh.test:" + port + "/track?x")); });
        CHECK_EQ(eval(view, "document.body.textContent"), std::string("\"query x\""));
        CHECK(dohQueries == before + 1);  // (A only: it has an answer)
        loadAndWait(view, d, [&] { view.load(URLRequest("http://nowhere.test:" + port + "/track")); });
        CHECK(!d.events.empty() && d.events.back().rfind("fail", 0) == 0);
        CHECK(dohQueries == before + 3);  // (A, then AAAA)
        // A view without it uses the system resolver: the resolver sees nothing.
        WebViewConfiguration plain;
        plain.platform = &platform::headlessPlatform();
        WebView other(plain);
        Delegate od;
        other.navigationDelegate = &od;
        loadAndWait(other, od, [&] { other.load(URLRequest("http://127.0.0.1:" + port + "/track?y")); });
        CHECK_EQ(eval(other, "document.body.textContent"), std::string("\"query y\""));
        CHECK(dohQueries == before + 3);
    }
    {
        // A fetcher of the application (P6.4 stage 1): the page gets its http responses and WebSockets from it, and
        // keeps data: itself.
        struct MemoryFetcher : ResourceFetcher
        {
            std::vector<FetchRequest> requests;
            std::vector<std::string> sockets;
            void fetch(std::uint64_t, FetchRequest request, std::function<void(FetchResponse&&)> done) override
            {
                FetchResponse r;
                r.url = request.url;
                r.status = 200;
                r.headers = {{"Content-Type", "text/html"}};
                if (request.url == "http://memory.test/")
                    r.body = "<p id=p>page</p><script>fetch('/data').then(r => r.text()).then(t => document.title = t);"
                             "let w = new WebSocket('ws://memory.test/ws'); w.onclose = e => document.body.dataset.ws = e.code;</script>";
                else
                    r.body = "from memory";
                requests.push_back(std::move(request));
                done(std::move(r));
            }
            void cancel(std::uint64_t) override {}
            void openWebSocket(std::uint64_t, const std::string& url, const std::vector<std::string>&, const std::string& origin,
                               const std::string&, const std::string&, WebSocketEvents events) override
            {
                sockets.push_back(url + " " + origin);
                events.close(1006, {}, false);
            }
            void sendWebSocket(std::uint64_t, std::string, bool) override {}
            void closeWebSocket(std::uint64_t, int, std::string) override {}
        };
        auto fetcher = std::make_shared<MemoryFetcher>();
        WebViewConfiguration mc;
        mc.platform = &platform::headlessPlatform();
        mc.resourceFetcher = fetcher;
        WebView view(mc);
        view.setFrame(800, 600);
        Delegate d;
        view.navigationDelegate = &d;
        loadAndWait(view, d, [&] { view.load(URLRequest("http://memory.test/")); });
        CHECK(runUntil([&] { return eval(view, "document.title + ' ' + document.body.dataset.ws") == "\"from memory 1006\""; }, 3000));
        CHECK(fetcher->requests.size() == 2);
        if (fetcher->requests.size() == 2) {
            CHECK(fetcher->requests[0].topLevelNavigation && fetcher->requests[0].navigation);
            CHECK(fetcher->requests[1].url == "http://memory.test/data" && fetcher->requests[1].firstParty == "memory.test");
            CHECK(!fetcher->requests[1].userAgent.empty() && fetcher->requests[1].referrer == "http://memory.test/");
        }
        CHECK(fetcher->sockets.size() == 1 && fetcher->sockets[0] == "ws://memory.test/ws http://memory.test");
        // data: stays in the page.
        CHECK(runUntil([&] {
            return eval(view, "fetch('data:text/plain,here').then(r => r.text()).then(t => document.title = t), document.title") ==
                   "\"here\"";
        }, 3000));
        CHECK(fetcher->requests.size() == 2);
    }
    {
        // The engine's network for an application that runs the loads of its pages in another process (P6.4 stage 4a):
        // the application keeps a streamed body as a download, and the page hears only that its load became one.
        const std::filesystem::path folder = std::filesystem::temp_directory_path() / ("webkit-test-remote-" + std::to_string(::getpid()));
        std::filesystem::create_directories(folder);
        WebViewConfiguration nc;
        nc.platform = &platform::headlessPlatform();
        nc.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        std::shared_ptr<ResourceFetcher> network = makeNetworkFetcher(nc);
        auto got = std::make_shared<std::pair<std::mutex, std::optional<FetchResponse>>>();
        FetchRequest rq;
        rq.url = base + "/file.bin";
        rq.stream = FetchRequest::Stream::UnlessShown;
        network->fetch(1, rq, [got](FetchResponse&& r) {
            std::lock_guard<std::mutex> lock(got->first);
            got->second = std::move(r);
        });
        const auto arrived = [&] {
            std::lock_guard<std::mutex> lock(got->first);
            return got->second.has_value();
        };
        CHECK(runUntil(arrived, 5000));
        if (arrived()) {
            FetchResponse r = std::move(*got->second);
            CHECK(r.status == 200 && r.stream && r.body.empty());
            std::shared_ptr<Download> download = makeDownload(std::move(r), "", nc.platform->runLoop());
            bool finished = false;
            download->onFinish = [&](Download&, const Error* e) { finished = !e; };
            CHECK(download->setDestination((folder / "remote.bin").string()));
            CHECK(runUntil([&] { return finished; }, 10000));
            std::error_code ec;
            CHECK(std::filesystem::file_size(folder / "remote.bin", ec) == 3145728);
        }
        struct KeptFetcher : ResourceFetcher
        {
            void fetch(std::uint64_t, FetchRequest request, std::function<void(FetchResponse&&)> done) override
            {
                FetchResponse r;
                r.url = request.url;
                r.status = 200;
                r.downloaded = true;
                done(std::move(r));
            }
            void cancel(std::uint64_t) override {}
            void openWebSocket(std::uint64_t, const std::string&, const std::vector<std::string>&, const std::string&, const std::string&,
                               const std::string&, WebSocketEvents) override {}
            void sendWebSocket(std::uint64_t, std::string, bool) override {}
            void closeWebSocket(std::uint64_t, int, std::string) override {}
        };
        struct Ends final : NavigationDelegate
        {
            int downloads = 0, code = 0;
            void didStartDownload(WebView&, std::shared_ptr<Download>) override { ++downloads; }
            void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& e) override { code = e.code; }
        } ends;
        WebViewConfiguration kc;
        kc.platform = &platform::headlessPlatform();
        kc.resourceFetcher = std::make_shared<KeptFetcher>();
        WebView kept(kc);
        kept.navigationDelegate = &ends;
        kept.load(URLRequest("http://memory.test/file.zip"));
        CHECK(runUntil([&] { return ends.code != 0; }, 3000));
        CHECK(ends.code == ErrorFrameLoadInterrupted && ends.downloads == 0);
        std::filesystem::remove_all(folder);
    }
    tlsServer.stop();
    tlsThread.join();
    {
        // Files: the panel of a file field, a drop, and what a page and a form do with them.
        struct Panel final : UIDelegate
        {
            std::vector<WebFile> files;
            std::string asked;
            void runOpenPanel(WebView&, const std::string& accept, bool multiple, std::function<void(std::vector<WebFile>)> completion) override
            {
                asked += accept + (multiple ? " many;" : " one;");
                completion(files);
            }
        } panel;
        const auto fileOf = [](std::string name, std::string type, std::string data) {
            return WebFile{std::move(name), std::move(type), 1000, std::make_shared<const std::string>(std::move(data))};
        };
        const WebFile a = fileOf("a '1'.txt", "text/plain", std::string("x\0\xff!", 4)), b = fileOf("b.pdf", "application/pdf", "%PDF");
        WebViewConfiguration panelConfig;
        panelConfig.platform = &platform::headlessPlatform();
        panelConfig.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(panelConfig);
        Delegate d;
        view.navigationDelegate = &d;
        view.uiDelegate = &panel;
        view.setFrame(800, 600);
        const std::string page = "<style>* { margin: 0; padding: 0 } body > * { position: absolute; left: 0; width: 100px; height: 20px }</style>"
                                 "<form id=f method=post enctype=multipart/form-data action=" + base + "/submit>"
                                 "<input type=file id=one name=one required accept='.txt'><input name=q value=1></form>"
                                 "<input type=file id=many multiple accept='image/*,.pdf' style='top: 40px'>"
                                 "<button id=go style='top: 80px' onclick='hidden.click()'>x</button>"
                                 "<div id=zone style='top: 120px'><p id=inner>drop</p></div><div id=plain style='top: 160px'></div>"
                                 "<iframe id=frame style='top: 200px; border: 0' srcdoc=\"<body style='margin: 0'><div id=z style='height: 20px'></div>"
                                 "<script>z.ondragover = (e) => e.preventDefault(); z.ondrop = (e) => { parent.log.push('frame ' + e.dataTransfer.files[0].name); }</script>\"></iframe>"
                                 "<script>var log = []; var hidden = document.createElement('input'); hidden.type = 'file'; hidden.multiple = true;"
                                 "for (const e of [one, many, hidden]) for (const t of ['input', 'change', 'cancel'])"
                                 " e.addEventListener(t, () => log.push((e.id || 'hidden') + ' ' + t + ' ' + Array.from(e.files, (x) => x.name).join('|')));"
                                 "</script>";
        loadAndWait(view, d, [&] { view.loadHTMLString(page, base + "/"); });
        const auto click = [&](float x, float y) {
            view.mouseDown(x, y);
            view.mouseUp(x, y);
        };
        const auto takeLog = [&] { return eval(view, "log.splice(0).join()"); };
        CHECK_EQ(eval(view, "[one.files instanceof FileList, one.files.length, one.files === one.files, one.value, f.elements.q.files, one.checkValidity()].join()"),
                 std::string("\"true,0,true,,,false\""));
        // A script without a click of the user opens no panel.
        eval(view, "one.click(); one.showPicker(); 0");
        CHECK_EQ(panel.asked, std::string());
        click(5, 5);
        CHECK_EQ(panel.asked, std::string(".txt one;"));
        CHECK_EQ(takeLog(), std::string("\"one cancel \""));
        panel.files = {a, b};
        click(5, 5);
        CHECK_EQ(takeLog(), std::string("\"one input a '1'.txt,one change a '1'.txt\""));
        CHECK_EQ(eval(view, "[one.value === 'C:' + String.fromCharCode(92) + 'fakepath' + String.fromCharCode(92) + one.files[0].name, one.files[0].type, one.files[0].size,"
                            " one.files[0].lastModified, one.files[0] instanceof File, one.checkValidity(), one.files === one.files].join()"),
                 std::string("\"true,text/plain,4,1000,true,true,true\""));
        eval(view, "one.files[0].arrayBuffer().then((x) => { log.push(new Uint8Array(x).join(' ')); }); 0");
        CHECK(runUntil([&] { return eval(view, "log.length") == "1"; }, 2000));
        CHECK_EQ(takeLog(), std::string("\"120 0 255 33\""));
        click(5, 45);
        CHECK_EQ(takeLog(), std::string("\"many input a '1'.txt|b.pdf,many change a '1'.txt|b.pdf\""));
        // A button that clicks a field outside of the document; the same files again after value = ''.
        click(5, 85);
        CHECK_EQ(takeLog(), std::string("\"hidden input a '1'.txt|b.pdf,hidden change a '1'.txt|b.pdf\""));
        CHECK_EQ(eval(view, "hidden.value = ''; hidden.files.length"), std::string("0"));
        CHECK_EQ(eval(view, "try { hidden.value = 'x'; } catch (e) { e.name }"), std::string("\"InvalidStateError\""));
        CHECK_EQ(panel.asked, std::string(".txt one;.txt one;image/*,.pdf many; many;"));
        // FormData has the files; a script can give a field the files of a DataTransfer.
        CHECK_EQ(eval(view, "var fd = new FormData(f); [fd.get('one').name, fd.get('one').size, fd.get('q')].join()"), std::string("\"a '1'.txt,4,1\""));
        CHECK_EQ(eval(view, "var dt = new DataTransfer(); dt.items.add(new File(['abc'], 'c.txt')); dt.setData('text', 'hi');"
                            " hidden.files = dt.files; [dt.types.join('+'), dt.getData('text/plain'), hidden.files[0].name, hidden.value.slice(-5), dt.files === dt.files].join()"),
                 std::string("\"text/plain+Files,hi,c.txt,c.txt,true\""));
        // A drag: no names before the drop; enter comes before leave; only an element that cancels dragover takes it.
        eval(view, "for (const t of ['dragenter', 'dragover', 'dragleave', 'drop']) zone.addEventListener(t, (e) => { if (t !== 'dragleave') e.preventDefault();"
                   " log.push(t + ' ' + e.target.id + ' ' + e.dataTransfer.types + ' ' + e.dataTransfer.items.length + ' ' + Array.from(e.dataTransfer.files, (x) => x.name).join('|')); }); 0");
        const std::vector<std::string> types = {"text/plain", "application/pdf"};
        CHECK(!view.dragMove(5, 165, 0, types));
        CHECK_EQ(takeLog(), std::string("\"\""));
        CHECK(view.dragMove(5, 125, 0, types));
        CHECK_EQ(takeLog(), std::string("\"dragenter inner Files 2 ,dragover inner Files 2 \""));
        CHECK(!view.dragMove(5, 165, 0, types));
        CHECK_EQ(takeLog(), std::string("\"dragleave inner Files 2 \""));
        CHECK(view.dragMove(5, 125, 0, types));
        view.dragExit();
        CHECK_EQ(takeLog(), std::string("\"dragenter inner Files 2 ,dragover inner Files 2 ,dragleave inner  0 \""));
        view.dropFiles(5, 125, 0, {a, b});
        CHECK_EQ(takeLog(), std::string("\"dragenter inner Files 2 ,dragover inner Files 2 ,drop inner Files 2 a '1'.txt|b.pdf\""));
        view.dropFiles(5, 165, 0, {a, b});
        CHECK_EQ(takeLog(), std::string("\"\""));
        CHECK(view.dragMove(5, 205, 0, types));
        view.dropFiles(5, 205, 0, {b});
        CHECK_EQ(takeLog(), std::string("\"frame b.pdf\""));
        // A file field takes a drop itself.
        CHECK(view.dragMove(5, 5, 0, types));
        view.dropFiles(5, 5, 0, {a, b});
        CHECK_EQ(takeLog(), std::string("\"one input a '1'.txt,one change a '1'.txt\""));
        CHECK_EQ(eval(view, "[new DragEvent('drop', {dataTransfer: dt}).dataTransfer === dt, new DragEvent('x') instanceof MouseEvent, document.createEvent('DragEvent').constructor.name, typeof __fileMakers].join()"),
                 std::string("\"true,true,DragEvent,undefined\""));
        // reset() lets the files go; the form sends them.
        CHECK_EQ(eval(view, "f.reset(); one.files.length + one.value"), std::string("\"0\""));
        panel.files = {fileOf("a \"1\".txt", "text/plain", "hello")};
        click(5, 5);
        loadAndWait(view, d, [&] { eval(view, "f.submit(); 0"); });
        CHECK_EQ(eval(view, "var s = document.getElementById('body').textContent; [s.includes('name=\"one\"; filename=\"a %221%22.txt\"'),"
                            " /Content-Type: text.plain\\s+hello\\s+--/.test(s), /name=\"q\"\\s+1\\s/.test(s)].join()"),
                 std::string("\"true,true,true\""));
    }
    {
        // A paste: the page gets the text and the files of the clipboard, and can cancel the insert.
        struct Clipboard final : WebViewHost
        {
            std::vector<WebFile> files;
            std::string readClipboard() override { return "text"; }
            std::vector<WebFile> readClipboardFiles() override { return files; }
        } clipboard;
        clipboard.files.push_back(WebFile{"image.png", "image/png", 1000, std::make_shared<const std::string>("png")});
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.host = &clipboard;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body style='margin:0'><input id=i style='width:100px;height:20px'><script>var log = [], take = false;"
                                "onpaste = (e) => { const c = e.clipboardData; log.push(e.constructor.name, e.isTrusted, c.types, "
                                "c.getData('text'), c.files.length, c.files[0].name, c.files[0].size); if (take) e.preventDefault(); };</script>",
                                base + "/paste");
        });
        view.paste();
        CHECK_EQ(eval(view, "log.splice(0).join(' ')"), std::string("\"ClipboardEvent true text/plain,Files text 1 image.png 3\""));
        view.mouseDown(10, 10);
        view.mouseUp(10, 10);
        view.paste();
        CHECK_EQ(eval(view, "i.value"), std::string("\"text\""));
        eval(view, "take = true; i.value = ''; 0");
        view.paste();
        CHECK_EQ(eval(view, "i.value"), std::string("\"\""));
    }
    {
        // The members of the history work on their receiver: YouTube runs those of an about:blank frame on its own.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] { view.loadHTMLString("<body><iframe id=f></iframe>", base + "/history"); });
        CHECK_EQ(eval(view, "f.contentWindow.history.replaceState.bind(history)({ a: 1 }, '', '/other'); location.pathname + history.state.a"),
                 std::string("\"/other1\""));
        CHECK_EQ(eval(view, "try { f.contentWindow.history.pushState({}, '', 'https://other.test/') } catch (e) { e.name }"), std::string("\"SecurityError\""));
        CHECK_EQ(eval(view, "const { pushState } = history; try { pushState({}, '') } catch (e) { e.name }"), std::string("\"TypeError\""));
    }
    {
        // A revoked blob: URL: its image stays while an element uses it, and goes when none does, also when only a
        // cycle of the script holds the removed element.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        cfg.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body><script>var log = [], url, kept;"
                                "const svg = \"<svg xmlns='http://www.w3.org/2000/svg' width='2048' height='2048'/>\";"
                                "function add() { const i = new Image(); i.onload = () => log.push('load'); i.onerror = () => log.push('error');"
                                " i.self = i; i.src = url; document.body.append(i); return i; }"
                                "url = URL.createObjectURL(new Blob([svg], {type: 'image/svg+xml'})); kept = add();</script>",
                                base + "/revoke");
        });
        CHECK(runUntil([&] { return eval(view, "log.length") == "1"; }));
        eval(view, "URL.revokeObjectURL(url); 0");
        runUntil([] { return false; }, 1300);
        eval(view, "add().remove(); 0");  // (the first element still has the image)
        CHECK(runUntil([&] { return eval(view, "log.length") == "2"; }));
        eval(view, "url = URL.createObjectURL(new Blob([svg], {type: 'image/svg+xml'})); kept = add(); 0");
        CHECK(runUntil([&] { return eval(view, "log.length") == "3"; }));
        eval(view, "kept.remove(); kept = null; URL.revokeObjectURL(url); 0");
        runUntil([] { return false; }, 1300);
        eval(view, "add(); 0");
        CHECK(runUntil([&] { return eval(view, "log.length") == "4"; }));
        CHECK_EQ(eval(view, "log.join()"), std::string("\"load,load,load,error\""));
    }
    server.stop();
    serverThread.join();
    {
        // A change that only the painter reads keeps the boxes; a state that no selector reads changes no style.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<style>div { width: 50px; height: 20px } #a:hover { color: red } #b:hover { width: 80px }"
                                " .on { background: blue } .wide { width: 90px } #g:has(.mark) { color: green }</style>"
                                "<body style='margin:0'><div id=a>a</div><div id=b>b</div><div id=c>c</div><div id=g><i id=gi></i></div>"
                                "<div id=w style='width:min(100px, 50% + 1px)'>w</div>",
                                base + "/paintonly");
        });
        Page& page = view.page();
        view.displayList();
        std::uint64_t styles = page.fullStylePasses, layouts = page.layoutPasses, kept = page.paintOnlyUpdates;
        auto counts = [&] {
            view.displayList();
            const std::string out = std::to_string(page.fullStylePasses - styles) + " " + std::to_string(page.layoutPasses - layouts) + " " +
                                    std::to_string(page.paintOnlyUpdates - kept);
            styles = page.fullStylePasses, layouts = page.layoutPasses, kept = page.paintOnlyUpdates;
            return out;
        };
        // (full style passes, layouts, updates that kept the boxes)
        view.mouseMove(10, 50, 0);  // over #c: no rule reads its :hover
        CHECK_EQ(counts(), "0 0 0");
        view.mouseMove(10, 10, 0);  // over #a: a color
        CHECK_EQ(counts(), "0 0 1");
        CHECK_EQ(eval(view, "getComputedStyle(a).color"), std::string("\"rgb(255, 0, 0)\""));
        view.mouseMove(10, 30, 0);  // over #b: a width
        CHECK_EQ(counts(), "0 1 0");
        CHECK_EQ(eval(view, "[b.getBoundingClientRect().width, getComputedStyle(a).color].join()"), std::string("\"80,rgb(0, 0, 0)\""));
        view.mouseMove(10, 50, 0);
        counts();
        eval(view, "c.className = 'on'; 0");
        CHECK_EQ(counts(), "0 0 1");
        eval(view, "c.className = 'wide'; 0");
        CHECK_EQ(counts(), "0 1 0");
        CHECK_EQ(eval(view, "c.getBoundingClientRect().width"), std::string("90"));
        // (A length with min() is the same length after the style is computed again.)
        eval(view, "w.style.color = 'red'; 0");
        CHECK_EQ(counts(), "0 0 1");
        eval(view, "w.style.height = '30px'; 0");
        CHECK_EQ(counts(), "0 1 0");
        // A new value of a transform keeps the boxes; the page can scroll to where the transform puts the box.
        eval(view, "w.style.transform = 'translateY(10px)'; 0");
        CHECK_EQ(counts(), "0 1 0");
        eval(view, "w.style.transform = 'translateY(900px)'; 0");
        CHECK_EQ(counts(), "0 0 1");
        CHECK_EQ(eval(view, "document.documentElement.scrollHeight > 900"), std::string("true"));
        // A class that no :has() reads changes nothing above the element; one that a :has() reads does.
        eval(view, "gi.className = 'other'; 0");
        CHECK_EQ(counts(), "0 0 1");
        eval(view, "gi.className = 'mark'; 0");
        CHECK_EQ(eval(view, "getComputedStyle(g).color"), std::string("\"rgb(0, 128, 0)\""));
        CHECK_EQ(counts(), "0 0 1");
    }
    {
        // A node that comes, goes or gets other text computes the styles of a part of the tree, not of the document.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(400, 300);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<style>li:first-child { color: red } li:last-child { color: blue } li:nth-child(2) { font-weight: 700 }"
                                " p + p { color: green } #g:has(.mark), #g2:has(.mark) { color: green } #e:empty { height: 5px }"
                                " #n i:nth-last-child(2) { color: red }</style>"
                                "<body style='margin:0'><ul id=u><li id=l1>1</li><li id=l2>2</li></ul><div id=q><p id=p1>p</p></div>"
                                "<div id=g><b id=gb></b></div><div id=e></div><div id=n><i id=n1>i</i></div><div id=t>text</div>"
                                "<div id=g2>t<b id=g2b><span id=g2s><u class=mark>m</u></span></b></div>",
                                base + "/restyle");
        });
        Page& page = view.page();
        view.displayList();
        std::uint64_t styles = page.fullStylePasses, layouts = page.layoutPasses;
        auto counts = [&] {
            view.displayList();
            const std::string out = std::to_string(page.fullStylePasses - styles) + " " + std::to_string(page.layoutPasses - layouts);
            styles = page.fullStylePasses, layouts = page.layoutPasses;
            return out;
        };
        const std::string colors = "(() => [...document.querySelectorAll('li')].map(l => getComputedStyle(l).color.replace(/[^0-9,]/g, '') + '/' +"
                                   " getComputedStyle(l).fontWeight).join(' '))()";
        // (full style passes, layouts)
        eval(view, "t.firstChild.data = 'other text'; 0");
        CHECK_EQ(counts(), "0 1");
        // A change that waits for the style pass, in a subtree that goes before the pass: the :has() above reads it.
        CHECK_EQ(eval(view, "getComputedStyle(g2).color"), std::string("\"rgb(0, 128, 0)\""));
        CHECK_EQ(eval(view, "g2s.textContent = ''; g2b.remove(); getComputedStyle(g2).color"), std::string("\"rgb(0, 0, 0)\""));
        CHECK_EQ(counts(), "0 1");
        eval(view, "u.appendChild(document.createElement('li')).id = 'l3'; 0");
        CHECK_EQ(eval(view, colors), std::string("\"255,0,0/400 0,0,0/700 0,0,255/400\""));
        eval(view, "u.insertBefore(document.createElement('li'), l1); 0");
        CHECK_EQ(eval(view, colors), std::string("\"255,0,0/400 0,0,0/700 0,0,0/400 0,0,255/400\""));
        eval(view, "l3.remove(); u.firstChild.remove(); 0");
        CHECK_EQ(eval(view, colors), std::string("\"255,0,0/400 0,0,255/700\""));
        CHECK_EQ(counts(), "0 3");
        // The sibling combinator, the count from the end, :empty and :has().
        eval(view, "q.appendChild(document.createElement('p')).id = 'p2'; n.appendChild(document.createElement('i')); 0");
        CHECK_EQ(eval(view, "[getComputedStyle(p2).color, getComputedStyle(n1).color].join()"), std::string("\"rgb(0, 128, 0),rgb(255, 0, 0)\""));
        eval(view, "q.insertBefore(document.createElement('hr'), p2); e.textContent = 'x'; 0");
        CHECK_EQ(eval(view, "[getComputedStyle(p2).color, e.offsetHeight > 5].join()"), std::string("\"rgb(0, 0, 0),true\""));
        eval(view, "e.firstChild.data = ''; 0");
        CHECK_EQ(eval(view, "e.offsetHeight"), std::string("5"));
        // (Between two elements: the one before it has another count from the end.)
        eval(view, "n.insertBefore(document.createElement('i'), n.lastChild); 0");
        CHECK_EQ(eval(view, "getComputedStyle(n1).color"), std::string("\"rgb(0, 0, 0)\""));
        eval(view, "gb.appendChild(document.createElement('span')).className = 'mark'; 0");
        CHECK_EQ(eval(view, "getComputedStyle(g).color"), std::string("\"rgb(0, 128, 0)\""));
        eval(view, "gb.firstChild.remove(); 0");
        CHECK_EQ(eval(view, "getComputedStyle(g).color"), std::string("\"rgb(0, 0, 0)\""));
        // (A subtree made out of the tree comes with its class.)
        eval(view, "const s = document.createElement('div'); s.innerHTML = '<u class=mark>m</u>'; gb.appendChild(s); 0");
        CHECK_EQ(eval(view, "getComputedStyle(g).color"), std::string("\"rgb(0, 128, 0)\""));
        CHECK_EQ(counts(), "0 7");
    }
    {
        // The siblings that a selector with a place in it can match get new styles, with the elements below them.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(400, 300);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<style>b:not(:last-child) u { color: red } i:nth-last-child(2) + s { color: blue }"
                                " em:first-child ~ a { color: green } .k > :only-child { color: red }"
                                " #h:has(> q:nth-child(2)) { color: blue } #em:empty + p { color: red }</style>"
                                "<body style='margin:0'><div id=x><b id=b1><u id=u1>u</u></b></div><div id=y><i>i</i><s id=s1>s</s></div>"
                                "<div id=z><em id=m>e</em><a id=a1>a</a></div><div id=k class=k><span id=k1>k</span></div>"
                                "<div id=h><q id=q1>q</q></div><div><div id=em></div><p id=ep>p</p></div>",
                                base + "/restyle2");
        });
        Page& page = view.page();
        view.displayList();
        const std::uint64_t styles = page.fullStylePasses;
        const std::string colors = "(() => [u1, s1, a1, k1, h].map(e => getComputedStyle(e).color.replace(/[^0-9,]/g, '')).join(' '))()";
        CHECK_EQ(eval(view, colors), std::string("\"0,0,0 0,0,255 0,128,0 255,0,0 0,0,0\""));
        view.displayList();
        eval(view, "for (const id of ['x', 'y', 'k']) document.getElementById(id).appendChild(document.createElement('p')).className = 'new';"
                   " z.insertBefore(document.createElement('p'), m).className = 'new'; h.insertBefore(document.createElement('p'), q1).className = 'new'; 0");
        CHECK_EQ(eval(view, colors), std::string("\"255,0,0 0,0,0 0,0,0 0,0,0 0,0,255\""));
        view.displayList();
        eval(view, "for (const e of document.querySelectorAll('.new')) e.remove(); 0");
        CHECK_EQ(eval(view, colors), std::string("\"0,0,0 0,0,255 0,128,0 255,0,0 0,0,0\""));
        view.displayList();
        // The sibling of an element that is empty no more.
        CHECK_EQ(eval(view, "em.textContent = 't'; getComputedStyle(ep).color"), std::string("\"rgb(0, 0, 0)\""));
        view.displayList();
        CHECK_EQ(eval(view, "em.firstChild.data = ''; getComputedStyle(ep).color"), std::string("\"rgb(255, 0, 0)\""));
        view.displayList();
        CHECK_EQ(eval(view, "em.appendChild(document.createElement('i')); getComputedStyle(ep).color"), std::string("\"rgb(0, 0, 0)\""));
        view.displayList();
        CHECK(page.fullStylePasses == styles);
    }
    {
        // A new size of the view keeps the styles, unless a media query has another result or a length has a viewport unit.
        auto passes = [&](const char* css, int width) {
            WebViewConfiguration cfg;
            cfg.platform = &platform::headlessPlatform();
            WebView view(cfg);
            Delegate d;
            view.navigationDelegate = &d;
            view.setFrame(800, 600);
            loadAndWait(view, d, [&] {
                view.loadHTMLString(std::string("<style>") + css + "</style><body style='margin:0'><div id=a>a</div>", base + "/resize");
            });
            view.displayList();
            Page& page = view.page();
            const std::uint64_t styles = page.fullStylePasses, layouts = page.layoutPasses;
            view.setFrame(width, 600);
            view.displayList();
            return std::to_string(page.fullStylePasses - styles) + " " + std::to_string(page.layoutPasses - layouts) + " " +
                   eval(view, "a.getBoundingClientRect().width + ' ' + getComputedStyle(a).color");
        };
        // (full style passes, layouts, the width and the color of the block)
        CHECK_EQ(passes("#a { color: red }", 600), "0 1 \"600 rgb(255, 0, 0)\"");
        CHECK_EQ(passes("@media (max-width: 500px) { #a { color: red } }", 600), "0 1 \"600 rgb(0, 0, 0)\"");
        CHECK_EQ(passes("@media (max-width: 500px) { #a { color: red } }", 400), "1 1 \"400 rgb(255, 0, 0)\"");
        CHECK_EQ(passes("#a { width: 50vw }", 600), "1 1 \"300 rgb(0, 0, 0)\"");
        CHECK_EQ(passes("#a { width: calc(10vw + 10px) }", 600), "1 1 \"70 rgb(0, 0, 0)\"");
    }
    {
        // A list box for many options: a click selects one option, with the command key one more, with the shift key
        // all up to it; the wheel scrolls the rows, and a click then finds the row that shows.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<body style='margin:0'><form id=f><select id=s name=n multiple size=4 style='margin:0'>"
                                "<option>a<option selected>b<option>c<option>d<option>e<option>f<option>g<option>h</select></form>"
                                "<script>var log = []; s.onchange = () => log.push([...s.selectedOptions].map(o => o.value).join(''));</script>",
                                base + "/listbox");
        });
        const float row = float(std::atof(eval(view, "(s.clientHeight + 1) / 4").c_str()));  // (no line under the last row)
        CHECK(row > 5);
        const auto click = [&](float rowIndex, int modifiers) {
            // (At the left: the scroll bar of the list is at the right.)
            view.mouseDown(6, 2 + row * rowIndex + row / 2, MouseButton::Left, 1, modifiers);
            view.mouseUp(6, 2 + row * rowIndex + row / 2, MouseButton::Left, 1, modifiers);
        };
#if defined(_WIN32)
        const int kCommand = ModifierControl;
#else
        const int kCommand = ModifierMeta;
#endif
        const char* state = "[...s.selectedOptions].map(o => o.value).join('') + ' ' + s.selectedIndex + ' ' + s.value + ' ' + log.length";
        CHECK_EQ(eval(view, state), std::string("\"b 1 b 0\""));
        click(0, 0);
        CHECK_EQ(eval(view, state), std::string("\"a 0 a 1\""));
        click(2, kCommand);
        CHECK_EQ(eval(view, state), std::string("\"ac 0 a 2\""));
        click(0, kCommand);
        CHECK_EQ(eval(view, state), std::string("\"c 2 c 3\""));
        click(1, 0);
        click(3, ModifierShift);
        CHECK_EQ(eval(view, state), std::string("\"bcd 1 b 5\""));
        CHECK_EQ(eval(view, "s.options[2].selected + ' ' + s.options[0].selected + ' ' + s.querySelectorAll(':checked').length"),
                 std::string("\"true false 3\""));
        // The rows scroll under the wheel: the first row that shows is then another option.
        view.scrollWheel(6, 10, 0, row * 2);
        CHECK_EQ(eval(view, "s.scrollTop == (s.clientHeight + 1) / 2"), std::string("true"));
        click(0, 0);
        CHECK_EQ(eval(view, state), std::string("\"c 2 c 6\""));
        // The arrow keys go on from there, and the list scrolls with them.
        KeyEventInfo down;
        down.key = down.code = "ArrowDown";
        for (int i = 0; i < 5; ++i)
            view.keyDown(down);
        CHECK_EQ(eval(view, state), std::string("\"h 7 h 11\""));
        CHECK_EQ(eval(view, "s.scrollTop >= s.scrollHeight - s.clientHeight - 1"), std::string("true"));
        // A script sets the state of each option; a reset of the form gives the attributes back their say.
        CHECK_EQ(eval(view, "s.options[0].selected = true; s.options[7].selected = false; " + std::string(state)), std::string("\"a 0 a 11\""));
        CHECK_EQ(eval(view, "f.reset(); " + std::string(state)), std::string("\"b 1 b 11\""));
    }
    {
        // The damage: what a view draws again. And a fixed box stays in the viewport for the script and the pointer too.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<style>body { margin: 0 } #top { position: fixed; top: 0; left: 0; width: 800px; height: 40px; background: navy }"
                                " #a { position: absolute; top: 300px; left: 100px; width: 50px; height: 20px; background: red }"
                                " #a.on { background: blue }</style>"
                                "<div id=top>bar <a id=l href='#'>link</a></div><div id=a></div><div style='height:3000px'></div>",
                                base + "/damage");
        });
        view.displayList();
        CHECK(view.takeDamage().all);  // the first picture
        Damage none = view.takeDamage();
        CHECK(!none.all && none.rects.empty() && none.scrollY == 0);
        eval(view, "a.className = 'on'; 0");
        Damage one = view.takeDamage();
        CHECK(!one.all && one.rects.size() == 1 && one.scrollY == 0);
        if (one.rects.size() == 1) {
            const DamageRect r = one.rects[0];
            CHECK(r.x <= 100 && r.y <= 300 && r.x + r.w >= 150 && r.y + r.h >= 320);  // the box is in it
            CHECK(r.w < 60 && r.h < 30);                                             // and not much more
        }
        // A scroll moves the picture: the damage is the new part at the bottom and the bar, which did not move.
        view.scrollTo(0, 100);
        Damage scrolled = view.takeDamage();
        CHECK(!scrolled.all && scrolled.scrollY == -100 && scrolled.scrollX == 0);
        bool bottom = false, top = false, middle = false;
        for (const DamageRect& r : scrolled.rects) {
            bottom = bottom || (r.y <= 500 && r.y + r.h >= 600 && r.x <= 0 && r.x + r.w >= 800);
            top = top || (r.y <= 0 && r.y + r.h >= 40);
            middle = middle || (r.y < 350 && r.y + r.h > 250);
        }
        CHECK(bottom && top && !middle);
        CHECK_EQ(eval(view, "[document.getElementById('top').getBoundingClientRect().y, l.getBoundingClientRect().y < 40,"
                            " document.elementFromPoint(400, 20).id, document.elementFromPoint(400, 300).id].join()"),
                 std::string("\"0,true,top,\""));
        // Another size of the view: all of it.
        view.setFrame(700, 600);
        CHECK(view.takeDamage().all);
        // Rectangles that touch become one only when the one is not much larger: a scroll bar that always shows and the
        // new part of a scroll stay two (one would be all of the view); two boxes next to each other become one.
        Damage bar;
        addDamage(bar, DamageRect{982, 0, 18, 700});
        addDamage(bar, DamageRect{0, 633, 1000, 67});
        CHECK(bar.rects.size() == 2);
        Damage line;
        addDamage(line, DamageRect{0, 0, 50, 20});
        addDamage(line, DamageRect{55, 0, 50, 20});
        CHECK(line.rects.size() == 1);
    }
    {
        // The accessibility tree (P7.7 stage 1): headings, links, buttons, fields, images with alt, and the text between
        // them, in document order; nothing that does not show; names from aria-label, label, alt, and the text.
        WebViewConfiguration cfg;
        cfg.platform = &platform::headlessPlatform();
        WebView view(cfg);
        Delegate d;
        view.navigationDelegate = &d;
        view.setFrame(800, 600);
        loadAndWait(view, d, [&] {
            view.loadHTMLString("<title>AX</title><style>body { margin: 0 }</style><h1>Big   title</h1><p>Some <b>bold</b> text.</p>"
                                "<h3 aria-label='Named'>x</h3><a id=l href='#go'>A <img src='x.png' alt='logo'> link</a>"
                                "<button onclick='window.pressed = 1'>Press</button><label for=f>Your name</label><input id=f value=Bob>"
                                "<label><input type=checkbox checked> Agree</label><input type=password value=secret placeholder=Code>"
                                "<select><option>One<option selected>Two</select><img alt='A cat' src='c.png'><img alt='' src='d.png'>"
                                "<div aria-hidden=true>hidden one</div><div style='display:none'><a href='#'>gone</a></div>"
                                "<div role=button aria-label='Fake'>?</div><h2 aria-level=5 role=heading>Five</h2><p>End</p>",
                                base + "/ax");
        });
        const AccessibilityNode tree = view.accessibilityTree();
        std::string s = tree.name + ":";
        for (const AccessibilityNode& n : tree.children) {
            s += " " + std::string(accessibilityRoleName(n.role)) + "(" + n.name;
            if (!n.value.empty())
                s += "=" + n.value;
            if (n.level)
                s += "/" + std::to_string(n.level);
            if (n.checked)
                s += "/on";
            s += ")";
        }
        CHECK_EQ(s, std::string("AX: heading(Big title/1) text(Some bold text.) heading(Named/3) link(A logo link) button(Press)"
                                " text(Your name) textfield(Your name=Bob) checkbox(Agree/on) text(Agree) textfield(Code)"
                                " popup(=Two) image(A cat) button(Fake) heading(Five/5) text(End)"));
        CHECK(tree.w == 800 && tree.h == 600);
        if (tree.children.size() > 4) {
            const AccessibilityNode& h1 = tree.children[0];
            CHECK(h1.x == 0 && h1.y > 0 && h1.y < 40 && h1.w == 800 && h1.h > 20);  // (in the coordinates of the view)
            // Press: the same as a click by the user. A link goes to its address; a button runs its click listeners.
            CHECK(view.accessibilityPress(tree.children[4].id));
            CHECK_EQ(eval(view, "window.pressed"), std::string("1"));
            CHECK(view.accessibilityPress(tree.children[3].id));
            runUntil([&] { return view.url().find("#go") != std::string::npos; }, 2000);
            CHECK_EQ(eval(view, "location.hash"), std::string("\"#go\""));
            CHECK(view.accessibilityFocus(tree.children[6].id));
            CHECK_EQ(eval(view, "document.activeElement.id"), std::string("\"f\""));
            CHECK(view.accessibilityTree().children[6].focused);
            CHECK(view.accessibilityTree().children[4].id == tree.children[4].id);  // (an element keeps its id)
            CHECK(!view.accessibilityPress(987654));  // (no such element)
            // After a scroll the boxes move up in the view.
            eval(view, "document.body.style.height = '3000px'; scrollTo(0, 10); 0");
            CHECK(view.accessibilityTree().children[0].y == h1.y - 10);
        }
    }
    {
        // The Fullscreen API (P7.8): only after a click of the user; a frame only with allowfullscreen (then its element
        // is full screen in the page above). The element covers the viewport; Escape, exitFullscreen() and
        // WebView::exitFullscreen() end it. The UI delegate hears each change of the view.
        struct Full final : UIDelegate
        {
            std::vector<bool> changes;
            void fullscreenChanged(WebView&, bool on) override { changes.push_back(on); }
        } full;
        WebViewConfiguration fc;
        fc.platform = &platform::headlessPlatform();
        fc.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
        WebView view(fc);
        view.setFrame(800, 600);
        Delegate d;
        view.navigationDelegate = &d;
        view.uiDelegate = &full;
        loadAndWait(view, d, [&] {
            view.loadHTMLString(
                "<body style='margin:0'><div id=box style='width:100px;height:50px' onclick=\"this.requestFullscreen().then(() => log.push('resolved'))\"></div>"
                "<iframe id=f1 allowfullscreen style='width:200px;height:100px;border:0;display:block'"
                " srcdoc=\"<body style='margin:0'><div id=a style='width:50px;height:50px' onclick='this.requestFullscreen()'></div>\"></iframe>"
                "<iframe id=f2 style='width:200px;height:100px;border:0;display:block'"
                " srcdoc=\"<body style='margin:0'><div id=b style='width:50px;height:50px'"
                " onclick='this.requestFullscreen().catch(() => parent.log.push(&quot;denied&quot;))'></div>\"></iframe>"
                "<script>window.log = []; document.addEventListener('fullscreenchange', () =>"
                " log.push('change:' + (document.fullscreenElement ? document.fullscreenElement.id : 'none')));</script>",
                "https://example.com/");
        });
        auto click = [&](float x, float y) {
            view.mouseMove(x, y, 0);
            view.mouseDown(x, y, MouseButton::Left, 1, 0);
            view.mouseUp(x, y, MouseButton::Left, 1, 0);
        };
        auto logHas = [&](const std::string& entry) {
            return runUntil([&] { return eval(view, "log.join()").find(entry) != std::string::npos; }, 2000);
        };
        CHECK_EQ(eval(view, "[document.fullscreenEnabled, document.fullscreenElement, document.webkitIsFullScreen].join()"), std::string("\"true,,false\""));
        eval(view, "box.requestFullscreen().catch(() => log.push('no gesture')); 0");
        CHECK(logHas("no gesture"));
        CHECK(!view.isFullscreen());
        click(50, 25);
        CHECK(logHas("change:box"));
        CHECK(logHas("resolved"));
        CHECK_EQ(eval(view, "[document.fullscreenElement.id, document.webkitFullscreenElement.id, box.matches(':fullscreen'),"
                            " box.matches(':-webkit-full-screen'), box.getBoundingClientRect().x, box.getBoundingClientRect().y,"
                            " box.getBoundingClientRect().width, box.getBoundingClientRect().height].join()"),
                 std::string("\"box,box,true,true,0,0,800,600\""));
        CHECK(view.isFullscreen());
        KeyEventInfo escape;
        escape.key = escape.code = "Escape";
        escape.keyCode = 27;
        view.keyDown(escape);
        CHECK(logHas("change:none"));
        CHECK(!view.isFullscreen());
        CHECK(full.changes == std::vector<bool>({true, false}));
        click(50, 25);
        CHECK(runUntil([&] { return view.isFullscreen(); }, 2000));
        eval(view, "log = []; document.exitFullscreen(); 0");
        CHECK(logHas("change:none"));
        CHECK(full.changes.size() == 4);
        // A frame with allowfullscreen: its element, and the frame in the page above.
        eval(view, "log = []; 0");
        click(25, 50 + 25);
        CHECK(logHas("change:f1"));
        CHECK_EQ(eval(view, "[frames[0].document.fullscreenElement.id, f1.getBoundingClientRect().width, f1.getBoundingClientRect().height,"
                            " frames[0].document.getElementById('a').getBoundingClientRect().width].join()"),
                 std::string("\"a,800,600,800\""));
        view.exitFullscreen();
        CHECK(logHas("change:none"));
        CHECK(!view.isFullscreen());
        // A frame without allowfullscreen: no.
        CHECK_EQ(eval(view, "frames[1].document.fullscreenEnabled"), std::string("false"));
        click(25, 150 + 25);
        CHECK(logHas("denied"));
        CHECK(!view.isFullscreen());
        CHECK(full.changes.size() == 6);
    }
    // (Each update that kept the boxes was compared with a new layout: verifyPaintOnly.)
    CHECK(Page::paintOnlyMismatches == 0);
    // (Each style pass for a part of the tree was compared with a pass for the document: verifyRestyle.)
    CHECK(Page::restyleMismatches == 0);
    return check::finish("webview");
}
