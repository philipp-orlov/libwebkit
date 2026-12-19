// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Web Platform Tests runner (plan task P8.4). It loads each testharness.js test of WPT folders in the headless view,
// takes the result of each subtest, and prints the passes of each folder.
//
// Usage: webkit_wpt_run <wpt checkout> <folder>... [--jobs N] [--results <file>] [--baseline <file>]
//   --results   write one line for each subtest: "PASS|FAIL|TIMEOUT|NOTRUN|PRECONDITION_FAILED <path> :: <name>",
//               and "HARNESS_<status> <path>" for each file whose harness did not end with OK
//   --baseline  a results file of a run before: each PASS line there that is not a PASS now is a regression (exit 1)
//
// Start the server of the checkout first, with no check of the subdomains (they need /etc/hosts; the runner maps the
// names to 127.0.0.1 itself):
//   echo '{"check_subdomains": false, "server_host": "127.0.0.1"}' > wpt.json
//   cd <wpt checkout> && ./wpt serve --config wpt.json --no-h2

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "net/loader.hpp"
#include "webkit/webkit.hpp"

using namespace webkit;
namespace fs = std::filesystem;

namespace {

const char* const kStatus[] = {"PASS", "FAIL", "TIMEOUT", "NOTRUN", "PRECONDITION_FAILED"};
const char* const kHarness[] = {"OK", "ERROR", "TIMEOUT", "PRECONDITION_FAILED"};

// Posts the result of testharness.js to the handler "wpt": "<harness status>|<status> <name>|..." (the names URL-encoded).
const char* const kReport = R"JS((function () {
    function post(text) { window.webkit.messageHandlers.wpt.postMessage(text); }
    if (typeof add_completion_callback !== 'function') {
        post('9|' + encodeURIComponent([typeof window.add_completion_callback, typeof window.test, document.readyState, document.scripts.length].join(' ')));
        return;
    }
    add_completion_callback(function (tests, status) {
        post([status.status].concat(tests.map(function (t) { return t.status + ' ' + encodeURIComponent(t.name); })).join('|'));
    });
})();)JS";

std::string urlDecode(const std::string& s)
{
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            out += char(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

struct Test
{
    std::string path;  ///< from the root of the checkout, with a leading slash
    std::string url;
    int limitMs = 30000;
};

// The testharness.js tests of a folder: .html files that load testharness.js, and .any.js and .window.js files (as the
// .any.html and .window.html pages that the server makes of them). No support folders, no manual tests, no reftests.
std::vector<Test> findTests(const fs::path& root, const std::string& folder)
{
    std::vector<Test> tests;
    static const std::set<std::string> skipDirs = {"resources", "support", "support-files", "tools", "reference", "crashtests"};
    for (auto it = fs::recursive_directory_iterator(root / folder); it != fs::recursive_directory_iterator(); ++it) {
        const std::string name = it->path().filename().string();
        if (it->is_directory()) {
            if (skipDirs.count(name))
                it.disable_recursion_pending();
            continue;
        }
        std::string page;
        std::string text;
        {
            std::ifstream in(it->path(), std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            text = ss.str();
        }
        auto ends = [&](const char* s) {
            const std::string e(s);
            return name.size() > e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0;
        };
        if (ends(".any.js"))
            page = name.substr(0, name.size() - 3) + ".html";
        else if (ends(".window.js"))
            page = name.substr(0, name.size() - 3) + ".html";
        else if ((ends(".html") || ends(".htm") || ends(".xhtml")) && text.find("/resources/testharness.js") != std::string::npos)
            page = name;
        if (page.empty() || name.find("-manual") != std::string::npos || name.find(".h2.") != std::string::npos)
            continue;
        Test t;
        t.path = "/" + fs::relative(it->path().parent_path(), root).generic_string() + "/" + page;
        const bool https = page.find(".https.") != std::string::npos;
        t.url = (https ? "https://web-platform.test:8443" : "http://web-platform.test:8000") + t.path;
        if (text.find("timeout=long") != std::string::npos || text.find("name=\"timeout\" content=\"long\"") != std::string::npos)
            t.limitMs = 90000;
        tests.push_back(std::move(t));
    }
    std::sort(tests.begin(), tests.end(), [](const Test& a, const Test& b) { return a.path < b.path; });
    return tests;
}

struct Job final : ScriptMessageHandler, NavigationDelegate, UIDelegate, WebViewHost
{
    std::unique_ptr<WebView> view;
    const Test* test = nullptr;
    std::chrono::steady_clock::time_point until;
    std::string report;  ///< empty while it runs
    bool busy = false;

    void didReceiveScriptMessage(UserContentController&, const ScriptMessage& m) override
    {
        if (!busy || !report.empty() || m.frameUrl.rfind("about:", 0) == 0)
            return;  // (the first about:blank of the view runs the user script too)
        // The body is the JSON of a string with no quotes or backslashes in it (the names are URL-encoded).
        report = m.body.size() >= 2 ? m.body.substr(1, m.body.size() - 2) : "1|";
    }
    void consoleMessage(WebView&, int level, const std::string& text) override
    {
        static const bool show = std::getenv("WPT_DEBUG") != nullptr;
        if (show)
            std::fprintf(stderr, "[console %d] %s: %s\n", level, test ? test->path.c_str() : "", text.c_str());
    }
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& e) override
    {
        if (busy && report.empty())
            report = "load " + e.description;
    }
};

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "Usage: webkit_wpt_run <wpt checkout> <folder>... [--jobs N] [--results <file>] [--baseline <file>]\n");
        return 2;
    }
    const fs::path root = argv[1];
    std::vector<std::string> folders;
    std::string resultsFile, baselineFile;
    int jobs = 8;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--jobs" && i + 1 < argc)
            jobs = std::max(1, std::atoi(argv[++i]));
        else if (a == "--results" && i + 1 < argc)
            resultsFile = argv[++i];
        else if (a == "--baseline" && i + 1 < argc)
            baselineFile = argv[++i];
        else
            folders.push_back(a);
    }

    // The names of the server, and its CA (tools/certs/cacert.pem).
    std::vector<std::pair<std::string, std::string>> hosts;
    for (const char* domain : {"web-platform.test", "not-web-platform.test"}) {
        hosts.emplace_back(domain, "127.0.0.1");
        for (const char* sub : {"www", "www1", "www2", "xn--n8j6ds53lwwkrqhv28a", "xn--lve-6lad"})
            hosts.emplace_back(std::string(sub) + "." + domain, "127.0.0.1");
    }
    Loader::setTestNetwork(hosts, (root / "tools" / "certs" / "cacert.pem").string());

    platform::RunLoop& loop = platform::headlessPlatform().runLoop();
    std::vector<std::string> results;
    std::map<std::string, std::pair<int, int>> passes;  // folder -> passed, subtests
    std::map<std::string, int> files, harnessErrors;
    for (const std::string& folder : folders) {
        const std::vector<Test> tests = findTests(root, folder);
        files[folder] = int(tests.size());
        std::vector<std::unique_ptr<Job>> pool;
        for (int j = 0; j < jobs; ++j)
            pool.push_back(std::make_unique<Job>());
        std::size_t next = 0, done = 0;
        auto finish = [&](Job& job) {
            const Test& t = *job.test;
            std::vector<std::string> parts;
            std::string rest = job.report;
            for (std::size_t bar; (bar = rest.find('|')) != std::string::npos; rest.erase(0, bar + 1))
                parts.push_back(rest.substr(0, bar));
            parts.push_back(rest);
            std::string harness = "TIMEOUT";
            if (job.report.rfind("load ", 0) == 0)
                harness = "LOAD_FAILED";
            else if (!job.report.empty() && parts[0] == "9")
                harness = "NO_TESTHARNESS";
            else if (!job.report.empty() && parts[0].size() == 1 && parts[0][0] >= '0' && parts[0][0] <= '3')
                harness = kHarness[parts[0][0] - '0'];
            if (harness != "OK")
                results.push_back("HARNESS_" + harness + " " + t.path);
            if (harness != "OK" && std::getenv("WPT_DEBUG"))
                std::fprintf(stderr, "[report] %s: %s\n", t.path.c_str(), urlDecode(job.report).c_str());
            if (harness != "OK")
                ++harnessErrors[folder];
            for (std::size_t i = 1; i < parts.size() && !job.report.empty() && parts[0] != "9"; ++i) {
                const std::size_t sp = parts[i].find(' ');
                if (sp == std::string::npos)
                    continue;
                const int s = std::atoi(parts[i].substr(0, sp).c_str());
                const std::string status = s >= 0 && s <= 4 ? kStatus[s] : "FAIL";
                results.push_back(status + " " + t.path + " :: " + urlDecode(parts[i].substr(sp + 1)));
                ++passes[folder].second;
                if (s == 0)
                    ++passes[folder].first;
            }
            job.view.reset();
            job.busy = false;
            ++done;
        };
        while (done < tests.size()) {
            for (auto& job : pool) {
                if (job->busy && (!job->report.empty() || std::chrono::steady_clock::now() > job->until))
                    finish(*job);
                if (!job->busy && next < tests.size()) {
                    job->test = &tests[next++];
                    job->report.clear();
                    job->busy = true;
                    job->until = std::chrono::steady_clock::now() + std::chrono::milliseconds(job->test->limitMs);
                    WebViewConfiguration config;
                    config.platform = &platform::headlessPlatform();
                    config.websiteDataStore = WebsiteDataStore::nonPersistentDataStore();
                    config.userContentController = std::make_shared<UserContentController>();
                    config.userContentController->addUserScript(UserScript{kReport, UserScriptInjectionTime::AtDocumentEnd, true});
                    config.userContentController->addScriptMessageHandler(job.get(), "wpt");
                    job->view = std::make_unique<WebView>(config);
                    job->view->navigationDelegate = job.get();
                    job->view->uiDelegate = job.get();
                    job->view->host = job.get();
                    job->view->setFrame(800, 600);
                    job->view->load(URLRequest(job->test->url));
                }
            }
            loop.addTimer(5, [&loop] { loop.stop(); });
            loop.run();
        }
        std::printf("%s: %d of %d subtests pass (%d files, %d with a harness error or timeout)\n", folder.c_str(), passes[folder].first,
                    passes[folder].second, files[folder], harnessErrors[folder]);
        std::fflush(stdout);
    }

    if (!resultsFile.empty()) {
        std::ofstream out(resultsFile);
        for (const std::string& line : results)
            out << line << "\n";
    }
    int status = 0;
    if (!baselineFile.empty()) {
        // A subtest that passed in the baseline and does not pass now: a regression (for the folders of this run).
        std::set<std::string> now(results.begin(), results.end());
        std::ifstream in(baselineFile);
        int regressions = 0;
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("PASS /", 0) != 0)
                continue;
            const std::string path = line.substr(5);
            const bool inRun = std::any_of(folders.begin(), folders.end(), [&](const std::string& f) { return path.rfind("/" + f + "/", 0) == 0; });
            if (inRun && !now.count(line)) {
                std::printf("REGRESSION %s\n", path.c_str());
                ++regressions;
            }
        }
        std::printf("%d regressions against %s\n", regressions, baselineFile.c_str());
        status = regressions ? 1 : 0;
    }
    return status;
}
