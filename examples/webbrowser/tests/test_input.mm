// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The logic of the browser that decides where text goes: what the address field makes of typed text (an address or a
// search), and the name of a downloaded file.

#import "Browser.h"

#include "check.hpp"

using namespace webkit;

namespace {

URLResponse response(const std::string& url, const std::string& disposition = std::string())
{
    URLResponse r;
    r.url = url;
    if (!disposition.empty())
        r.headers.emplace_back("Content-Disposition", disposition);
    return r;
}

}  // namespace

int main()
{
    @autoreleasepool {
        const std::string search = str(searchEngines()[0][1]);  // (no setting: the first engine)
        CHECK_EQ(urlForInput("example.com"), std::string("https://example.com"));
        CHECK_EQ(urlForInput("  example.com/a?b=c "), std::string("https://example.com/a?b=c"));
        CHECK_EQ(urlForInput("https://example.com/x y"), std::string("https://example.com/x y"));
        CHECK_EQ(urlForInput("localhost:8080"), std::string("http://localhost:8080"));
        CHECK_EQ(urlForInput("192.168.1.1"), std::string("http://192.168.1.1"));
        CHECK_EQ(urlForInput("192.168.1.1:8080/x"), std::string("http://192.168.1.1:8080/x"));
        CHECK_EQ(urlForInput("hello world"), search + "hello%20world");
        CHECK_EQ(urlForInput("hello"), search + "hello");
        CHECK_EQ(urlForInput("? example.com"), search + "example.com");
        CHECK_EQ(urlForInput("javascript:alert(1)"), search + "javascript:alert(1)");
        CHECK_EQ(urlForInput("data:text/html,<script>alert(1)</script>"), search + "data:text/html,%3Cscript%3Ealert(1)%3C/script%3E");
        CHECK_EQ(urlForInput("a&b=c+d"), search + "a%26b=c%2Bd");
        CHECK_EQ(urlForInput("~/x.html"), "file://" + str(NSHomeDirectory()) + "/x.html");
        CHECK_EQ(urlForInput("/tmp/x.html"), std::string("file:///tmp/x.html"));
        CHECK_EQ(urlForInput("about:history"), std::string("about:history"));
        CHECK_EQ(urlForInput("   "), std::string());

        // HTTPS first: an http address of a host that is not this computer and not a private numeric address.
        for (const char* url : {"http://example.com/", "http://example.com:8080/x", "http://8.8.8.8/", "http://172.32.0.1/", "http://localhost.example.com/",
                                "http://[2001:db8::1]/", "http://printer.local/"})
            CHECK_EQ(std::string(url) + (needsHttpsFirst(url) ? " yes" : " no"), std::string(url) + " yes");
        for (const char* url : {"https://example.com/", "http://localhost/", "http://localhost:8080/x", "http://app.localhost/", "http://127.0.0.1:3000/",
                                "http://10.1.2.3/", "http://172.16.0.1/", "http://172.31.255.255/", "http://192.168.1.50/", "http://169.254.1.1/",
                                "http://[::1]:8080/", "http://[fe80::1]/", "http://[fd00::1]/", "file:///tmp/x.html", "about:start", "ftp://example.com/", ""})
            CHECK_EQ(std::string(url) + (needsHttpsFirst(url) ? " yes" : " no"), std::string(url) + " no");
        CHECK_EQ(httpsAddress("http://example.com/a?b=c#d"), std::string("https://example.com/a?b=c#d"));
        CHECK_EQ(httpsAddress("http://example.com:80/a"), std::string("https://example.com/a"));
        CHECK_EQ(httpsAddress("http://example.com:8080/a"), std::string("https://example.com:8080/a"));

        // The name of a download: from the header, else from the address; never a path.
        CHECK_EQ(str(downloadFileName(response("https://a.test/files/report.pdf"))), std::string("report.pdf"));
        CHECK_EQ(str(downloadFileName(response("https://a.test/get", "attachment; filename=\"../../x.sh\""))), std::string("x.sh"));
        CHECK_EQ(str(downloadFileName(response("https://a.test/get", "attachment; filename=a.txt; x=y"))), std::string("a.txt"));
        CHECK_EQ(str(downloadFileName(response("https://a.test/get", "attachment; filename=\"/etc/passwd\""))), std::string("passwd"));
        CHECK_EQ(str(downloadFileName(response("https://a.test/get", "attachment; filename=\"..\""))), std::string("download"));
        CHECK_EQ(str(downloadFileName(response("https://a.test/get", "attachment"))), std::string("get"));
        CHECK_EQ(str(downloadFileName(response("https://a.test/"))), std::string("download"));
        CHECK_EQ(str(downloadFileName(response("https://a.test"))), std::string("download"));
    }
    return check::finish("input");
}
