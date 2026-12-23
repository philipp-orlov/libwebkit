// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The features that a build turns on (WEBKIT_WITH_...), on the headless platform: every character is half an em wide.
// A part of a feature that is off checks what the page sees without it.

#include <chrono>
#include <functional>
#include <string>

#if WEBKIT_WITH_EVENT_STREAMS
#include <atomic>
#include <mutex>
#include <thread>

#include "http/server.hpp"
#endif
#include "webkit/webkit.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

platform::RunLoop& loop() { return platform::headlessPlatform().runLoop(); }

bool runUntil(const std::function<bool()>& done, int milliseconds = 3000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!done() && std::chrono::steady_clock::now() < end) {
        loop().addTimer(2, [] { loop().stop(); });
        loop().run();
    }
    return done();
}

struct Host final : WebViewHost
{
    std::string clipboard = "old";
    void writeClipboard(const std::string& text) override { clipboard = text; }
    std::string readClipboard() override { return clipboard; }
};

struct Loaded final : NavigationDelegate
{
    int finished = 0;
    void didFinishNavigation(WebView&, const Navigation&) override { ++finished; }
};

/// A page with a view: input, and script with its result as text.
struct Page
{
    Host host;
    Loaded loaded;
    WebView view;

    Page() : view(configuration())
    {
        view.host = &host;
        view.navigationDelegate = &loaded;
        view.setFrame(800, 600);
    }
    static WebViewConfiguration configuration()
    {
        WebViewConfiguration c;
        c.platform = &platform::headlessPlatform();
        return c;
    }
    void load(const std::string& body, const std::string& url = "https://example.com/")
    {
        const int before = loaded.finished;
        view.loadHTMLString("<!doctype html><style>body { margin: 0; font: 20px/20px x } p, div { margin: 0 }</style><body>" + body, url);
        CHECK(runUntil([&] { return loaded.finished > before; }));
    }
    std::string run(const std::string& source)
    {
        std::string out;
        bool done = false;
        view.evaluateJavaScript(source, [&](const std::string& json, const Error* error) {
            out = error ? "error: " + error->description : json;
            done = true;
        });
        runUntil([&] { return done; });
        return out.size() >= 2 && out.front() == '"' ? out.substr(1, out.size() - 2) : out;
    }
    /// The value of the expression, also of a promise, as text.
    std::string eval(const std::string& source)
    {
        run("delete globalThis.__value; (async () => { try { globalThis.__value = String(await (" + source + ")); } catch (e) { globalThis.__value = 'error: ' + e; } })(); 0");
        runUntil([&] { return run("'__value' in globalThis") == "true"; });
        return run("globalThis.__value");
    }
    void press(float x, float y, int clicks = 1, int modifiers = 0) { view.mouseMove(x, y, 0), view.mouseDown(x, y, MouseButton::Left, clicks, modifiers); }
    void release(float x, float y, int clicks = 1) { view.mouseMove(x, y, 0), view.mouseUp(x, y, MouseButton::Left, clicks, 0); }
    void click(float x, float y, int clicks = 1, int modifiers = 0) { press(x, y, clicks, modifiers), release(x, y, clicks); }
    void key(const std::string& name, int modifiers = 0, const std::string& text = std::string())
    {
        KeyEventInfo k;
        k.key = name;
        k.text = text;
        k.modifiers = modifiers;
        view.keyDown(k);
        view.keyUp(k);
    }
    void type(const std::string& text)
    {
        for (const char c : text)
            key(std::string(1, c), 0, std::string(1, c));
    }
};

void clipboard()
{
    Page p;
    p.load("<button id=b style='position: absolute; left: 0; top: 100px; width: 100px; height: 20px'>x</button><textarea id=t>from a field</textarea>");
#if WEBKIT_WITH_CLIPBOARD
    const std::string attempt = "navigator.clipboard.writeText('new').then(() => 'ok', (e) => e.name)";
    CHECK_EQ(p.eval(attempt), std::string("NotAllowedError"));  // (no click before)
    CHECK_EQ(p.host.clipboard, std::string("old"));
    CHECK_EQ(p.eval("document.execCommand('copy')"), std::string("false"));
    p.click(50, 110);
    CHECK_EQ(p.eval(attempt), std::string("ok"));
    CHECK_EQ(p.host.clipboard, std::string("new"));
    // A page never reads the clipboard.
    CHECK_EQ(p.eval("navigator.clipboard.readText().then(() => 'ok', (e) => e.name)"), std::string("NotAllowedError"));
    CHECK_EQ(p.eval("navigator.clipboard.write([new ClipboardItem({ 'text/plain': new Blob(['item']) })]).then(() => 'ok', (e) => e.name)"), std::string("ok"));
    CHECK_EQ(p.host.clipboard, std::string("item"));
    // The way of the older pages: select a field, then the command.
    CHECK_EQ(p.eval("(t.select(), document.execCommand('copy'))"), std::string("true"));
    CHECK_EQ(p.host.clipboard, std::string("from a field"));
    CHECK_EQ(p.eval("document.queryCommandSupported('copy')"), std::string("true"));
#else
    CHECK_EQ(p.eval("document.execCommand('copy')"), std::string("false"));
    p.click(50, 110);
    p.eval("navigator.clipboard.writeText('new')");
    CHECK_EQ(p.host.clipboard, std::string("old"));
#endif
}

void selection()
{
#if WEBKIT_WITH_SELECTION
    Page p;
    // (A character is 10 px wide, a line is 20 px high. The text has spaces that collapse.)
    p.load("<p id=a>one   two\n   three</p><p id=b>four <b id=c>five</b> six</p><p style='user-select: none'>never</p><p id=d>last</p>");
    p.eval("(window.changes = 0, document.addEventListener('selectionchange', () => ++changes))");
    p.press(40, 10);
    p.release(70, 10);
    CHECK_EQ(p.eval("getSelection().toString()"), std::string("two"));
    CHECK_EQ(p.eval("[getSelection().anchorOffset, getSelection().focusOffset, getSelection().anchorNode === a.firstChild].join()"), std::string("6,9,true"));
    CHECK(runUntil([&] { return p.eval("changes") != "0"; }));
    p.view.copy();
    CHECK_EQ(p.host.clipboard, std::string("two"));
    // Two clicks: a word. Three: the block. A drag back over two blocks. Shift: from the anchor.
    p.click(95, 10, 2);
    CHECK_EQ(p.eval("getSelection().toString()"), std::string("three"));
    p.click(95, 10, 3);
    CHECK_EQ(p.eval("getSelection().toString()"), std::string("one two three"));
    p.press(90, 30);
    p.release(80, 10);
    CHECK_EQ(p.eval("getSelection().toString()"), std::string("three\\n\\nfour five"));
    CHECK_EQ(p.eval("getSelection().direction"), std::string("backward"));
    p.click(0, 10);
    CHECK_EQ(p.eval("getSelection().isCollapsed"), std::string("true"));
    p.click(30, 10, 1, ModifierShift);
    CHECK_EQ(p.eval("getSelection().toString()"), std::string("one"));
    // All: not the text with user-select: none.
    p.view.selectAll();
    CHECK_EQ(p.eval("getSelection().toString()"), std::string("one two three\\n\\nfour five six\\n\\nlast"));
    // Events of the clipboard.
    p.eval("document.addEventListener('copy', (e) => { e.clipboardData.setData('text/plain', 'mine'); e.preventDefault(); }, { once: true })");
    p.view.copy();
    CHECK_EQ(p.host.clipboard, std::string("mine"));
    // Range.
    CHECK_EQ(p.eval("(() => { const r = document.createRange(); r.setStart(b.firstChild, 2); r.setEnd(c.firstChild, 2);"
                    " return [r.toString(), r.commonAncestorContainer.id, r.collapsed].join(); })()"), std::string("ur fi,b,false"));
    CHECK_EQ(p.eval("(() => { const r = document.createRange(); r.setStart(b.firstChild, 2); r.setEnd(c.firstChild, 2);"
                    " const f = document.createElement('i'); f.appendChild(r.cloneContents()); return f.innerHTML; })()"), std::string("ur <b id=\\\"c\\\">fi</b>"));
    CHECK_EQ(p.eval("(() => { const r = document.createRange(); r.setStart(b.firstChild, 2); r.setEnd(c.firstChild, 2);"
                    " r.deleteContents(); return b.innerHTML + r.startOffset; })()"), std::string("fo<b id=\\\"c\\\">ve</b> six1"));
    CHECK_EQ(p.eval("(() => { const r = document.createRange(), q = document.createRange(); r.selectNode(a); q.selectNode(b);"
                    " return [r.compareBoundaryPoints(Range.START_TO_START, q), q.compareBoundaryPoints(Range.END_TO_END, r), r.intersectsNode(b)].join(); })()"),
             std::string("-1,1,false"));
    CHECK_EQ(p.eval("(() => { const r = document.createRange(); r.setStart(a.firstChild, 6); r.setEnd(a.firstChild, 9);"
                    " const q = r.getBoundingClientRect(); return [q.x, q.y, q.width, q.height].join(); })()"), std::string("40,0,30,20"));
    // The selection follows the nodes that go.
    CHECK_EQ(p.eval("(getSelection().setBaseAndExtent(d.firstChild, 1, d.firstChild, 3), d.remove(), getSelection().isCollapsed)"), std::string("true"));
    // A link: a press and a release are a click, not a selection.
    p.load("<a href='#x' id=l>a link</a>");
    p.click(20, 10);
    CHECK(runUntil([&] { return p.eval("location.hash") == "#x"; }));
#else
    Page p;
    p.load("<p id=a>one two</p>");
    p.press(0, 10);
    p.release(30, 10);
    CHECK_EQ(p.eval("getSelection().toString()"), std::string(""));
#endif
}

#if WEBKIT_WITH_EDITING
/// The content of the host, with | at the caret or [ ] around the selection.
std::string content(Page& p)
{
    return p.eval("(() => { const s = getSelection(), r = s.rangeCount ? s.getRangeAt(0) : null; let out = '';"
                  " const at = (n, o) => { if (!r) return ''; const a = r.startContainer === n && r.startOffset === o, b = r.endContainer === n && r.endOffset === o;"
                  "   return a && b ? '|' : a ? '[' : b ? ']' : ''; };"
                  " const walk = (n) => { if (n.nodeType === 3) { for (let i = 0; i <= n.data.length; ++i) out += at(n, i) + (n.data[i] === '\\u00a0' ? '_' : n.data[i] || ''); return; }"
                  "   [...n.childNodes].forEach((c, i) => { out += at(n, i); if (c.nodeType === 1) { const h = c.cloneNode(false).outerHTML, e = h.lastIndexOf('</');"
                  "     out += (e < 0 ? h : h.slice(0, e)).replace(/\"/g, \"'\"); walk(c); if (e >= 0) out += h.slice(e); } else walk(c); }); out += at(n, n.childNodes.length); };"
                  " walk(document.getElementById('e')); return out; })()");
}

void editing()
{
    Page p;
    const auto start = [&](const std::string& html, float x = 5, float y = 10) {
        p.load("<div id=e contenteditable>" + html + "</div>");
        p.eval("(window.log = [], ['beforeinput', 'input'].forEach((t) => e.addEventListener(t, (v) => log.push(t[0] + ':' + v.inputType))))");
        p.click(x, y);
    };
    const auto command = [&](const std::string& name, const std::string& value = "null") { return p.eval("document.execCommand('" + name + "', false, " + value + ")"); };
    const auto select = [&](const std::string& from, const std::string& to) { p.eval("getSelection().setBaseAndExtent(" + from + ", " + to + ")"); };

    // An empty host has a line for the caret, and takes text.
    start("");
    CHECK_EQ(p.eval("[e.offsetHeight, document.activeElement === e, e.isContentEditable].join()"), std::string("20,true,true"));
    p.type("ab");
    CHECK_EQ(content(p), std::string("ab|"));
    CHECK_EQ(p.eval("log.join(' ')"), std::string("b:insertText i:insertText b:insertText i:insertText"));
    p.type(" ");
    CHECK_EQ(content(p), std::string("ab_|"));  // (a space at the end shows)
    p.type("c");
    CHECK_EQ(content(p), std::string("ab c|"));
    // The arrows, and text at the caret.
    p.key("ArrowLeft");
    p.key("ArrowLeft");
    p.type("X");
    CHECK_EQ(content(p), std::string("abX| c"));
    p.key("Home");
    p.key("Delete");
    CHECK_EQ(content(p), std::string("|bX c"));
    p.key("End");
    p.key("Backspace");
    p.key("Backspace");
    CHECK_EQ(content(p), std::string("bX|"));
    // Undo and redo.
    CHECK_EQ(command("undo"), std::string("true"));
    CHECK_EQ(p.eval("e.textContent.replace(/\\u00a0/g, '_')"), std::string("bX_"));
    CHECK_EQ(command("redo"), std::string("true"));
    CHECK_EQ(content(p), std::string("bX|"));

    // Paragraphs: split and join.
    start("<p>onetwo</p><p>three</p>", 30);
    p.key("Enter");
    CHECK_EQ(content(p), std::string("<p>one</p><p>|two</p><p>three</p>"));
    p.key("Backspace");
    CHECK_EQ(content(p), std::string("<p>one|two</p><p>three</p>"));
    p.key("End");
    p.key("Delete");
    CHECK_EQ(content(p), std::string("<p>onetwo|three</p>"));
    p.key("End");
    p.key("Enter");
    CHECK_EQ(content(p), std::string("<p>onetwothree</p><p>|<br></p>"));
    p.type("x");
    CHECK_EQ(content(p), std::string("<p>onetwothree</p><p>x|</p>"));
    p.key("ArrowUp");
    CHECK_EQ(content(p), std::string("<p>o|netwothree</p><p>x</p>"));
    p.key("ArrowDown");
    CHECK_EQ(content(p), std::string("<p>onetwothree</p><p>x|</p>"));
    p.key("Enter", ModifierShift);
    CHECK_EQ(content(p), std::string("<p>onetwothree</p><p>x<br>|<br></p>"));
    // A selection over two blocks.
    start("<p id=a>first</p><p id=b>second</p>");
    select("a.firstChild, 2", "b.firstChild, 3");
    p.type("-");
    CHECK_EQ(content(p), std::string("<p id='a'>fi-|ond</p>"));
    CHECK_EQ(command("undo"), std::string("true"));
    CHECK_EQ(p.eval("e.innerHTML.replace(/\"/g, '')"), std::string("<p id=a>first</p><p id=b>second</p>"));

    // Styles.
    start("<p id=a>one two three</p>");
    select("a.firstChild, 4", "a.firstChild, 7");
    CHECK_EQ(p.eval("document.queryCommandState('bold')"), std::string("false"));
    CHECK_EQ(command("bold"), std::string("true"));
    CHECK_EQ(content(p), std::string("<p id='a'>one <b>[two]</b> three</p>"));
    CHECK_EQ(p.eval("document.queryCommandState('bold')"), std::string("true"));
    CHECK_EQ(command("italic"), std::string("true"));
    CHECK_EQ(p.eval("a.innerHTML"), std::string("one <b><i>two</i></b> three"));
    CHECK_EQ(command("bold"), std::string("true"));
    CHECK_EQ(p.eval("a.innerHTML"), std::string("one <i>two</i> three"));
    start("<p id=a><b>one two three</b></p>");
    select("a.firstChild.firstChild, 4", "a.firstChild.firstChild, 7");
    CHECK_EQ(command("bold"), std::string("true"));
    CHECK_EQ(p.eval("a.innerHTML"), std::string("<b>one </b>two<b> three</b>"));
    CHECK_EQ(command("foreColor", "'#ff0000'"), std::string("true"));
    CHECK_EQ(p.eval("[a.children[1].localName, getComputedStyle(a.children[1]).color, document.queryCommandValue('foreColor')].join('/')"), std::string("span/rgb(255, 0, 0)/rgb(255, 0, 0)"));
    // A style at a caret is for the next text.
    start("ab", 20);
    p.key("b", ModifierControl);
    p.type("cd");
    CHECK_EQ(content(p), std::string("ab<b>cd|</b>"));

    // Lists.
    start("<p id=a>one</p><p id=b>two</p>");
    select("a.firstChild, 0", "b.firstChild, 3");
    CHECK_EQ(command("insertUnorderedList"), std::string("true"));
    CHECK_EQ(content(p), std::string("<ul><li>[one</li><li>two]</li></ul>"));
    CHECK_EQ(p.eval("document.queryCommandState('insertUnorderedList')"), std::string("true"));
    p.eval("getSelection().collapseToEnd()");
    p.key("Enter");
    CHECK_EQ(content(p), std::string("<ul><li>one</li><li>two</li><li>|<br></li></ul>"));
    p.key("Enter");
    CHECK_EQ(content(p), std::string("<ul><li>one</li><li>two</li></ul><div>|<br></div>"));
    // Blocks and links.
    start("<div id=a>title</div>");
    CHECK_EQ(command("formatBlock", "'<h2>'"), std::string("true"));
    CHECK_EQ(p.eval("[e.firstChild.localName, document.queryCommandValue('formatBlock')].join()"), std::string("h2,h2"));
    start("<p id=a>see this</p>");
    select("a.firstChild, 4", "a.firstChild, 8");
    CHECK_EQ(command("createLink", "'https://a.example/'"), std::string("true"));
    CHECK_EQ(p.eval("a.innerHTML.replace(/\"/g, '')"), std::string("see <a href=https://a.example/>this</a>"));
    p.click(60, 10);  // (a click on a link in the host opens nothing)
    CHECK_EQ(p.eval("location.href"), std::string("https://example.com/"));
    CHECK_EQ(command("unlink"), std::string("true"));
    CHECK_EQ(p.eval("a.innerHTML"), std::string("see this"));

    // The clipboard: copy, cut and paste, and the events of an editor that does it itself.
    start("<p id=a>cut me</p>");
    select("a.firstChild, 0", "a.firstChild, 4");
    p.view.cut();
    CHECK_EQ(p.host.clipboard, std::string("cut "));
    CHECK_EQ(content(p), std::string("<p id='a'>|me</p>"));
    p.host.clipboard = "x\ny";
    p.view.paste();
    CHECK_EQ(p.eval("[...e.children].map((n) => n.textContent).join('|')"), std::string("x|yme"));
    p.eval("e.addEventListener('paste', (v) => { log.push(v.clipboardData.getData('text/plain')); v.preventDefault(); })");
    p.host.clipboard = "seen";
    p.view.paste();
    CHECK_EQ(p.eval("[log[log.length - 1], e.textContent].join()"), std::string("seen,xyme"));
    // beforeinput cancels.
    start("<p>no</p>");
    p.eval("e.addEventListener('beforeinput', (v) => v.preventDefault())");
    p.type("z");
    CHECK_EQ(p.eval("e.textContent"), std::string("no"));
    // The parts that are not editable.
    p.load("<div id=e contenteditable>ab<span contenteditable=false>cd</span></div><p id=q>out</p>");
    p.click(35, 10);
    CHECK_EQ(p.eval("[document.querySelector('span').isContentEditable, q.isContentEditable].join()"), std::string("false,false"));
    p.click(5, 30);
    p.type("z");
    CHECK_EQ(p.eval("document.body.textContent"), std::string("abcdout"));
    CHECK_EQ(command("bold"), std::string("false"));
}
#endif

#if WEBKIT_WITH_EVENT_STREAMS
/// EventSource, and a fetch whose body comes piece by piece.
void eventStreams()
{
    http::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.ioThreads = 1;
    http::Server server(config);
    std::atomic<int> opened{0}, closed{0};
    std::mutex mutex;
    std::shared_ptr<http::StreamingConnection> lines;
    server.onStream("/events", [&](http::HttpContext& c, std::shared_ptr<http::StreamingConnection> connection) {
        c.header("Content-Type", "text/event-stream");
        const std::string last(c.request().headers.get("last-event-id"));
        connection->onClose([&] { ++closed; });
        if (++opened == 1)
            connection->post([connection] {
                connection->write(std::string("\xEF\xBB\xBF: note\nretry: 20\nid: 7\ndata: one\ndata:two\n\nevent: named\r\ndata: caf\xC3\xA9\r\n\r\ndata: not whole"));
                connection->post([connection] { connection->close(); });
            });
        else
            connection->post([connection, last] { connection->write("data: last " + last + "\n\n"); });
    });
    server.onStream("/lines", [&](http::HttpContext& c, std::shared_ptr<http::StreamingConnection> connection) {
        c.header("Content-Type", "application/x-ndjson");
        std::lock_guard<std::mutex> lock(mutex);
        lines = connection;
        connection->onClose([&] { ++closed; });
        connection->post([connection] { connection->write(std::string("{\"a\":1}\n")); });
    });
    const auto onLines = [&](std::function<void(http::StreamingConnection&)> what) {
        std::lock_guard<std::mutex> lock(mutex);
        lines->post([connection = lines, what = std::move(what)] { what(*connection); });
    };
    server.onGet("/text", [](http::HttpContext& c) { c.text("plain"); });
    std::thread serverThread([&] { server.run(); });
    for (int i = 0; i < 500 && server.boundPort() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const std::string base = "http://127.0.0.1:" + std::to_string(server.boundPort());

    Page p;
    p.load("<p>x</p>", base + "/page");
    p.run("window.log = []; window.s = new EventSource('/events'); s.onopen = () => log.push('open' + s.readyState);"
           "s.onmessage = (e) => log.push(e.data + '/' + e.lastEventId + '/' + (e.origin === location.origin));"
           "s.addEventListener('named', (e) => log.push('named ' + e.data)); s.onerror = () => log.push('error' + s.readyState); 0");
    CHECK(runUntil([&] { return p.eval("log.length") == "6"; }));
    CHECK_EQ(p.eval("log.join().replace('\\n', '+')"), std::string("open1,one+two/7/true,named caf\xC3\xA9,error0,open1,last 7/7/true"));
    p.run("s.close()");
    CHECK_EQ(p.eval("[s.readyState, s.url === location.origin + '/events', s.withCredentials, EventSource.CLOSED].join()"), std::string("2,true,false,2"));
    CHECK(runUntil([&] { return closed == 2; }));  // (the server sees the end)
    // A response of another type ends it.
    p.run("log = []; s = new EventSource('/text'); s.onerror = () => log.push('error' + s.readyState); 0");
    CHECK(runUntil([&] { return p.eval("log.join()") == "error2"; }));

    p.run("log = []; window.a = new AbortController(); fetch('/lines', { signal: a.signal }).then(async (r) => { window.reader = r.body.getReader();"
           " const d = new TextDecoder(); for (;;) { const { value, done } = await reader.read(); if (done) break; log.push(d.decode(value).replace(/[^a-z0-9]/g, '')); } log.push('done'); })"
           ".catch((e) => log.push(e.name)); 0");
    CHECK(runUntil([&] { return p.eval("log.join()") == "a1"; }));
    onLines([](http::StreamingConnection& c) { c.write(std::string("{\"b\":2}\n")); });
    CHECK(runUntil([&] { return p.eval("log.length") == "2"; }));
    onLines([](http::StreamingConnection& c) { c.close(); });
    CHECK(runUntil([&] { return p.eval("log.join()") == "a1,b2,done"; }));
    CHECK_EQ(p.eval("fetch('/text').then((r) => r.text())"), std::string("plain"));
    // An abort stops it at the server; so does a new document.
    closed = 0;
    p.run("log = []; fetch('/lines', { signal: a.signal }).then((r) => r.text()).catch((e) => log.push(e.name)); 0");
    CHECK(runUntil([&] { std::lock_guard<std::mutex> lock(mutex); return opened == 2 && lines != nullptr; }));
    runUntil([] { return false; }, 100);
    p.run("a.abort()");
    CHECK(runUntil([&] { return closed == 1 && p.eval("log.join()") == "AbortError"; }));
    p.run("s = new EventSource('/events'); 0");
    CHECK(runUntil([&] { return p.eval("s.readyState") == "1"; }));
    p.load("<p>y</p>", base + "/other");
    CHECK(runUntil([&] { return closed == 2; }));
    server.stop();
    serverThread.join();
}
#endif

}  // namespace

int main()
{
    clipboard();
    selection();
#if WEBKIT_WITH_EDITING
    editing();
#endif
#if WEBKIT_WITH_EVENT_STREAMS
    eventStreams();
#endif
    return check::finish("features");
}
