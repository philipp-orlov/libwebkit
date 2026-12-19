// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "base/url.hpp"

#include "check.hpp"

using webkit::Url;

int main()
{
    {
        // The href of a URL is a URL that has the same href (found by fuzz_url: tests/data/regress/url).
        for (const char* s : {"fine://-C:-C:/a//a/b", "x://a:b/", "x://a:/c", "x://h:99999/"}) {
            const Url u = Url::parse(s);
            const Url again = Url::parse(u.href());
            CHECK_EQ(std::string(s) + " " + (u.valid ? u.href() : "invalid") + " " + (again.valid ? again.href() : "invalid"),
                     std::string(s) + " " + (u.valid ? u.href() : "invalid") + " " + (u.valid ? u.href() : "invalid"));
        }
    }
    CHECK_EQ(Url::parse("HTTP://Example.COM:80/a/./b/../c?x=1#top").href(), "http://example.com/a/c?x=1#top");
    CHECK_EQ(Url::parse("https://example.com").href(), "https://example.com/");
    CHECK_EQ(Url::parse("../d/e?q", "http://h/a/b/c").href(), "http://h/a/d/e?q");
    CHECK_EQ(Url::parse("//cdn.example/x.js", "https://site/").href(), "https://cdn.example/x.js");
    CHECK_EQ(Url::parse("?y=2", "http://h/p?x=1#f").href(), "http://h/p?y=2");
    CHECK_EQ(Url::parse("#frag", "http://h/p?x=1").href(), "http://h/p?x=1#frag");
    CHECK_EQ(Url::parse("http://h/a b").href(), "http://h/a%20b");
    CHECK_EQ(Url::parse("http://[::1]:8080/").href(), "http://[::1]:8080/");
    CHECK_EQ(Url::parse("http://0x7f.1/").href(), "http://127.0.0.1/");
    CHECK_EQ(Url::parse("file:///tmp/x.html").href(), "file:///tmp/x.html");
    CHECK_EQ(Url::parse("about:blank").href(), "about:blank");
    CHECK_EQ(Url::parse("data:text/html,<p>hi").href(), "data:text/html,<p>hi");
    CHECK_EQ(Url::parse("https://user:pw@h.com:8443/p").origin(), "https://h.com:8443");
    CHECK(!Url::parse("http://").valid);
    CHECK(!Url::parse("nonsense").valid);
    CHECK_EQ(Url::parse("https://bücher.example/").href(), "https://xn--bcher-kva.example/");
    CHECK_EQ(webkit::percentDecode("a%20b%zz"), "a b%zz");
    return check::finish("url");
}
