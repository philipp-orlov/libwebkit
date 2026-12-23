// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The loader against a local server: redirects, cookies, content encoding; data: and file: URLs; text decoding.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <thread>

#include <http/server.hpp>
#ifdef WEBKIT_WITH_ZIP
#include <zip/zip.hpp>
#endif

#include "net/blocklist.hpp"
#include "net/cookies.hpp"
#include "net/hsts.hpp"
#if WEBKIT_WITH_HTTP_AUTH
#include "net/http_auth.hpp"
#endif
#include "net/loader.hpp"
#include "net/mixed_content.hpp"
#include "net/public_suffix.hpp"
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
    // Cookies with their SameSite, and the Cookie header that a request had.
    server.onGet("/cookie-set", [](http::HttpContext& c) {
        c.header("Set-Cookie", std::string(c.request().queryString) + "=1").text("set");
    });
    server.onGet("/cookie-strict", [](http::HttpContext& c) { c.header("Set-Cookie", "st=1; SameSite=Strict").text("set"); });
    server.onGet("/cookie-echo", [](http::HttpContext& c) { c.text(std::string(c.request().headers.get("cookie"))); });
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
#if WEBKIT_WITH_HTTP_AUTH
    // The Authorization header that a request had comes back as the text; /auth/... wants the login of Basic.
    std::atomic<int> refused{0};
    const auto basic = [&refused](http::HttpContext& c) {
        const std::string sent(c.request().headers.get("authorization"));
        if (sent == "Basic dXNlcjpwYTpzcw==") {  // user:pa:ss
            c.text("in");
            return;
        }
        ++refused;
        c.status(401).header("WWW-Authenticate", "Negotiate, Basic realm=\"the \\\"realm\\\"\", charset=\"UTF-8\"").text("out " + sent);
    };
    server.onGet("/auth/a", basic);
    server.onGet("/auth/b", basic);
    server.onGet("/digest", [](http::HttpContext& c) {
        const std::string sent(c.request().headers.get("authorization"));
        if (sent.empty() || sent.find("nonce=\"old\"") != std::string::npos)
            c.status(401).header("WWW-Authenticate", sent.empty() ? "Digest realm=\"d\", nonce=\"old\", qop=\"auth\""
                                                                  : "Digest realm=\"d\", nonce=\"new\", qop=\"auth\", stale=true").text("no");
        else
            c.text(sent);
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
        Loader loader(loop, std::make_shared<NetworkFetcher>(loop, cookies, nullptr, "", "", nullptr));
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
#if WEBKIT_WITH_HTTP_AUTH
        {
            // The first answer is wrong. Two loads at once: one question for both. Then no question for the same folder.
            std::vector<AuthenticationChallenge> asked;
            bool cancel = false;
            auto fetcher = std::make_shared<NetworkFetcher>(loop, cookies, nullptr, "", "", nullptr);
            fetcher->setAuthenticate([&](const AuthenticationChallenge& c, AuthenticationReply reply) {
                asked.push_back(c);
                reply(!cancel, "user", c.failures == 0 && c.realm != "d" ? "wrong" : "pa:ss");
            });
            Loader with(loop, fetcher);
            int left = 0;
            std::vector<std::string> bodies(8);
            const auto go = [&](std::size_t slot, const std::string& url, const std::string& firstParty, bool top) {
                ++left;
                ResourceRequest now;
                now.url = Url::parse(url);
                now.firstParty = firstParty;
                now.topLevelNavigation = top;
                with.load(std::move(now), [&, slot](ResourceResponse&& r) {
                    bodies[slot] = std::to_string(r.status) + " " + r.body;
                    if (--left == 0)
                        loop.stop();
                });
            };
            // A third party gets no login and asks no question.
            go(0, base + "/auth/a", "other.example", false);
            loop.run();
            CHECK_EQ(bodies[0], "401 out ");
            CHECK_EQ(std::to_string(asked.size()), "0");
            go(1, base + "/auth/a", "127.0.0.1", false);
            go(2, base + "/auth/b", "127.0.0.1", false);
            loop.run();
            CHECK_EQ(bodies[1], "200 in");
            CHECK_EQ(bodies[2], "200 in");
            CHECK(asked.size() >= 2 && asked[0].realm == "the \"realm\"" && asked[0].origin == base && !asked[0].secure && asked[0].failures == 0);
            CHECK(!asked.empty() && asked.back().failures == 1);
            const std::size_t questions = asked.size();
            const int before = refused;
            go(3, base + "/auth/b", "127.0.0.1", false);
            loop.run();
            CHECK_EQ(bodies[3], "200 in");
            CHECK(refused == before && asked.size() == questions);
            // Digest: the login, then the new nonce with no question.
            go(4, base + "/digest", "", true);
            loop.run();
            CHECK(bodies[4].rfind("200 Digest username=\"user\"", 0) == 0 && bodies[4].find("nonce=\"new\"") != std::string::npos);
            CHECK(asked.size() == questions + 1 && asked.back().secure);
            // No login: the page of the server. And the login of the URL, with no question.
            cancel = true;
            auto second = std::make_shared<NetworkFetcher>(loop, cookies, nullptr, "", "", nullptr);
            second->setAuthenticate([&](const AuthenticationChallenge& c, AuthenticationReply reply) { asked.push_back(c), reply(false, "", ""); });
            with.setFetcher(second);
            go(5, base + "/auth/a", "", true);
            loop.run();
            CHECK_EQ(bodies[5], "401 out ");
            const std::size_t now = asked.size();
            go(6, "http://user:pa%3Ass@" + base.substr(7) + "/auth/a", "", true);
            loop.run();
            CHECK_EQ(bodies[6], "200 in");
            CHECK(asked.size() == now);
        }
#endif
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
        // The loader gives the party of each request to the cookie jar.
        CookieJar jar;
        Loader loader(loop, std::make_shared<NetworkFetcher>(loop, jar, nullptr, "", "", nullptr));
        std::string body;
        auto fetch = [&](const std::string& path, const std::string& firstParty, bool navigation = false, const char* method = "GET") {
            ResourceRequest rq;
            rq.url = Url::parse(base + path);
            rq.firstParty = firstParty;
            rq.topLevelNavigation = navigation;
            rq.method = method;
            loader.load(std::move(rq), [&](ResourceResponse&& r) {
                body = r.body;
                loop.stop();
            });
            loop.run();
            return body;
        };
        fetch("/cookie-set?lx", "");
        fetch("/cookie-strict", "");
        CHECK_EQ(fetch("/cookie-echo", ""), "lx=1; st=1");            // a request of the application: the same site
        CHECK_EQ(fetch("/cookie-echo", "127.0.0.1"), "lx=1; st=1");   // a page of the same site
        CHECK_EQ(fetch("/cookie-echo", "other.test"), "");            // a subresource of another site
        CHECK_EQ(fetch("/cookie-echo", "other.test", true), "lx=1");  // a link from another site
        // A cookie that a third party sets is in the partition of the page: only that site sees it.
        fetch("/cookie-set?tp", "www.other.test");
        CHECK_EQ(fetch("/cookie-echo", "other.test"), "tp=1");
        CHECK_EQ(fetch("/cookie-echo", "third.test"), "");
        CHECK_EQ(fetch("/cookie-echo", ""), "lx=1; st=1");
        CHECK_EQ(fetch("/cookie-echo", "other.test", true), "lx=1");
    }
    {
        // HSTS: a host on the list gets https in place of http. A response with http does not put its host on the list.
        HstsList hsts;
        Loader loader(loop, std::make_shared<NetworkFetcher>(loop, cookies, &hsts, "", "", nullptr));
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
        Loader loader(loop, std::make_shared<NetworkFetcher>(loop, cookies, nullptr, "", "", nullptr));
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
    // The site of a host, by the Public Suffix List.
    {
        // A list of tracker hosts: one host for each line, '#' starts a comment; a host and each host under it.
        const Blocklist list("# trackers\ntrack.example\n\n  pixel.test  # the pixel\n");
        CHECK(list.size() == 2);
        CHECK(list.blocks("track.example") && list.blocks("a.b.track.example") && list.blocks("pixel.test"));
        CHECK(!list.blocks("example") && !list.blocks("nottrack.example") && !list.blocks("track.example.com") && !list.blocks(""));
        // The bundled list (EasyPrivacy).
        const Blocklist& bundled = Blocklist::trackers();
        CHECK(bundled.size() > 10000);
        CHECK(bundled.blocks("www.google-analytics.com") && bundled.blocks("googletagmanager.com"));
        CHECK(!bundled.blocks("example.com") && !bundled.blocks("wikipedia.org") && !bundled.blocks("github.com"));
    }
    CHECK_EQ(registrableDomain("www.example.com"), "example.com");
    CHECK_EQ(registrableDomain("example.com"), "example.com");
    CHECK_EQ(registrableDomain("a.b.example.co.uk"), "example.co.uk");
    CHECK_EQ(registrableDomain("co.uk"), "co.uk");
    CHECK_EQ(registrableDomain("com"), "com");
    CHECK_EQ(registrableDomain("localhost"), "localhost");
    CHECK_EQ(registrableDomain("127.0.0.1"), "127.0.0.1");
    CHECK_EQ(registrableDomain("[::1]"), "[::1]");
    CHECK_EQ(registrableDomain("x.user.github.io"), "user.github.io");
    CHECK_EQ(registrableDomain("www.ck"), "www.ck");          // an exception of the wildcard *.ck
    CHECK_EQ(registrableDomain("a.www.ck"), "www.ck");
    CHECK_EQ(registrableDomain("x.foo.bar.ck"), "foo.bar.ck");  // the wildcard: bar.ck is a public suffix
    CHECK_EQ(registrableDomain("city.kobe.jp"), "city.kobe.jp");
    CHECK_EQ(registrableDomain("x.a.unknowntld"), "a.unknowntld");
    CHECK_EQ(registrableDomain("xn--bcher-kva.example"), "xn--bcher-kva.example");
    CHECK(isPublicSuffix("com"));
    CHECK(isPublicSuffix("co.uk"));
    CHECK(isPublicSuffix("github.io"));
    CHECK(isPublicSuffix("bar.ck"));
    CHECK(!isPublicSuffix("www.ck"));
    CHECK(!isPublicSuffix("example.com"));
    CHECK(!isPublicSuffix("localhost"));
    CHECK(!isPublicSuffix("127.0.0.1"));
    // Cookies: SameSite.
    {
        CookieJar jar;
        const Url a = Url::parse("https://a.test/dir/page");
        jar.set(a, "lax=1; Path=/");
        jar.set(a, "strict=1; Path=/; SameSite=Strict");
        jar.set(a, "none=1; Path=/; SameSite=None; Secure");
        jar.set(a, "odd=1; Path=/; SameSite=what");  // (a value that is not known is Lax)
        jar.set(a, "bad=1; Path=/; SameSite=None");  // (None needs Secure)
        CookieContext same{"a.test"};
        CookieContext cross{"b.test"};
        CookieContext link{"b.test", true};
        CookieContext post{"b.test", true, true};
        CHECK_EQ(jar.get(a, same), "lax=1; strict=1; none=1; odd=1");
        CHECK_EQ(jar.get(a, cross), "none=1");
        CHECK_EQ(jar.get(a, link), "lax=1; none=1; odd=1");
        CHECK_EQ(jar.get(a, post), "none=1");
        CHECK_EQ(jar.get(a, CookieContext()), "lax=1; strict=1; none=1; odd=1");
        CHECK_EQ(jar.get(a), "lax=1; strict=1; none=1; odd=1");
        jar.set(a, "sub=1; Path=/; Domain=a.test");
        CHECK_EQ(jar.get(Url::parse("https://www.a.test/"), same), "sub=1");  // (another host of the same site)
        jar.set(a, "hidden=1; Path=/; HttpOnly");
        CookieContext script{"a.test"};
        script.forScript = true;
        CHECK_EQ(jar.get(a, script), "lax=1; strict=1; none=1; odd=1; sub=1");
    }
    // Cookies: Secure and the name prefixes.
    {
        CookieJar jar;
        const Url page = Url::parse("https://a.test/dir/page");
        jar.set(Url::parse("http://a.test/"), "s=1; Secure");
        CHECK_EQ(jar.get(Url::parse("https://a.test/")), "");
        jar.set(page, "__Secure-a=1; Path=/");
        jar.set(page, "__Secure-b=1; Path=/; Secure");
        jar.set(page, "__Host-a=1; Path=/; Secure");
        jar.set(page, "__Host-b=1; Secure");                         // (the path is /dir)
        jar.set(page, "__Host-c=1; Path=/; Secure; Domain=a.test");  // (it has a domain)
        jar.set(page, "__Host-d=1; Path=/");                         // (not Secure)
        jar.set(page, "__host-e=1; Path=/");                         // (the prefix in another case)
        CHECK_EQ(jar.get(page), "__Secure-b=1; __Host-a=1");
        jar.set(Url::parse("https://a.co.uk/"), "wide=1; Domain=co.uk");  // (a public suffix)
        CHECK_EQ(jar.get(Url::parse("https://b.co.uk/")), "");
    }
    // Cookies: the partition of a third party.
    {
        CookieJar jar;
        const Url tracker = Url::parse("https://tracker.test/");
        CookieContext inA{"a.test"};
        CookieContext inB{"b.test"};
        jar.set(tracker, "id=1; SameSite=None; Secure", inA);
        jar.set(tracker, "lax=1", inA);
        CHECK_EQ(jar.get(tracker, inA), "id=1; lax=1");
        CHECK_EQ(jar.get(tracker, inB), "");
        CHECK_EQ(jar.get(tracker, CookieContext()), "");
        CHECK_EQ(jar.get(tracker, CookieContext{"a.test", true}), "");  // (a link from a.test to the tracker: its own page)
        CHECK_EQ(jar.all().at(0).partition, "a.test");
        jar.set(tracker, "id=2; SameSite=None; Secure", inB);
        CHECK_EQ(jar.get(tracker, inB), "id=2");
        CHECK_EQ(jar.get(tracker, inA), "id=1; lax=1");
        // The response of a navigation of the main frame is the first party, also when another site started it.
        jar.set(tracker, "own=1", CookieContext{"a.test", true});
        CHECK_EQ(jar.get(tracker, CookieContext()), "own=1");
        CHECK_EQ(jar.get(tracker, inB), "id=2");
        // Script in a frame of another site.
        CookieContext frame{"a.test"};
        frame.forScript = true;
        jar.set(tracker, "js=1", frame);
        CHECK_EQ(jar.get(tracker, frame), "id=1; lax=1; js=1");
        CHECK_EQ(jar.get(tracker, CookieContext()), "own=1");
    }
    // Cookies: the limits.
    {
        CookieJar jar;
        const Url a = Url::parse("https://a.test/");
        jar.set(a, "big=" + std::string(4096, 'x'));
        CHECK_EQ(jar.get(a), "");
        jar.set(a, "ok=" + std::string(4093, 'x'));
        CHECK(jar.get(a).size() == 4096);
        jar.clear();
        for (int i = 0; i < 185; ++i)
            jar.set(a, "c" + std::to_string(i) + "=1");
        jar.set(Url::parse("https://b.test/"), "other=1");
        CHECK(jar.all().size() == 181);
        CHECK(jar.get(a).rfind("c5=1; ", 0) == 0);  // (the oldest went out)
        jar.clear();
        jar.set(a, "long=1; Max-Age=999999999");
        const std::int64_t limit = std::int64_t(std::time(nullptr)) + 400 * 86400;
        CHECK(jar.all().at(0).expires <= limit + 5 && jar.all().at(0).expires >= limit - 5);
        jar.set(a, "date=1; Expires=Fri, 31 Dec 2100 23:59:59 GMT");
        CHECK(jar.all().at(1).expires <= limit + 5);
    }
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
    // The list of trackers stays while the program ends: a thread of the network (as a worker of Motor's main process
    // that serves a content process) can still ask it during exit().
    std::thread([] {
        for (;;)
            (void)Blocklist::trackers().blocks("ads.doubleclick.net");
    }).detach();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
#if WEBKIT_WITH_HTTP_AUTH
    // The example of RFC 7616 (3.9.1), with MD5 and with SHA-256, and the choice of the strongest challenge.
    {
        const std::string rest = " realm=\"http-auth@example.org\", qop=\"auth, auth-int\", algorithm=";
        const std::string end = ", nonce=\"7ypf/xlj9XXwfDPEoM4URrv/xwf94BcCAzFZH4GiTo0v\", opaque=\"FQhe/qaU925kfnzjCev0ciny7QMkPqMAFRtzCUYo5tdS\"";
        const auto all = parseChallenges("Basic realm=x, Digest" + rest + "MD5" + end + ", Digest" + rest + "SHA-256" + end);
        CHECK_EQ(std::to_string(all.size()), "3");
        HttpLogin login;
        login.user = "Mufasa";
        login.password = "Circle of Life";
        login.challenge = all[1];
        const std::string cnonce = "f2/wE4q74E6zIJEtWaHKaf5wv/H5QzzpXusqGemxURZJ";
        CHECK(authorizationFor(login, "GET", "/dir/index.html", cnonce).find("response=\"8ca523f5e9506fed4657c9700eebdbec\"") != std::string::npos);
        login.challenge = *chooseChallenge(all);
        login.count = 0;
        CHECK(authorizationFor(login, "GET", "/dir/index.html", cnonce)
                  .find("response=\"753927fa0e85d155564e2e272a28d1802ca10daf4496794697cf8db5856cb6c1\"") != std::string::npos);
        CHECK(authorizationFor(login, "GET", "/dir/index.html", cnonce).find("nc=00000002") != std::string::npos);
        CHECK(!chooseChallenge(parseChallenges("Negotiate abc==, NTLM")));
        CHECK(!chooseChallenge(parseChallenges("Digest realm=x, nonce=y, qop=auth-int")));
    }
#endif
    return check::finish("net");
}
