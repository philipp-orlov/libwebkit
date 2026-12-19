// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The loader against a local server: redirects, cookies, content encoding; data: and file: URLs; text decoding.

#include <atomic>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <thread>

#include <http/server.hpp>
#ifdef WEBKIT_WITH_ZIP
#include <zip/zip.hpp>
#endif

#include "net/cookies.hpp"
#include "net/hsts.hpp"
#include "net/loader.hpp"
#include "net/mixed_content.hpp"
#include "net/referrer.hpp"
#include "net/tracking_params.hpp"
#include "webkit/platform.hpp"

#include "check.hpp"

using namespace webkit;

int main()
{
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config);
    server.onGet("/page", [](http::HttpContext& c) { c.text("<p>hello</p>", "text/html; charset=utf-8"); });
    server.onGet("/redirect", [](http::HttpContext& c) { c.status(302).header("Location", "/page").text(""); });
    server.onGet("/loop", [](http::HttpContext& c) { c.status(302).header("Location", "/loop").text(""); });
    server.onGet("/set", [](http::HttpContext& c) {
        http::CookieOptions a;
        a.name = "a";
        a.value = "1";
        a.httpOnly = false;
        http::CookieOptions h;
        h.name = "h";
        h.value = "2";
        c.setCookie(a).setCookie(h).text("ok");
    });
    server.onGet("/echo", [](http::HttpContext& c) { c.text(std::string(c.request().headers.get("cookie"))); });
    server.onGet("/hsts", [](http::HttpContext& c) { c.header("Strict-Transport-Security", "max-age=1000").text("plain"); });
    server.onGet("/gpc", [](http::HttpContext& c) {
        c.text(std::string(c.request().headers.get("sec-gpc")) + "|" + std::string(c.request().headers.get("dnt")));
    });
    server.onGet("/latin", [](http::HttpContext& c) { c.text("caf\xE9", "text/plain; charset=iso-8859-1"); });
#ifdef WEBKIT_WITH_ZIP
    server.onGet("/gzip", [](http::HttpContext& c) {
        std::string z;
        zip::deflate(zip::Format::Gzip, std::string(1000, 'x'), z);
        c.header("Content-Encoding", "gzip").text(z);
    });
#endif
    std::thread serverThread([&] { server.run(); });
    for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::string base = "http://127.0.0.1:" + std::to_string(server.boundPort());

    platform::RunLoop& loop = platform::headlessPlatform().runLoop();
    CookieJar cookies;
    std::vector<std::string> results(9);
    int pending = 0;
    {
        Loader loader(loop, cookies);
        auto get = [&](std::size_t slot, const std::string& url, std::function<void(ResourceResponse&)> then = {}) {
            ++pending;
            ResourceRequest rq;
            rq.url = Url::parse(url);
            loader.load(std::move(rq), [&, slot, then](ResourceResponse&& r) {
                results[slot] = std::to_string(r.status) + " " + r.mimeType + " " + r.body;
                if (r.status == 0)
                    results[slot] = "error " + r.error;
                if (then)
                    then(r);
                if (--pending == 0)
                    loop.stop();
            });
        };
        get(0, base + "/redirect", [&](ResourceResponse& r) {
            CHECK(r.redirected);
            CHECK_EQ(r.url.path, "/page");
        });
        get(1, base + "/set", [&](ResourceResponse&) { get(2, base + "/echo"); });
        get(3, "data:text/plain;base64,aGVsbG8=");
        get(4, "data:,a%20b");
        std::string path = "/tmp/webkit_test_net.html";
        std::ofstream(path) << "<b>file</b>";
        get(5, "file://" + path);
#ifdef WEBKIT_WITH_ZIP
        get(6, base + "/gzip");
#endif
        get(7, base + "/loop");
        get(8, base + "/latin", [&](ResourceResponse& r) { CHECK_EQ(decodeText(r.body, r.charset, false), "caf\xC3\xA9"); });
        // A canceled load does not report.
        ResourceRequest rq;
        rq.url = Url::parse(base + "/page");
        const auto id = loader.load(std::move(rq), [&](ResourceResponse&&) { CHECK(false); });
        loader.cancel(id);
        loop.run();
        std::remove(path.c_str());
        // A load that the caller waits for: redirects and cookies as in the others; data: URLs in place.
        auto loadNow = [&](const std::string& url) {
            ResourceRequest now;
            now.url = Url::parse(url);
            return loader.loadNow(std::move(now));
        };
        ResourceResponse r = loadNow(base + "/redirect");
        CHECK_EQ(std::to_string(r.status) + " " + r.url.path + " " + r.body, "200 /page <p>hello</p>");
        CHECK_EQ(loadNow(base + "/echo").body, "a=1; h=2");
        CHECK_EQ(loadNow("data:,x").body, "x");
        // The callback of a load stays on the main thread: the network thread makes and drops no copy of it (it holds
        // objects of the main thread). cancelAll drops the callbacks at once.
        struct Tracker
        {
            std::thread::id main = std::this_thread::get_id();
            std::atomic<bool>* offMain;
            std::atomic<int>* live;
            Tracker(std::atomic<bool>* o, std::atomic<int>* l) : offMain(o), live(l) { ++*live; }
            Tracker(const Tracker& t) : main(t.main), offMain(t.offMain), live(t.live) { see(); ++*live; }
            ~Tracker() { see(); --*live; }
            void see() const { if (std::this_thread::get_id() != main) *offMain = true; }
        };
        std::atomic<bool> offMain{false};
        std::atomic<int> live{0};
        ResourceRequest tracked;
        tracked.url = Url::parse(base + "/page");
        loader.load(std::move(tracked), [t = Tracker(&offMain, &live), &loop](ResourceResponse&&) { loop.stop(); });
        loop.run();
        CHECK(!offMain);
        CHECK(live == 0);
        for (int i = 0; i < 2; ++i) {
            ResourceRequest late;
            late.url = Url::parse(base + "/page");
            loader.load(std::move(late), [t = Tracker(&offMain, &live)](ResourceResponse&&) { CHECK(false); });
        }
        CHECK(live == 2);
        loader.cancelAll(0);
        CHECK(live == 0);
    }
    {
        // HSTS: a host on the list gets https in place of http. A response with http does not put its host on the list.
        HstsList hsts;
        Loader loader(loop, cookies);
        loader.setHsts(&hsts);
        const std::string local = "http://localhost:" + std::to_string(server.boundPort());
        ResourceResponse got;
        auto fetch = [&](const std::string& url) {
            ResourceRequest rq;
            rq.url = Url::parse(url);
            rq.timeoutMs = 3000;
            loader.load(std::move(rq), [&](ResourceResponse&& r) {
                got = std::move(r);
                loop.stop();
            });
            loop.run();
        };
        fetch(local + "/hsts");
        CHECK(got.status == 200);
        CHECK_EQ(got.url.scheme, "http");
        CHECK(!hsts.has("localhost", 0));
        hsts.set("localhost", "max-age=1000", std::time(nullptr));
        fetch(local + "/hsts");
        CHECK(got.status == 0);  // (the server has no TLS)
        CHECK_EQ(got.url.href(), "https://localhost:" + std::to_string(server.boundPort()) + "/hsts");
        hsts.clear();
        fetch(local + "/hsts");
        CHECK(got.status == 200);
    }
    {
        // Each request has the Global Privacy Control signal, and no DNT header.
        Loader loader(loop, cookies);
        std::string body;
        ResourceRequest rq;
        rq.url = Url::parse(base + "/gpc");
        loader.load(std::move(rq), [&](ResourceResponse&& r) {
            body = r.body;
            loop.stop();
        });
        loop.run();
        CHECK_EQ(body, "1|");
    }
    server.stop();
    serverThread.join();

    CHECK_EQ(results[0], "200 text/html <p>hello</p>");
    CHECK_EQ(results[1], "200 text/plain ok");
    CHECK_EQ(results[2], "200 text/plain a=1; h=2");
    CHECK_EQ(results[3], "200 text/plain hello");
    CHECK_EQ(results[4], "200 text/plain a b");
    CHECK_EQ(results[5], "200 text/html <b>file</b>");
#ifdef WEBKIT_WITH_ZIP
    CHECK_EQ(results[6], "200 text/plain " + std::string(1000, 'x'));
#endif
    CHECK_EQ(results[7], "302 text/plain ");  // too many redirects: the last response
    CHECK_EQ(cookies.get(Url::parse(base + "/"), true), "a=1");
    // The HSTS list.
    {
        HstsList hsts;
        hsts.set("a.test", "max-age=100; includeSubDomains", 1000);
        CHECK(hsts.has("a.test", 1050));
        CHECK(hsts.has("x.y.a.test", 1050));
        CHECK(!hsts.has("ba.test", 1050));
        CHECK(!hsts.has("test", 1050));
        CHECK(!hsts.has("a.test", 1100));
        hsts.set("b.test", "max-age=\"100\"", 1000);
        CHECK(hsts.has("b.test", 1050));
        CHECK(!hsts.has("x.b.test", 1050));
        hsts.set("b.test", "max-age=0", 1001);
        CHECK(!hsts.has("b.test", 1050));
        hsts.set("127.0.0.1", "max-age=100", 1000);
        CHECK(!hsts.has("127.0.0.1", 1050));
        hsts.set("[::1]", "max-age=100", 1000);
        CHECK(!hsts.has("[::1]", 1050));
        hsts.set("c.test", "includeSubDomains", 1000);
        CHECK(!hsts.has("c.test", 1050));
        hsts.set("d.test", "INCLUDESUBDOMAINS ; MAX-AGE=5", 1000);
        CHECK(hsts.has("x.d.test", 1004));
        hsts.set("e.test", "max-age=abc", 1000);
        CHECK(!hsts.has("e.test", 1001));
        CHECK(hsts.all(1050).size() == 1);  // (a.test; d.test is over)
        HstsList copy;
        for (const HstsList::Entry& e : hsts.all(1050))
            copy.insert(e);
        CHECK(copy.has("x.a.test", 1050));
        hsts.clear();
        CHECK(!hsts.has("a.test", 1050));
    }
    // Mixed content: what a page with https does with a request with http.
    auto mixed = [](const char* page, const char* url, const char* destination) {
        return mixedContentFor(Url::parse(page), Url::parse(url), destination);
    };
    CHECK(mixed("https://a.test/", "http://b.test/x.js", "script") == MixedContent::Block);
    CHECK(mixed("https://a.test/", "http://a.test/x.css", "style") == MixedContent::Block);
    CHECK(mixed("https://a.test/", "http://b.test/f", "empty") == MixedContent::Block);
    CHECK(mixed("https://a.test/", "http://b.test/f", "iframe") == MixedContent::Block);
    CHECK(mixed("https://a.test/", "ws://b.test/s", "websocket") == MixedContent::Block);
    CHECK(mixed("https://a.test/", "http://b.test/i.png", "image") == MixedContent::Upgrade);
    CHECK(mixed("https://a.test/", "http://b.test/v.mp4", "video") == MixedContent::Upgrade);
    CHECK(mixed("https://a.test/", "http://b.test/a.mp3", "audio") == MixedContent::Upgrade);
    CHECK(mixed("https://a.test/", "https://b.test/x.js", "script") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "wss://b.test/s", "websocket") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "data:text/plain,x", "script") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "http://localhost:8080/x.js", "script") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "http://app.localhost/x.js", "script") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "http://127.0.0.1/x.js", "script") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "http://[::1]/x.js", "script") == MixedContent::Allow);
    CHECK(mixed("https://a.test/", "http://127.0.0.1.evil.test/x.js", "script") == MixedContent::Block);
    CHECK(mixed("http://a.test/", "http://b.test/x.js", "script") == MixedContent::Allow);
    CHECK(mixed("blob:https://a.test/1234", "http://b.test/x.js", "script") == MixedContent::Block);
    CHECK(mixed("about:blank", "http://b.test/x.js", "script") == MixedContent::Allow);
    // The Referer of a request, by the policy.
    auto referrer = [](const char* from, const char* to, ReferrerPolicy policy = ReferrerPolicy::Default) {
        return referrerFor(Url::parse(from), Url::parse(to), policy);
    };
    CHECK_EQ(referrer("https://a.test/p?x=1#f", "https://a.test/q"), "https://a.test/p?x=1");
    CHECK_EQ(referrer("https://a.test/p?x=1", "https://b.test/q"), "https://a.test/");
    CHECK_EQ(referrer("https://a.test/p", "http://a.test/q"), "");
    CHECK_EQ(referrer("http://a.test/p", "https://b.test/q"), "http://a.test/");
    CHECK_EQ(referrer("https://user:pw@a.test/p", "https://a.test/q"), "https://a.test/p");
    CHECK_EQ(referrer("about:blank", "https://b.test/q"), "");
    CHECK_EQ(referrer("file:///tmp/x.html", "https://b.test/q"), "");
    CHECK_EQ(referrer("https://a.test/p", "https://a.test/q", ReferrerPolicy::NoReferrer), "");
    CHECK_EQ(referrer("https://a.test/p", "https://a.test/q", ReferrerPolicy::SameOrigin), "https://a.test/p");
    CHECK_EQ(referrer("https://a.test/p", "https://b.test/q", ReferrerPolicy::SameOrigin), "");
    CHECK_EQ(referrer("https://a.test/p", "https://a.test/q", ReferrerPolicy::Origin), "https://a.test/");
    CHECK_EQ(referrer("https://a.test/p", "http://b.test/q", ReferrerPolicy::Origin), "https://a.test/");
    CHECK_EQ(referrer("https://a.test/p", "https://a.test/q", ReferrerPolicy::StrictOrigin), "https://a.test/");
    CHECK_EQ(referrer("https://a.test/p", "http://b.test/q", ReferrerPolicy::StrictOrigin), "");
    CHECK(parseReferrerPolicy("no-referrer", ReferrerPolicy::Default) == ReferrerPolicy::NoReferrer);
    CHECK(parseReferrerPolicy(" Same-Origin ", ReferrerPolicy::Default) == ReferrerPolicy::SameOrigin);
    CHECK(parseReferrerPolicy("no-referrer, strict-origin", ReferrerPolicy::Default) == ReferrerPolicy::StrictOrigin);
    CHECK(parseReferrerPolicy("origin, what", ReferrerPolicy::Default) == ReferrerPolicy::Origin);
    CHECK(parseReferrerPolicy("unsafe-url", ReferrerPolicy::NoReferrer) == ReferrerPolicy::Default);
    CHECK(parseReferrerPolicy("no-referrer-when-downgrade", ReferrerPolicy::NoReferrer) == ReferrerPolicy::Default);
    CHECK(parseReferrerPolicy("", ReferrerPolicy::Origin) == ReferrerPolicy::Origin);
    // The tracking parameters go out of a query; the others keep their order.
    auto clean = [](const char* text) {
        Url url = Url::parse(text);
        removeTrackingParameters(url);
        return url.href();
    };
    CHECK_EQ(clean("https://a.test/p?x=1&utm_source=n&fbclid=abc&y=2"), "https://a.test/p?x=1&y=2");
    CHECK_EQ(clean("https://a.test/p?utm_source=n&gclid=5#top"), "https://a.test/p#top");
    CHECK_EQ(clean("https://a.test/p?fbclid=abc&x=1"), "https://a.test/p?x=1");
    CHECK_EQ(clean("https://a.test/p?x=1&msclkid"), "https://a.test/p?x=1");
    CHECK_EQ(clean("https://a.test/p?x=utm_source&myfbclid=1&UTM_source=2"), "https://a.test/p?x=utm_source&myfbclid=1&UTM_source=2");
    CHECK_EQ(clean("https://a.test/p?a=1&&b=2"), "https://a.test/p?a=1&&b=2");
    CHECK_EQ(clean("https://a.test/p"), "https://a.test/p");
    CHECK_EQ(clean("file:///tmp/x.html?gclid=1"), "file:///tmp/x.html?gclid=1");
    CHECK_EQ(decodeText("<meta charset=windows-1252>\x93q\x94", "", true), "<meta charset=windows-1252>\xE2\x80\x9Cq\xE2\x80\x9D");
    CHECK_EQ(decodeText(std::string_view("\xFF\xFEh\0i\0", 6), "", false), "hi");
    return check::finish("net");
}
