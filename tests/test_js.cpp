// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The script bindings on the headless platform: a test host runs scripts against a parsed page and the results come
// back through console.log.

#include <map>

#include "css/parser.hpp"
#include "dom/document.hpp"
#include "dom/selector_query.hpp"
#include "html/parser.hpp"
#include "js/bindings.hpp"
#include "layout/layout.hpp"
#include "net/cookies.hpp"
#include "net/loader.hpp"
#include "style/resolver.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

class Host final : public ScriptHost, public DocumentClient
{
public:
    Ref<Document> doc{new Document()};
    CookieJar jar;
    Loader net{platform::headlessPlatform().runLoop(),
               std::make_shared<NetworkFetcher>(platform::headlessPlatform().runLoop(), jar, nullptr, "", "", nullptr)};
    std::unique_ptr<Bindings> bindings;
    std::vector<std::string> log;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> stores;
    std::vector<std::string> messages;
    std::string state;
    Url pushed;
    mem::Arena styleArena, layoutArena;
    css::MediaEnvironment mediaEnv;
    Element* focused = nullptr;

    explicit Host(const std::string& html, const char* url = "http://example.test/page/index.html")
    {
        // As the page does it: the bindings hear of each node the parser inserts.
        doc->url = Url::parse(url);
        bindings = std::make_unique<Bindings>(*this, std::vector<std::string>{"native"});
        doc->client = this;
        HtmlParser parser(*doc, false);
        parser.append(html);
        parser.finish();
        while (!parser.done())
            parser.run();
    }
    ~Host() override
    {
        doc->client = nullptr;
        bindings.reset();
    }

    /// Run a script; return the console lines it wrote, joined by '|'.
    std::string run(std::string_view source)
    {
        log.clear();
        bindings->runScript(source, "test.js");
        return joined();
    }
    std::string joined()
    {
        std::string out;
        for (const auto& l : log)
            out += (out.empty() ? "" : "|") + l;
        log.clear();
        return out;
    }
    /// Run the run loop for `ms` milliseconds (timers, loads).
    void spin(double ms)
    {
        auto& loop = platform::headlessPlatform().runLoop();
        loop.addTimer(ms, [&loop] { loop.stop(); });
        loop.run();
    }

    // DocumentClient
    void nodeInserted(Node& node) override { bindings->nodeInserted(node); }
    void nodeRemoved(Node& node, Node& oldParent) override { bindings->nodeRemoved(node, oldParent); }
    void attributeChanged(Element& e, Atom name, const std::string* old) override { bindings->attributeChanged(e, name, old); }
    void styleSheetsChanged(Node&) override { ++sheetChanges; }
    int sheetChanges = 0;
    void characterDataChanged(CharacterData& node, const std::string& old) override { bindings->characterDataChanged(node, old); }
    void stateChanged(Element&) override {}

    // ScriptHost
    Document& document() override { return *doc; }
    platform::Platform& platform() override { return platform::headlessPlatform(); }
    Loader& loader() override { return net; }
    CookieJar& cookies() override { return jar; }
    LayoutBox* updateLayout() override
    {
        std::vector<std::shared_ptr<css::StyleSheet>> sheets;
        std::vector<Element*> styles;
        querySelectorAll(*doc, "style", styles);
        for (Element* e : styles)
            sheets.push_back(css::parseStyleSheet(e->textContent(), doc->url, doc->atoms()));
        StyleEnvironment env;
        env.media = mediaEnv;
        styleArena.reset();
        StyleResolver(*doc, env, styleArena, sheets).resolveDocument();
        layoutArena.reset();
        return layoutDocument(*doc, layoutArena, platform(), mediaEnv.width, mediaEnv.height).root;
    }
    void updateStyle() override { updateLayout(); }
    const css::MediaEnvironment& media() override { return mediaEnv; }
    float viewportWidth() override { return mediaEnv.width; }
    float viewportHeight() override { return mediaEnv.height; }
    float scrollX() override { return 0; }
    float scrollY() override { return 0; }
    void scrollTo(float, float) override {}
    void elementScrolled(Element&) override {}
    void focusElement(Element* e, bool) override { focused = e; }
    Element* focusedElement() override { return focused; }
    void scheduleAnimationFrame() override {}
    void navigate(const Url& url, bool) override { log.push_back("navigate " + url.href()); }
    void reload() override {}
    void historyGo(int) override {}
    int historyLength() override { return 1; }
    void historyPush(const Url& url, const std::string& s, bool) override
    {
        pushed = url;
        state = s;
    }
    std::string historyState() override { return state; }
    std::vector<std::pair<std::string, std::string>>& storage(const std::string& origin, bool session) override
    {
        return stores[origin + (session ? "#s" : "#l")];
    }
    std::vector<std::pair<std::string, std::string>>& databases(const std::string& origin) override { return stores[origin + "#d"]; }
    void consoleMessage(ConsoleLevel level, std::string_view text) override
    {
        // The first line: an error's stack follows it.
        log.push_back((level == ConsoleLevel::Error ? "E:" : "") + std::string(text.substr(0, text.find('\n'))));
    }
    void alert(const std::string& m) override { log.push_back("alert " + m); }
    bool confirm(const std::string&) override { return true; }
    bool prompt(const std::string&, const std::string& d, std::string& r) override
    {
        r = d;
        return true;
    }
    void scriptMessage(const std::string& name, const std::string& body) override { messages.push_back(name + ":" + body); }
    bool openWindow(const Url&, const std::string&) override { return false; }
    void closeWindow() override {}
    std::string userAgent() override { return "Mozilla/5.0 (Test) AppleWebKit/605.1.15"; }
    void titleChanged() override {}
    void submitForm(Element&, Element*) override {}
};

}  // namespace

int main()
{
    {
        // The <title> of an SVG shape in a page is not the title of the document.
        Host h("<!doctype html><body><svg><rect width=1 height=1><title>shape</title></rect></svg>");
        CHECK_EQ(h.run("console.log('[' + document.title + ']')"), "[]");
    }
    {
        Host h("<!doctype html><title>T</title><body><div id=a class='x y'>one<span>two</span></div><ul><li>1<li>2</ul>");
        CHECK_EQ(h.run("console.log(document.title, document.getElementById('a').textContent)"), "T onetwo");
        CHECK_EQ(h.run("console.log(document.querySelectorAll('li').length, document.body.children.length)"), "2 2");
        CHECK_EQ(h.run("const a = document.getElementById('a'); a.classList.add('z'); console.log(a.className, a.classList.contains('y'))"),
                 "x y z true");
        CHECK_EQ(h.run("const p = document.createElement('p'); p.textContent = 'new'; document.body.append(p);"
                       "console.log(document.body.lastElementChild.outerHTML)"),
                 "<p>new</p>");
        CHECK_EQ(h.run("document.body.innerHTML = '<b id=b>bold</b>'; console.log(document.getElementById('b').tagName, document.querySelector('li'))"),
                 "B null");
        CHECK_EQ(h.run("console.log([...document.body.querySelector('b').classList].length, document.documentElement instanceof HTMLElement, document.body instanceof Node)"),
                 "0 true true");
        // Wrappers keep their identity.
        CHECK_EQ(h.run("console.log(document.body === document.querySelector('body'), document.getElementById('b').parentNode === document.body)"),
                 "true true");
        // Expandos live on the wrapper while the node is in the tree.
        CHECK_EQ(h.run("document.getElementById('b').foo = 42; globalThis.gc?.(); console.log(document.getElementById('b').foo)"), "42");
    }
    {
        // A node of another document joins this one when it is inserted: its classes, id, tag and listeners work here.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const d = new DOMParser().parseFromString('<x-tag class=\"k z\" id=q style=\"color: red\">t</x-tag>', 'text/html');"
                       " const e = d.querySelector('x-tag'); let got = 0; e.addEventListener('my-event', () => ++got);"
                       " document.body.appendChild(e); e.dispatchEvent(new Event('my-event'));"
                       " console.log(e.ownerDocument === document, !!document.querySelector('x-tag.k#q'), document.getElementById('q') === e,"
                       " e.matches('.z'), got, e.style.color);"
                       " const f = d.createElement('i'); f.className = 'w'; const a = document.adoptNode(f);"
                       " console.log(a === f, f.ownerDocument === document, f.parentNode, (document.body.append(f), !!document.querySelector('i.w')))"),
                 "true true true true 1 red|true true null true");
    }
    {
        // The className of an SVG element is an SVGAnimatedString; DOMParser gives an SVG document for SVG.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const s = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); const c = s.className;"
                       " c.baseVal = 'a b'; console.log(c === s.className, s.getAttribute('class'), c.animVal, String(c),"
                       " document.createElement('p').className === '');"
                       " const d = new DOMParser().parseFromString('<?xml version=\"1.0\"?><svg xmlns=\"http://www.w3.org/2000/svg\"'"
                       " + ' viewBox=\"0 0 4 4\" class=\"k\"><path d=\"M0 0\"/></svg>', 'image/svg+xml'); const r = d.documentElement;"
                       " document.body.appendChild(r);"
                       " console.log(r.localName, r.namespaceURI, r.getAttribute('viewBox'), r.firstChild.localName, document.querySelector('svg.k') === r)"),
                 "true a b a b [object SVGAnimatedString] true|svg http://www.w3.org/2000/svg 0 0 4 4 path true");
    }
    {
        // WebAssembly (libwasm's wasm::js), made at its first use: a module with add(a, b) and a memory, compiled,
        // instantiated, from a Response, a memory that grows, and a module that does not compile.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const lazy = typeof Object.getOwnPropertyDescriptor(globalThis, 'WebAssembly').get;"
                       " const bytes = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1, 7, 1, 0x60, 2, 0x7f, 0x7f, 1, 0x7f, 3, 2, 1, 0,"
                       " 5, 3, 1, 0, 1, 7, 13, 2, 3, 0x61, 0x64, 0x64, 0, 0, 3, 0x6d, 0x65, 0x6d, 2, 0,"
                       " 10, 9, 1, 7, 0, 0x20, 0, 0x20, 1, 0x6a, 0x0b]);"
                       " const m = new WebAssembly.Module(bytes), i = new WebAssembly.Instance(m), mem = i.exports.mem;"
                       " const before = mem.buffer.byteLength; mem.grow(1);"
                       " try { new WebAssembly.Module(new Uint8Array([0, 0x61, 0x73, 0x6d, 2, 0, 0, 0])); }"
                       " catch (e) { console.log(e instanceof WebAssembly.CompileError, e.name); }"
                       " WebAssembly.instantiateStreaming(new Response(bytes)).then(({ instance }) => console.log(lazy,"
                       " WebAssembly.validate(bytes), WebAssembly.validate(new Uint8Array([1, 2])), i.exports.add(2, 40),"
                       " WebAssembly.Module.exports(m).map((e) => e.name + ':' + e.kind).join(), before, mem.buffer.byteLength,"
                       " instance.exports.add(-1, 1), String(WebAssembly)))"),
                 "true CompileError|function true false 42 add:function,mem:memory 65536 131072 0 [object WebAssembly]");
    }
    {
        // The event handler properties: of an element, the document and the window; a value that is no function is null;
        // elements, SVG elements and the document share the accessors; the helpers that make them are gone.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const d = (o, n) => Object.getOwnPropertyDescriptor(o, n);"
                       " const b = document.createElement('b'); let n = 0; b.onclick = () => n++; b.click(); b.onclick = 'x';"
                       " window.onmessage = () => {}; document.onclick = () => {};"
                       " console.log(n, b.onclick, typeof window.onmessage, document.onreadystatechange, 'onreadystatechange' in b,"
                       " typeof document.onclick, window.onclick, d(HTMLElement.prototype, 'onclick').get === d(Document.prototype, 'onclick').get,"
                       " d(Window.prototype, 'onclick').enumerable, typeof __handlerGet, typeof __handlerNames)"),
                 "1 null function null false function null true true undefined undefined");
    }
    {
        // The CSS properties of a style declaration, by each of their names: camelCase, dashed, the -webkit- forms and
        // cssFloat; the names of one property share its accessors; the helpers that make them are gone.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const s = document.createElement('p').style;"
                       " const d = (n) => Object.getOwnPropertyDescriptor(CSSStyleDeclaration.prototype, n);"
                       " s.cssFloat = 'left'; s['background-color'] = 'red'; s.WebkitTransform = 'scale(2)'; s.opacity = 0.5; s.width = 5;"
                       " console.log(s.float, s.backgroundColor, s.transform, s.opacity, s.width === '', d('cssFloat').get === d('float').get,"
                       " d('marginTop').set === d('margin-top').set, d('color').enumerable, typeof __styleRead, typeof __styleNames,"
                       " 'gridTemplateColumns' in s, s.getPropertyValue('float'), s.cssText)"),
                 "left red scale(2) 0.5 true true true false undefined undefined true left float: left; background-color: red; transform: scale(2); opacity: 0.5;");
    }
    {
        // The interfaces of the lazy parts of the prelude are accessors on the global until a script reads one: then
        // the part runs and they are its values. A write replaces one; crypto.subtle makes its part too.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const kind = (n) => typeof Object.getOwnPropertyDescriptor(globalThis, n).get;"
                       " const lazy = ['XMLHttpRequest', 'TreeWalker', 'NodeFilter', 'DOMMatrix', 'indexedDB', 'cookieStore', 'CryptoKey'];"
                       " const before = lazy.map(kind).join();"
                       " const w = document.createTreeWalker(document.body, NodeFilter.SHOW_ELEMENT);"
                       " const m = new DOMMatrix([1, 0, 0, 1, 5, 6]);"
                       " console.log(before, w.nextNode().localName, kind('TreeWalker'), kind('NodeFilter'), m.f, kind('DOMMatrix'),"
                       " kind('XMLHttpRequest'), typeof crypto.subtle.digest, kind('CryptoKey'), 'indexedDB' in window,"
                       " Object.keys(window).includes('indexedDB'));"
                       " window.XMLHttpRequest = 5; console.log(XMLHttpRequest, kind('XMLHttpRequestEventTarget'))"),
                 "function,function,function,function,function,function,function p undefined undefined 6 undefined function"
                 " function undefined true false|5 undefined");
    }
    {
        // crypto.subtle.digest: SHA-1 and SHA-2.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const hex = (b) => [...new Uint8Array(b)].map((x) => x.toString(16).padStart(2, '0')).join('');"
                       " const abc = new TextEncoder().encode('abc');"
                       " Promise.all([crypto.subtle.digest('SHA-256', abc), crypto.subtle.digest({ name: 'sha-1' }, abc.buffer),"
                       " crypto.subtle.digest('SHA-384', new DataView(abc.buffer)), crypto.subtle.digest('SHA-512', new Uint8Array(0))])"
                       ".then((r) => console.log(r.map((b) => hex(b).slice(0, 16) + ':' + b.byteLength).join(' ')));"
                       " crypto.subtle.digest('MD5', abc).catch((e) => console.log(e.name));"
                       " crypto.subtle.importKey('raw', abc, 'AES-KW', false, []).catch((e) => console.log(e.name))"),
                 "NotSupportedError|NotSupportedError|ba7816bf8f01cfea:32 a9993e364706816a:20 cb00753f45a35e8b:48 cf83e1357eefb8bd:64");
    }
    {
        // crypto.subtle on libcrypt: HMAC (RFC 4231, case 2), AES-GCM (the zero key and block), AES-CTR (SP 800-38A F.5.1,
        // and a counter of 8 bits that starts again at zero), PBKDF2, HKDF (RFC 5869, case 1), Ed25519 (RFC 8032, test 1),
        // X25519 (RFC 7748, 6.1), the verification of ECDSA and RSA signatures from OpenSSL, the formats, wrapKey, and errors.
        Host h("<p>x</p>");
        CHECK_EQ(h.run(                       "const hex = (b) => [...new Uint8Array(b)].map((x) => x.toString(16).padStart(2, '0')).join('');"
                       " const unhex = (t) => Uint8Array.from(t.match(/../g), (h) => parseInt(h, 16));"
                       " const b64 = (t) => Uint8Array.from(atob(t), (c) => c.charCodeAt(0));"
                       " const text = (t) => new TextEncoder().encode(t);"
                       " const err = (p) => p.then(() => 'none', (e) => e.name);"
                       " const s = crypto.subtle, r = [];"
                       " (async () => {"
                       " const jefe = text('what do ya want for nothing?');"
                       " const hk = await s.importKey('raw', text('Jefe'), { name: 'HMAC', hash: 'SHA-256' }, true, ['sign', 'verify']);"
                       " const mac = await s.sign('HMAC', hk, jefe);"
                       " const hj = await s.exportKey('jwk', hk);"
                       " r.push(hex(mac), await s.verify('HMAC', hk, mac, jefe), await s.verify('HMAC', hk, mac, text('x')), hj.k + ':' + hj.alg, hk.algorithm.length);"
                       " const iv = new Uint8Array(12);"
                       " const gk = await s.importKey('raw', new Uint8Array(16), 'AES-GCM', false, ['encrypt', 'decrypt']);"
                       " const sealed = await s.encrypt({ name: 'AES-GCM', iv }, gk, new Uint8Array(16));"
                       " const bad = new Uint8Array(sealed).slice(); bad[0] ^= 1;"
                       " r.push(hex(sealed), hex(await s.decrypt({ name: 'AES-GCM', iv }, gk, sealed)), await err(s.decrypt({ name: 'AES-GCM', iv }, gk, bad)));"
                       " const ck = await s.importKey('raw', unhex('2b7e151628aed2a6abf7158809cf4f3c'), 'AES-CTR', false, ['encrypt', 'decrypt']);"
                       " const counter = unhex('f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff');"
                       " const plain = unhex('6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51');"
                       " const wrapped = new Uint8Array(await s.encrypt({ name: 'AES-CTR', counter, length: 8 }, ck, plain));"
                       " const second = await s.encrypt({ name: 'AES-CTR', counter: unhex('f0f1f2f3f4f5f6f7f8f9fafbfcfdfe00'), length: 128 }, ck, plain.slice(16));"
                       " r.push(hex(await s.encrypt({ name: 'AES-CTR', counter, length: 128 }, ck, plain)),"
                       "        hex(wrapped.slice(0, 16)) === '874d6191b620e3261bef6864990db6ce' && hex(wrapped.slice(16)) === hex(second),"
                       "        hex(await s.decrypt({ name: 'AES-CTR', counter, length: 8 }, ck, wrapped)) === hex(plain));"
                       " const pk = await s.importKey('raw', text('password'), 'PBKDF2', false, ['deriveBits']);"
                       " const xk = await s.importKey('raw', new Uint8Array(22).fill(11), 'HKDF', false, ['deriveBits', 'deriveKey']);"
                       " const dk = await s.deriveKey({ name: 'HKDF', hash: 'SHA-256', salt: new Uint8Array(0), info: new Uint8Array(0) }, xk,"
                       "                              { name: 'AES-GCM', length: 256 }, false, ['encrypt']);"
                       " r.push(hex(await s.deriveBits({ name: 'PBKDF2', hash: 'SHA-256', salt: text('salt'), iterations: 2 }, pk, 256)),"
                       "        hex(await s.deriveBits({ name: 'HKDF', hash: 'SHA-256', salt: unhex('000102030405060708090a0b0c'), info: unhex('f0f1f2f3f4f5f6f7f8f9') }, xk, 336)),"
                       "        dk.algorithm.length + dk.type + dk.usages);"
                       " const seed = '9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60';"
                       " const ek = await s.importKey('pkcs8', unhex('302e020100300506032b657004220420' + seed), 'Ed25519', true, ['sign']);"
                       " const esig = await s.sign('Ed25519', ek, new Uint8Array(0));"
                       " const epub = await s.importKey('jwk', { kty: 'OKP', crv: 'Ed25519', x: (await s.exportKey('jwk', ek)).x }, 'Ed25519', true, ['verify']);"
                       " r.push(hex(esig).slice(0, 32), await s.verify('Ed25519', epub, esig, new Uint8Array(0)), await s.verify('Ed25519', epub, esig, text('a')),"
                       "        hex(await s.exportKey('spki', epub)), hex(await s.exportKey('pkcs8', ek)) === '302e020100300506032b657004220420' + seed);"
                       " const ak = await s.importKey('pkcs8', unhex('302e020100300506032b656e04220420' + '77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a'),"
                       "                              'X25519', false, ['deriveBits']);"
                       " const bp = await s.importKey('raw', unhex('de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f'), 'X25519', true, []);"
                       " r.push(hex(await s.deriveBits({ name: 'X25519', public: bp }, ak, 256)));"
                       " const ec = await s.importKey('spki', b64('MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEOczm7NKymdrfU7NVigNxBZKWQC9ZWMYTLS1kYfrUbRXtc9HQN8MkE0/h5RjyFpsRcNzqt10ZmvcLGaeDMf1TMQ=='), { name: 'ECDSA', namedCurve: 'P-256' }, true, ['verify']);"
                       " const esg = unhex('246f8a38d8b1aeaf1e1fa0299724e17e0753c53cc48da86f13e9d4b9aa05c2d59a0a103983ac990a6df4814c53822f5d70dbe5e16c3b213ddce452f025d02e1f');"
                       " const ec2 = await s.importKey('jwk', await s.exportKey('jwk', ec), { name: 'ECDSA', namedCurve: 'P-256' }, true, ['verify']);"
                       " r.push(await s.verify({ name: 'ECDSA', hash: 'SHA-256' }, ec, esg, text('webkit')), await s.verify({ name: 'ECDSA', hash: 'SHA-256' }, ec2, esg, text('webkiT')),"
                       "        hex(await s.exportKey('spki', ec2)) === hex(b64('MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEOczm7NKymdrfU7NVigNxBZKWQC9ZWMYTLS1kYfrUbRXtc9HQN8MkE0/h5RjyFpsRcNzqt10ZmvcLGaeDMf1TMQ==')));"
                       " const rk = await s.importKey('spki', b64('MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsJyD5vVgUpcrbgzZqz1rzEmKzr1voYnSwl20ydjKa6ixZeG3XF965e+MisVCEe14W4dENPvyuSC9ySo+kOagZuTLiX7RaxleVxTYEB8TNn5r+0wEJNDBUH7IT595iNtQiWFyfvC3lcKHaZtB0E7/VufxKPSS85L43CglT91WSGUoKIwV/EQM6I6Kjn5Idis7WPvpzffzzC0m4/eHn104mN2xicDHj2bF1+Ub4X3mieFnndEbEtGS2wQHM9ZMXyybJkUjyDT+GR3JQbS24YS94Hni75vf+dbXpvKZZvoq8MKBTwg3EUsowXOvBUKo0yN7Y8Lu3j7Np0WLtiF6ZqdAYQIDAQAB'), { name: 'RSASSA-PKCS1-v1_5', hash: 'SHA-256' }, true, ['verify']);"
                       " const rsig = b64('LAhEqaEQ6PNUUJZDzcDNYfhwfdZqAothacOFGH71PWRGm5nGqZ+EqTVyXZ4xHsyruDE6c8f4YYPw//riw+6D8EA+ghy4HDP/UIIKfw1aiyPLrPXQtPMDA3CcoU/4TBDeJF19tz1vwCCjv/aPo4n2HyuTX/cKJcDQi8q1uFdDGNSm/ZAhvOjtf6qBG3voVsmw9guwbRjYInnk/gzUW3xKL2wh0VUeDZEbj7dE4Ni/UgPGZzY5VPppSi/vnzDnSit+DgBe0h/14UFcOnHDaowJFEypHqIhXbNUjdqRXH9SiFMVmTBxx+zPYR7lDnkOkd7CedUQEp0rzn51UCGIVw08mg==');"
                       " r.push(rk.algorithm.modulusLength, await s.verify('RSASSA-PKCS1-v1_5', rk, rsig, text('webkit')), await s.verify('RSASSA-PKCS1-v1_5', rk, rsig, text('x')),"
                       "        hex(await s.exportKey('spki', rk)) === hex(b64('MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsJyD5vVgUpcrbgzZqz1rzEmKzr1voYnSwl20ydjKa6ixZeG3XF965e+MisVCEe14W4dENPvyuSC9ySo+kOagZuTLiX7RaxleVxTYEB8TNn5r+0wEJNDBUH7IT595iNtQiWFyfvC3lcKHaZtB0E7/VufxKPSS85L43CglT91WSGUoKIwV/EQM6I6Kjn5Idis7WPvpzffzzC0m4/eHn104mN2xicDHj2bF1+Ub4X3mieFnndEbEtGS2wQHM9ZMXyybJkUjyDT+GR3JQbS24YS94Hni75vf+dbXpvKZZvoq8MKBTwg3EUsowXOvBUKo0yN7Y8Lu3j7Np0WLtiF6ZqdAYQIDAQAB')));"
                       " const g = await s.generateKey({ name: 'AES-GCM', length: 256 }, true, ['encrypt', 'wrapKey', 'unwrapKey']);"
                       " const back = await s.unwrapKey('jwk', await s.wrapKey('jwk', hk, g, { name: 'AES-GCM', iv }), g, { name: 'AES-GCM', iv },"
                       "                                { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']);"
                       " const pair = await s.generateKey('Ed25519', false, ['sign', 'verify']);"
                       " r.push(hex(await s.sign('HMAC', back, jefe)) === hex(mac), pair.publicKey.usages + '/' + pair.privateKey.usages,"
                       "        await s.verify('Ed25519', pair.publicKey, await s.sign('Ed25519', pair.privateKey, text('a')), text('a')));"
                       " r.push(await err(s.exportKey('raw', pair.privateKey)), await err(s.sign('HMAC', gk, text('a'))), await err(s.encrypt({ name: 'AES-GCM', iv }, ck, text('a'))),"
                       "        await err(s.importKey('raw', new Uint8Array(5), 'AES-GCM', false, ['encrypt'])), await err(s.generateKey({ name: 'ECDSA', namedCurve: 'P-256' }, false, ['sign'])),"
                       "        await err(s.importKey('raw', text('k'), { name: 'HMAC', hash: 'SHA-256' }, false, ['encrypt'])), await err(Promise.resolve().then(() => new CryptoKey())));"
                       " console.log(r.join(' '));"
                       " })().catch((e) => console.log('failed', e.name, e.message));"),
                 "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843 true false SmVmZQ:HS256 32"
                 " 0388dace60b6a392f328c2b971b2fe78ab6e47d42cec13bdf53a67b21257bddf 00000000000000000000000000000000 OperationError"
                 " 874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff true true"
                 " ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43"
                 " 3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865 256secretencrypt"
                 " e5564300c360ac729086e2cc806e828a true false 302a300506032b6570032100d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a true"
                 " 4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742 true false true 2048 true false true"
                 " true verify/sign true InvalidAccessError InvalidAccessError InvalidAccessError DataError NotSupportedError SyntaxError TypeError");
    }
    {
        // crypto.subtle AES-CBC: SP 800-38A F.2.1 (the first block, then the block of padding) and a value of OpenSSL
        // for a key of 256 bits; data that is not whole blocks, a changed last block and an iv of 12 bytes are refused.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const hex = (b) => [...new Uint8Array(b)].map((x) => x.toString(16).padStart(2, '0')).join('');"
                       " const unhex = (t) => Uint8Array.from(t.match(/../g), (h) => parseInt(h, 16));"
                       " const err = (p) => p.then(() => 'none', (e) => e.name);"
                       " const s = crypto.subtle, r = [];"
                       " (async () => {"
                       " const iv = unhex('000102030405060708090a0b0c0d0e0f'), cbc = { name: 'AES-CBC', iv };"
                       " const k = await s.importKey('raw', unhex('2b7e151628aed2a6abf7158809cf4f3c'), 'AES-CBC', true, ['encrypt', 'decrypt']);"
                       " const plain = unhex('6bc1bee22e409f96e93d7e117393172a');"
                       " const sealed = await s.encrypt(cbc, k, plain);"
                       " r.push(hex(sealed), hex(await s.decrypt(cbc, k, sealed)) === hex(plain), (await s.exportKey('jwk', k)).alg);"
                       " const big = await s.importKey('raw', unhex('603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4'), { name: 'aes-cbc' }, false, ['encrypt', 'decrypt']);"
                       " const small = await s.encrypt(cbc, big, new TextEncoder().encode('abc'));"
                       " r.push(hex(small), new TextDecoder().decode(await s.decrypt(cbc, big, small)), big.algorithm.name + big.algorithm.length);"
                       " const g = await s.generateKey({ name: 'AES-CBC', length: 256 }, true, ['encrypt', 'decrypt']);"
                       " const empty = await s.encrypt(cbc, g, new Uint8Array(0));"
                       " r.push(empty.byteLength, (await s.decrypt(cbc, g, empty)).byteLength, (await s.exportKey('raw', g)).byteLength);"
                       " const bad = new Uint8Array(sealed).slice(); bad[31] ^= 1;"
                       " r.push(await err(s.decrypt(cbc, k, bad)), await err(s.decrypt(cbc, k, new Uint8Array(17))), await err(s.decrypt(cbc, k, new Uint8Array(0))),"
                       "        await err(s.encrypt({ name: 'AES-CBC', iv: new Uint8Array(12) }, k, plain)));"
                       " console.log(r.join(' '));"
                       " })().catch((e) => console.log('failed', e.name, e.message));"),
                 "7649abac8119b246cee98e9b12e9197d8964e0b149c10b7b682e6e39aaeb731c true A128CBC"
                 " 83286afe49594ce405a251bdb203750f abc AES-CBC256"
                 " 16 0 32 OperationError OperationError OperationError OperationError");
    }
    {
        // The 2D context of a canvas: its state, its transform, paths and their points, gradients, image data. The
        // headless platform draws nothing: the pixels stay transparent.
        // An arc whose numbers go out of the range of float (found by fuzz_svg_path, UndefinedBehaviorSanitizer): a line.
        CHECK_EQ(Host("<p>x</p>").run("console.log(typeof new Path2D('M0 0 A1 1 0 0 1 1e38 1e38 Z'), typeof new Path2D('M0 0 A1e-30 1e-30 0 0 1 1 1'))"),
                 std::string("object object"));
        Host h("<p>x</p>");
        CHECK_EQ(h.run("const c = document.createElement('canvas'); const x = c.getContext('2d');"
                       " console.log(x === c.getContext('2d'), c.getContext('webgl'), x.canvas === c, String(x), c.width, c.height);"
                       " x.fillStyle = 'red'; x.strokeStyle = 'rgba(0, 0, 255, 0.5)'; x.fillStyle = 'nonsense'; x.lineWidth = -1;"
                       " x.lineCap = 'round'; x.lineCap = 'bad'; x.font = 'bold 20px Arial'; x.globalCompositeOperation = 'multiply';"
                       " console.log(x.fillStyle, x.strokeStyle, x.lineWidth, x.lineCap, x.font, x.globalCompositeOperation);"
                       " x.save(); x.fillStyle = '#00ff00'; x.translate(10, 20); x.scale(2, 3); const m = x.getTransform(); x.restore();"
                       " console.log(m.a, m.d, m.e, m.f, x.fillStyle, x.getTransform().e);"
                       " x.rect(10, 10, 20, 20); x.translate(100, 0); x.arc(50, 50, 10, 0, Math.PI * 2);"
                       " console.log(x.isPointInPath(15, 15), x.isPointInPath(35, 15), x.isPointInPath(150, 50), x.isPointInPath(50, 50));"
                       " const p = new Path2D('M0 0 H10 V10 H0 Z'); console.log(x.isPointInPath(p, 105, 5), x.isPointInPath(p, 5, 5));"
                       " const g = x.createLinearGradient(0, 0, 10, 0); g.addColorStop(0, 'red'); x.fillStyle = g;"
                       " console.log(x.fillStyle === g, String(g));"
                       " try { g.addColorStop(2, 'red'); } catch (e) { console.log(e.name); }"
                       " const d = x.getImageData(0, 0, 2, 3);"
                       " console.log(d.width, d.height, d.data.length, d.data.every((v) => v === 0), String(d.data).slice(0, 8),"
                       " d instanceof ImageData, x.measureText('abc').width > 0, String(x.measureText('')));"
                       " c.width = 10; console.log(x.fillStyle, x.getTransform().e, c.width, c.getAttribute('width'));"
                       " x.setLineDash([1, 2, 3]); console.log(x.getLineDash().join(), new ImageData(2, 1).data.length);"
                       " for (let i = 0; i < 50; ++i) { const k = document.createElement('canvas').getContext('2d');"
                       " k.fillStyle = k.createLinearGradient(0, 0, 1, 1); k.save(); } globalThis.gc?.()"),
                 "true null true [object CanvasRenderingContext2D] 300 150|#ff0000 rgba(0, 0, 255, 0.5) 1 round bold 20px Arial multiply"
                 "|2 3 10 20 #ff0000 0|true false true false|true false|true [object CanvasGradient]|IndexSizeError"
                 "|2 3 24 true 0,0,0,0, true true [object TextMetrics]|#000000 0 10 10|1,2,3,1,2,3 8");
    }
    {
        // Attribute nodes: createAttribute and setAttributeNode set the attribute; getAttributeNode and
        // removeAttributeNode read and remove it.
        Host h("<p id=p data-x=1>x</p>");
        CHECK_EQ(h.run("const p = document.getElementById('p'); const a = document.createAttribute('Data-OT-Ignore');"
                       " console.log(p.setAttributeNode(a), p.hasAttribute('data-ot-ignore'), p.getAttribute('data-ot-ignore') === '');"
                       " const b = document.createAttribute('data-x'); b.value = '2'; console.log(p.setAttributeNode(b).value, p.dataset.x);"
                       " const n = p.getAttributeNode('id'); console.log(n.name, n.value, p.getAttributeNode('nope'));"
                       " console.log(p.removeAttributeNode(n) === n, p.hasAttribute('id'));"
                       " try { p.removeAttributeNode(n); } catch (e) { console.log(e.name); }"),
                 "null true true|1 2|id p null|true false|NotFoundError");
        // element.attributes is live, with one node per attribute: a loop that removes the first node until none is
        // left ends; a node that left keeps its value.
        CHECK_EQ(h.run("const q = document.createElement('i'); q.setAttribute('a', '1'); q.setAttribute('B', '2');"
                       " const m = q.attributes, first = m[0]; console.log(m.length, m === q.attributes, first === q.getAttributeNode('a'),"
                       " m.b.value, [...m].map(x => x.name).join('+'), Object.prototype.toString.call(m), first instanceof Attr);"
                       " for (const n = q.attributes; n.length;) q.removeAttributeNode(n[0]);"
                       " console.log(m.length, first.value, first.ownerElement, q.attributes.item(0))"),
                 "2 true true 2 a+b [object NamedNodeMap] true|0 1 null null");
        // SVG elements have an interface for each kind; document.implementation is one DOMImplementation.
        CHECK_EQ(h.run("const ns = 'http://www.w3.org/2000/svg', s = document.createElementNS(ns, 'svg'),"
                       " p = document.createElementNS(ns, 'path'), g = document.createElementNS(ns, 'linearGradient');"
                       " const di = document.implementation; console.log([s instanceof SVGSVGElement, s instanceof SVGGraphicsElement,"
                       " p instanceof SVGGeometryElement, p instanceof SVGElement, g instanceof SVGGradientElement,"
                       " Object.prototype.toString.call(p), di === document.implementation, di instanceof DOMImplementation,"
                       " di.createHTMLDocument('t').title].join())"),
                 "true,true,true,true,true,[object SVGPathElement],true,true,t");
        CHECK_EQ(h.run("const sv = document.createElementNS('http://www.w3.org/2000/svg', 'g'); sv.dataset.fooBar = 'z';"
                       " console.log(sv.getAttribute('data-foo-bar'), typeof Object.getOwnPropertyDescriptor(SVGElement.prototype, 'dataset').get)"),
                 "z function");
        // Interface members are on the prototypes, where scripts that wrap them read them.
        CHECK_EQ(h.run("const d = (C, p) => Object.getOwnPropertyDescriptor(C.prototype, p); const x = new XMLHttpRequest();"
                       " d(XMLHttpRequest, 'responseType').set.call(x, 'json'); x.responseType = 'nope'; x.withCredentials = 1;"
                       " const inp = document.createElement('input'); inp.required = true;"
                       " console.log([x.responseType, x.withCredentials, d(HTMLCollection, 'length').get.call(document.body.children),"
                       " typeof d(HTMLAnchorElement, 'ping').get, typeof d(HTMLMediaElement, 'currentSrc').get,"
                       " inp.validity instanceof ValidityState, inp.validity.valid, inp.validity.valueMissing,"
                       " d(ValidityState, 'valid').get.call(document.createElement('input').validity)].join())"),
                 "json,true,1,function,function,true,false,true,true");
        // A node that a script keeps keeps its tree: the body of a parsed document, a node of a detached subtree.
        h.run("window.keptBody = new DOMParser().parseFromString('<p>x</p>', 'text/html').body;"
              " const kd = document.createElement('div'); kd.innerHTML = '<i><b></b></i>'; window.keptB = kd.querySelector('b');");
        h.bindings->context().collectGarbage();
        h.run("for (let i = 0; i < 20000; ++i) ({ a: [i] });");
        h.bindings->context().collectGarbage();
        CHECK_EQ(h.run("console.log(keptBody.parentNode?.nodeName, keptBody.ownerDocument.documentElement === keptBody.parentNode,"
                       " keptB.parentNode?.parentNode?.nodeName)"),
                 "HTML true DIV");
        // Parsed documents that no one keeps still go, with the wrappers of their nodes.
        const auto parse = [&] {
            h.run("for (let i = 0; i < 300; ++i) { const d = new DOMParser().parseFromString('<p>a<b>b</b></p>', 'text/html');"
                  " d.body.firstChild.firstChild.expando = d; }");
            h.bindings->context().collectGarbage();
            return h.bindings->context().stats().liveObjects;
        };
        const auto first = parse();
        for (int i = 0; i < 4; ++i)
            parse();
        CHECK(parse() < first + 200);
        // performance.mark and measure give PerformanceMark and PerformanceMeasure entries, with their detail.
        CHECK_EQ(h.run("const pm = performance.mark('a', { startTime: 5, detail: { k: 1 } }); performance.mark('b', { startTime: 15 });"
                       " const pq = performance.measure('ab', 'a', 'b'), pr = performance.measure('o', { start: 'a', duration: 2, detail: 'd' });"
                       " let bad = ''; try { performance.measure('x', 'nope'); } catch (e) { bad = e.name; }"
                       " console.log([pm instanceof PerformanceMark, pm instanceof PerformanceEntry, pm.detail.k, pq instanceof PerformanceMeasure,"
                       " pq.startTime, pq.duration, pq.detail, pr.startTime, pr.duration, pr.detail, bad,"
                       " performance.getEntriesByType('measure').length, JSON.stringify(pm)].join())"),
                 "true,true,1,true,5,10,,5,2,d,SyntaxError,2,{\"name\":\"a\",\"entryType\":\"mark\",\"startTime\":5,\"duration\":0,\"detail\":{\"k\":1}}");
        // A dataset has what Object.prototype has, under its data attributes.
        CHECK_EQ(h.run("const ds = document.createElement('i'); ds.dataset.token = 't'; ds.setAttribute('data-has-own-property', 'x');"
                       " console.log([ds.dataset.hasOwnProperty, ds.dataset.token, Object.prototype.hasOwnProperty.call(ds.dataset, 'token'),"
                       " 'toString' in ds.dataset, ds.dataset.nope, Object.prototype.toString.call(ds.dataset), ds.dataset instanceof DOMStringMap,"
                       " Object.keys(ds.dataset).join('+')].join())"),
                 "x,t,true,true,,[object DOMStringMap],true,token+hasOwnProperty");
        // A new list of adopted sheets tells the page once; the same list again does not.
        h.sheetChanges = 0;
        h.run("const ah = document.createElement('div'), ar = ah.attachShadow({ mode: 'open' }), as1 = new CSSStyleSheet(), as2 = new CSSStyleSheet();"
              " ar.adoptedStyleSheets = [as1, as2]; ar.adoptedStyleSheets = [as1, as2]; ar.adoptedStyleSheets.push(as2);");
        CHECK(h.sheetChanges == 2);
        // The names of transitions, animations and 3D transforms are in a style, camelCase, dashed and -webkit- (scripts test them).
        CHECK_EQ(h.run("const st = document.createElement('a').style; console.log(['transitionTimingFunction', 'transition-timing-function',"
                       " 'WebkitTransitionTimingFunction', 'webkitTransitionDuration', 'backfaceVisibility', 'WebkitBackfaceVisibility',"
                       " 'perspective', 'transformOrigin', 'animationName'].map((n) => n in st).join())"),
                 "true,true,true,true,true,true,true,true,true");
        // The handler properties of FileReader and MessagePort see the target of the event.
        h.run("const fr = new FileReader(); fr.onload = (e) => console.log(e.target === fr, e.currentTarget === fr, e.target.result);"
              " fr.readAsText(new Blob(['abc'])); const mc = new MessageChannel();"
              " mc.port2.onmessage = (e) => console.log(e.target === mc.port2, e.data); mc.port1.postMessage('m');");
        h.spin(30);
        CHECK_EQ(h.joined(), "true true abc|true m");
        // A media element has empty time ranges; PublicKeyCredential says that no authenticator is there.
        CHECK_EQ(h.run("const vd = document.createElement('video'); let pk = []; PublicKeyCredential.isUserVerifyingPlatformAuthenticatorAvailable()"
                       ".then((v) => pk.push(v)); PublicKeyCredential.getClientCapabilities().then((v) => pk.push(JSON.stringify(v)));"
                       " let ie; try { vd.played.start(0); } catch (e) { ie = e.name; }"
                       " Promise.resolve().then(() => console.log([vd.played.length, vd.buffered.length, vd.seekable.length,"
                       " Object.prototype.toString.call(vd.buffered), ie, ...pk].join()))"),
                 "0,0,0,[object TimeRanges],IndexSizeError,false,{}");
        // The names of a style by index.
        CHECK_EQ(h.run("const sx = document.createElement('p'); sx.style.cssText = 'color: red; width: 1px';"
                       " console.log([sx.style[0], sx.style[1], sx.style[2]].join())"),
                 "color,width,");
        // The tokens of a token list by index.
        CHECK_EQ(h.run("const tl = document.createElement('p'); tl.className = 'a b'; console.log([tl.classList[0], tl.classList[1], tl.classList[2]].join())"),
                 "a,b,");
        // The lists of the DOM are no arrays to scripts; they keep their indexes and iteration.
        CHECK_EQ(h.run("const ls = document.createElement('div'); ls.innerHTML = '<p></p><p></p>';"
                       " const lists = [ls.querySelectorAll('p'), ls.children, ls.childNodes, ls.getElementsByTagName('p'), document.styleSheets, new CSSRuleList(),"
                       " navigator.plugins, navigator.mimeTypes, Object.assign(document.createElement('input'), { type: 'file' }).files];"
                       " console.log([lists.map(Array.isArray).join(' '), Array.isArray([]), Array.isArray(new Proxy([], {})), Array.isArray.name, Array.isArray.length,"
                       " lists[0][1].localName, [...lists[1]].length, Object.prototype.toString.call(lists[5]), Object.prototype.toString.call(lists[4])].join())"),
                 "false false false false false false false false false,true,true,isArray,1,p,2,[object CSSRuleList],[object StyleSheetList]");
        // A service worker container in a secure context only, with no controller and no registration; register() is
        // refused.
        CHECK_EQ(h.run("console.log(isSecureContext, 'serviceWorker' in navigator)"), "false false");
        Host hs("<p></p>", "https://example.test/");
        hs.run("window.swOut = [isSecureContext, navigator.serviceWorker instanceof ServiceWorkerContainer, navigator.serviceWorker.controller];"
               " navigator.serviceWorker.addEventListener('message', () => {});"
               " navigator.serviceWorker.register('/sw.js').catch((e) => swOut.push(e.name));"
               " navigator.serviceWorker.getRegistrations().then((r) => swOut.push(r.length));");
        hs.spin(10);
        CHECK_EQ(hs.run("console.log(swOut.join())"), "true,true,,SecurityError,0");
        // The init methods of the old event interfaces.
        CHECK_EQ(h.run("const ue = document.createEvent('UIEvent'); ue.initUIEvent('resize', true, false, window, 3);"
                       " const me = new MouseEvent('x'); me.initMouseEvent('click', true, true, window, 2, 1, 2, 30, 40, true, false, true, false, 1, document.body);"
                       " const ke = new KeyboardEvent('x'); ke.initKeyboardEvent('keydown', true, true, window, 'a', 0, false, true, false, false);"
                       " console.log([ue.type, ue.bubbles, ue.cancelable, ue.detail, me.type, me.clientX, me.clientY, me.screenY, me.ctrlKey, me.shiftKey,"
                       " me.button, me.relatedTarget === document.body, ke.type, ke.key, ke.altKey].join())"),
                 "resize,true,false,3,click,30,40,2,true,true,1,true,keydown,a,true");
        // createEvent makes the event of the interface itself: a page's own function at the name can call it.
        CHECK_EQ(h.run("const RealEvent = Event; window.Event = function (type) { const e = document.createEvent('Event');"
                       " e.initEvent(type, true, false); return e; }; const pe = new Event('poly');"
                       " console.log([pe.type, pe.bubbles, pe instanceof RealEvent].join()); window.Event = RealEvent"),
                 "poly,true,true");
        // childNodes and children are one live list each: a loop that moves the first child until none is left ends.
        CHECK_EQ(h.run("const lv = document.createElement('div'); lv.innerHTML = '<br>a<p>b</p><i></i>'; const kids = lv.childNodes, els = lv.children;"
                       " lv.removeChild(kids[0]); const fr = document.createDocumentFragment(); let moves = 0;"
                       " while (kids.length && moves < 10) { fr.appendChild(kids[0]); ++moves; }"
                       " const mid = [moves, kids.length, els.length, kids === lv.childNodes, els === lv.children].join();"
                       " lv.append(fr); lv.insertBefore(document.createElement('b'), lv.firstChild); lv.lastChild.remove();"
                       " const tp = document.createElement('template'); tp.innerHTML = '<a></a>'; const tk = tp.content.childNodes;"
                       " tp.content.appendChild(document.createElement('u'));"
                       " console.log(mid, [...kids].map((n) => n.nodeName).join(' '), [...els].map((n) => n.nodeName).join(' '),"
                       " tp.content.childNodes.length, tk.length)"),
                 "3,0,0,true,true B #text P B P 2 2");
        // A list that a script keeps lives on with its node; the node's own list is the same after a collection.
        h.run("window.keptKids = document.createElement('div').childNodes; window.keptKids.expando = 1;"
              " window.bodyKids = document.body.childNodes; bodyKids.expando = 2;");
        h.bindings->context().collectGarbage();
        h.run("for (let i = 0; i < 20000; ++i) ({ a: [i] });");
        h.bindings->context().collectGarbage();
        CHECK_EQ(h.run("const lk = document.createElement('p'); keptKids.length; document.body.appendChild(lk);"
                       " console.log(keptKids.length, document.body.childNodes === bodyKids, bodyKids.expando, bodyKids[bodyKids.length - 1] === lk);"
                       " lk.remove()"),
                 "0 true 2 true");
        // window has its own getter of document.
        CHECK_EQ(h.run("const dd = Object.getOwnPropertyDescriptor(window, 'document'); console.log(dd.get.call(window) === document, dd.configurable, 'value' in dd)"),
                 "true false false");
        CHECK_EQ(h.run("console.log(Object.getOwnPropertyDescriptor(window, 'closed').get.call(window), window.closed)"), "false false");
        // Media elements have empty track lists, one of each kind, that take listeners.
        CHECK_EQ(h.run("const v = document.createElement('video'), t = v.textTracks; t.addEventListener('change', () => {});"
                       " console.log([t === v.textTracks, t.length, t.getTrackById('x'), t instanceof TextTrackList, [...v.audioTracks].length,"
                       " Object.prototype.toString.call(v.videoTracks)].join())"),
                 "true,0,,true,0,[object VideoTrackList]");
    }
    {
        // window.event is the event whose listener runs, also in a nested dispatch; undefined outside.
        Host h("<p id=p>x</p>");
        CHECK_EQ(h.run("const p = document.getElementById('p'); const seen = [];"
                       " p.addEventListener('outer', (e) => { seen.push(window.event === e); p.dispatchEvent(new Event('inner'));"
                       " seen.push(event === e); });"
                       " p.addEventListener('inner', (e) => seen.push(event.type));"
                       " p.setAttribute('onclick', 'seen.push(event.type)'); p.click();"
                       " p.dispatchEvent(new Event('outer')); console.log(seen.join(), typeof window.event);"
                       " window.event = 5; console.log(window.event)"),
                 "click,true,inner,true undefined|5");
    }
    {
        // The rules of insertRule are in cssRules in the order of their indexes.
        Host h("<style id=s></style><p class=a>x</p>");
        CHECK_EQ(h.run("const sh = document.getElementById('s').sheet; sh.insertRule('@media (min-width: 0px){.a{color:red}}', 0);"
                       " sh.insertRule('.a{display:grid}', 1); sh.insertRule('.b{}', 0);"
                       " console.log([...sh.cssRules].map((r) => r.selectorText || r.cssText.slice(0, 6)).join(), sh.cssRules.length)"),
                 ".b,@media,.a 3");
        // One list for a sheet: deleteRule takes a rule of the text too, out of the list a script holds; an index past
        // its end throws. A loop that deletes the rules it holds ends.
        Host hd("<style id=s>@import url(x.css); .a { color: red } .b { color: blue } .c { }</style>");
        CHECK_EQ(hd.run("const sd = document.getElementById('s').sheet, l = sd.cssRules, out = [l.length, l === sd.cssRules];"
                        " for (let i = 0; i < l.length; i++) if (l[i].selectorText === '.a' || l[i].selectorText === '.b') sd.deleteRule(i--);"
                        " out.push(l.length, [...l].map((r) => r.selectorText || r.cssText).join());"
                        " try { sd.deleteRule(2); } catch (e) { out.push(e.name); }"
                        " try { sd.insertRule('.d {}', 3); } catch (e) { out.push(e.name); }"
                        " console.log(out.join(' '), document.getElementById('s').textContent.length)"),
                 "4 true 2 @import url(\"x.css\");,.c IndexSizeError IndexSizeError 63");
        // The rules of a <style>'s text: no comments, and a brace in a string or a comment splits nothing.
        Host hc("<style id=s>/* a { } */ .x { content: \"}\" } /* b */ .y,\n /* c */ .z { color: red }</style>");
        CHECK_EQ(hc.run("console.log(JSON.stringify([...document.getElementById('s').sheet.cssRules].map((r) => [r.selectorText, r.cssText])))"),
                 "[[\".x\",\".x { content: \\\"}\\\"; }\"],[\".y, .z\",\".y, .z { color: red; }\"]]");
    }
    {
        // window.name holds a string.
        Host h("<p>x</p>");
        CHECK_EQ(h.run("window.name = 45; const a = typeof name + ' ' + name.match(/4/)[0]; name = null;"
                       " console.log(a, JSON.stringify(window.name))"),
                 "string 4 \"null\"");
    }
    {
        // Object.prototype.toString names the interface of a DOM object.
        Host h("<p id=p>x</p>");
        CHECK_EQ(h.run("const t = (o) => Object.prototype.toString.call(o); const p = document.getElementById('p');"
                       " console.log(t(p), t(p.firstChild), t(document), t(p.classList), t(document.childNodes), t(window), t([]), t({}))"),
                 "[object HTMLParagraphElement] [object Text] [object Document] [object DOMTokenList] [object NodeList]"
                 " [object Window] [object Array] [object Object]");
    }
    {
        // Setting a token list sets its attribute.
        Host h("<p></p>");
        CHECK_EQ(h.run("const f = document.createElement('iframe'); f.sandbox = 'allow-same-origin'; const l = document.createElement('link');"
                       " l.relList = 'preload'; console.log(f.getAttribute('sandbox'), f.sandbox.contains('allow-same-origin'),"
                       " l.rel, String(f.sandbox))"),
                 "allow-same-origin true preload allow-same-origin");
    }
    {
        // The node interfaces that polyfills patch: every one has a prototype.
        Host h("<p></p>");
        CHECK_EQ(h.run("console.log(['Text', 'Comment', 'CDATASection', 'ProcessingInstruction'].map(n => typeof window[n].prototype).join(),"
                       " Object.getPrototypeOf(ProcessingInstruction.prototype) === CharacterData.prototype)"),
                 "object,object,object,object true");
    }
    {
        // The old Navigation Timing interfaces.
        Host h("<p></p>");
        CHECK_EQ(h.run("console.log(performance.navigation.type === PerformanceNavigation.TYPE_NAVIGATE, PerformanceNavigation.TYPE_RELOAD,"
                       " performance.navigation instanceof PerformanceNavigation, performance.timing instanceof PerformanceTiming,"
                       " performance.timing.navigationStart === Math.round(performance.timeOrigin))"),
                 "true 1 true true true");
        // Its times: the start of the navigation for the network ones, 0 for what did not happen, a time once it happens.
        CHECK_EQ(h.run("const pt = performance.timing, before = pt.loadEventEnd; dispatchEvent(new Event('load'));"
                       " console.log(before, pt.loadEventEnd >= pt.navigationStart, pt.responseEnd === pt.navigationStart,"
                       " pt.redirectStart, pt.secureConnectionStart, Object.keys(pt.toJSON()).length, Number.isInteger(pt.loadEventEnd))"),
                 "0 true true 0 0 21 true");
    }
    {
        // DOMMatrix: from CSS text (as getComputedStyle gives it), the operations, a point through it.
        Host h("<p></p>");
        CHECK_EQ(h.run("const r = (p) => [Math.round(p.x * 1000) / 1000, Math.round(p.y * 1000) / 1000].join(',');"
                       "console.log(new DOMMatrix('none').isIdentity, new DOMMatrix('matrix(1, 0, 0, 1, 10, 20)').e,"
                       "String(new DOMMatrix().translate(10, 5).scale(2)), r(new DOMMatrix().rotate(90).transformPoint({x: 1, y: 0})),"
                       "r(new DOMMatrix('translateX(10px) rotate(90deg)').transformPoint({x: 1, y: 0})),"
                       "String(new DOMMatrix([2, 0, 0, 2, 10, 0]).inverse()), new DOMMatrix('translateZ(5px)').is2D,"
                       "String(new DOMMatrix('scale(2)')), WebKitCSSMatrix === DOMMatrix,"
                       "new DOMPoint(1, 2).matrixTransform(new DOMMatrix([1, 0, 0, 1, 5, 5])).x);"
                       "try { new DOMMatrix('foo(1)') } catch (e) { console.log(e.name) }"),
                 "true 10 matrix(2, 0, 0, 2, 10, 5) 0,1 10,1 matrix(0.5, 0, 0, 0.5, -5, 0) false matrix(2, 0, 0, 2, 0, 0) true 6|"
                 "SyntaxError");
    }
    {
        // Named access on the window: an id, a form's name; the window's own properties and its interface's come first.
        Host h("<div id=box></div><form name=f1></form><div id=alert></div><span name=s1></span>");
        CHECK_EQ(h.run("console.log(window.box.id, box.id, f1.localName, typeof alert, 'box' in window, typeof s1, typeof nope);"
                       "try { nope } catch (e) { console.log(e.name) } var box2 = 1; console.log(box2)"),
                 "box box form function true undefined undefined|ReferenceError|1");
    }
    {
        // Events: capture, bubble, stopPropagation, once, the handler attribute, CustomEvent.
        Host h("<div id=o onclick=\"console.log('attr', event.type)\"><button id=i>go</button></div>");
        CHECK_EQ(h.run("const o = document.getElementById('o'), i = document.getElementById('i');"
                       "o.addEventListener('click', e => console.log('capture', e.eventPhase), true);"
                       "o.addEventListener('click', e => console.log('bubble', e.target.id));"
                       "i.addEventListener('click', e => console.log('target'), { once: true });"
                       "i.click(); i.click();"),
                 "capture 1|target|attr click|bubble i|capture 1|attr click|bubble i");
        CHECK_EQ(h.run("document.addEventListener('hello', e => console.log(e.detail.x, e instanceof CustomEvent));"
                       "document.dispatchEvent(new CustomEvent('hello', { detail: { x: 7 } }))"),
                 "7 true");
        CHECK_EQ(h.run("const e = new Event('x', { cancelable: true }); document.addEventListener('x', ev => ev.preventDefault());"
                       "console.log(document.dispatchEvent(e), e.defaultPrevented)"),
                 "false true");
        CHECK_EQ(h.run("class T extends EventTarget {}; const t = new T(); t.addEventListener('p', () => console.log('own')); t.dispatchEvent(new Event('p'))"),
                 "own");
        // An error in a listener goes to the console; the dispatch goes on.
        CHECK_EQ(h.run("document.addEventListener('y', () => { throw new Error('boom') }); document.addEventListener('y', () => console.log('after'));"
                       "document.dispatchEvent(new Event('y'))"),
                 "E:Uncaught Error: boom|after");
    }
    {
        // IndexedDB: an upgrade makes stores and indexes; requests of a transaction go on through promises; errors,
        // cursors, ranges and aborts; the text of the database goes to the host for the next runs.
        Host h("<body>");
        h.run("const p = (r) => new Promise((res, rej) => { r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });"
              "const out = []; (async () => {"
              " const open = indexedDB.open('db1', 2);"
              " open.onupgradeneeded = (e) => { out.push('up' + e.oldVersion + '>' + e.newVersion + (e.target === open));"
              "  const s = e.target.result.createObjectStore('people', { keyPath: 'id', autoIncrement: true });"
              "  s.createIndex('name', 'name'); s.createIndex('tags', 'tags', { multiEntry: true }); open.result.createObjectStore('kv'); };"
              " const db = await p(open);"
              " out.push(db.version, [...db.objectStoreNames].join('+'), Array.isArray(db.objectStoreNames), db.objectStoreNames.contains('kv'));"
              " let tx = db.transaction(['people', 'kv'], 'readwrite'); const people = tx.objectStore('people');"
              " out.push(await p(people.add({ name: 'b', tags: ['x', 'y'] })), await p(people.add({ name: 'a', tags: ['y'] })),"
              "  await p(people.put({ id: 10, name: 'c' })));"
              " await p(tx.objectStore('kv').put(new Uint8Array([1, 2]), [1, 'k'])); out.push(await p(people.add({ name: 'd' })));"
              " const dup = people.add({ id: 1, name: 'z' }); dup.onerror = (e) => { out.push(dup.error.name); e.preventDefault(); };"
              " tx.addEventListener('error', (e) => out.push(e.target === dup && e.currentTarget === tx));"
              " await new Promise((res) => { tx.oncomplete = res; });"
              " tx = db.transaction('people'); const s = tx.objectStore('people');"
              " out.push((await p(s.get(2))).name, await p(s.count()), (await p(s.getAll(IDBKeyRange.bound(2, 10)))).map((r) => r.name).join(''),"
              "  (await p(s.index('name').get('c'))).id, await p(s.index('tags').count('y')), (await p(s.index('tags').getAllKeys('y'))).join(''));"
              " const seen = []; await new Promise((res) => { const c = s.index('name').openCursor(null, 'prev');"
              "  c.onsuccess = () => { const cur = c.result; if (!cur) return res(); seen.push(cur.key + cur.value.id); cur.continue(); }; });"
              " out.push(seen.join(' '));"
              " tx = db.transaction('people', 'readwrite'); tx.objectStore('people').delete(IDBKeyRange.lowerBound(2));"
              " tx.objectStore('people').get(1).onsuccess = () => tx.abort(); await new Promise((res) => { tx.onabort = res; });"
              " out.push(tx.error, await p(db.transaction('people').objectStore('people').count()));"
              " const low = indexedDB.open('db1', 1); await new Promise((res) => { low.onerror = () => { out.push(low.error.name); res(); }; });"
              " out.push(indexedDB.cmp(1, 'a'), indexedDB.cmp([1], 'a'), indexedDB.cmp(new Date(0), 5), indexedDB.cmp('b', 'a'));"
              " console.log(out.join()); })().catch((e) => console.log('E ' + e));");
        h.spin(300);
        CHECK_EQ(h.joined(), "up0>2true,2,kv+people,false,true,1,2,10,11,ConstraintError,true,a,4,ac,10,2,12,d11 c10 b1 a2,,4,VersionError,-1,1,1,1");
        // The text goes a second after the change, or when the page goes.
        CHECK(h.stores["http://example.test#d"].empty());
        h.run("dispatchEvent(new Event('pagehide'))");
        CHECK(h.stores["http://example.test#d"].size() == 1);
        Host h2("<body>");
        h2.stores = h.stores;
        h2.run("const p = (r) => new Promise((res) => { r.onsuccess = () => res(r.result); }); (async () => {"
               " const db = await p(indexedDB.open('db1')); const tx = db.transaction(['people', 'kv']);"
               " const list = await indexedDB.databases();"
               " console.log([db.version, await p(tx.objectStore('people').count()), [...await p(tx.objectStore('kv').get([1, 'k']))].join('-'),"
               "  list.map((d) => d.name + d.version).join()].join()); db.close();"
               " await p(indexedDB.deleteDatabase('db1')); console.log((await indexedDB.databases()).length); })();");
        h2.spin(300);
        CHECK_EQ(h2.joined(), "2,4,1-2,db12|0");
        CHECK(h2.stores["http://example.test#d"].empty());
        // The databases of an origin keep at most 50 MB: a database that would go over it is not kept.
        h2.log.clear();
        h2.run("const q = (r) => new Promise((res) => { r.onsuccess = () => res(r.result); }); (async () => {"
               " const r = indexedDB.open('small'); r.onupgradeneeded = () => r.result.createObjectStore('s'); const db = await q(r);"
               " await q(db.transaction('s', 'readwrite').objectStore('s').put('x'.repeat(1 << 20), 1));"
               " const r2 = indexedDB.open('big'); r2.onupgradeneeded = () => r2.result.createObjectStore('s'); const big = await q(r2);"
               " await q(big.transaction('s', 'readwrite').objectStore('s').put('x'.repeat(50 << 20), 1));"
               " dispatchEvent(new Event('pagehide')) })();");
        h2.spin(300);
        const auto& kept = h2.stores["http://example.test#d"];
        CHECK(kept.size() == 1 && kept[0].first == "small");
        CHECK(h2.joined().find("E:IndexedDB: the database \"big\" is not kept") != std::string::npos);
    }
    {
        // Timers, microtasks and promises.
        Host h("<body>");
        CHECK_EQ(h.run("setTimeout(() => console.log('t2'), 20); setTimeout(() => console.log('t1'), 5);"
                       "Promise.resolve().then(() => console.log('micro')); queueMicrotask(() => console.log('q')); console.log('sync')"),
                 "sync|micro|q");
        h.spin(50);
        CHECK_EQ(h.joined(), "t1|t2");
        h.run("let n = 0; const id = setInterval(() => { if (++n === 3) { clearInterval(id); console.log('n', n) } }, 1)");
        // (Until it logs, at most 1 s: a runner with the sanitizers can be slow.)
        for (int i = 0; i < 50 && h.log.empty(); ++i)
            h.spin(20);
        CHECK_EQ(h.joined(), "n 3");
        // A microtask that dispatches an event finishes before the microtasks that the listener queues.
        CHECK_EQ(h.run("document.body.addEventListener('z', () => { console.log('L'); queueMicrotask(() => console.log('inner')) });"
                       "queueMicrotask(() => { document.body.dispatchEvent(new Event('z')); console.log('after') })"),
                 "L|after|inner");
    }
    {
        // MutationObserver: child list, attributes with the old value, text.
        Host h("<div id=r><p id=c>text</p></div>");
        CHECK_EQ(h.run("const r = document.getElementById('r');"
              "window.mo = new MutationObserver(list => console.log(list.map(m => m.type + ':' + (m.attributeName || '') + ':' + m.oldValue + ':' + m.addedNodes.length + m.removedNodes.length).join(',')));"
              "mo.observe(r, { childList: true, attributes: true, attributeOldValue: true, subtree: true, characterData: true, characterDataOldValue: true });"
              "r.setAttribute('title', 'a'); r.setAttribute('title', 'b'); r.append(document.createElement('i'));"
              "document.getElementById('c').firstChild.data = 'changed'; r.firstChild.remove();"),
                 "attributes:title:null:00,attributes:title:a:00,childList::null:10,characterData::text:00,childList::null:01");
        CHECK_EQ(h.run("mo.disconnect(); r.setAttribute('x', '1'); Promise.resolve().then(() => console.log('none'))"), "none");
    }
    {
        // Window: location, history, storage, URL, base64, encoders, structuredClone, message handlers, Intl.
        Host h("<body>");
        CHECK_EQ(h.run("console.log(location.href, location.pathname, location.origin)"),
                 "http://example.test/page/index.html /page/index.html http://example.test");
        CHECK_EQ(h.run("location.hash = 'x'"), "navigate http://example.test/page/index.html#x");
        CHECK_EQ(h.run("history.pushState({ a: 1 }, '', 'next?q=1'); console.log(history.state.a)"), "1");
        // The single objects have interfaces: a wrapper on the prototype takes effect, instanceof holds.
        CHECK_EQ(h.run("const seen = []; const push = History.prototype.pushState;"
                       " History.prototype.pushState = function (...a) { seen.push(a[2]); return push.apply(this, a); };"
                       " history.pushState(null, '', 'next?q=1'); History.prototype.pushState = push;"
                       " const c = new MessageChannel(), { postMessage } = MessagePort.prototype;"
                       " console.log([seen[0], history instanceof History, navigator instanceof Navigator,"
                       " Object.prototype.toString.call(performance), screen.width > 0, typeof Navigator.prototype.userAgent,"
                       " c.port1 instanceof MessagePort, typeof postMessage, visualViewport instanceof EventTarget].join())"),
                 "next?q=1,true,true,[object Performance],true,string,true,function,true");
        CHECK_EQ(h.pushed.href(), "http://example.test/page/next?q=1");
        CHECK_EQ(h.run("localStorage.setItem('k', 'v'); localStorage.other = 5; console.log(localStorage.getItem('k'), localStorage.other, localStorage.length, Object.keys(localStorage).join())"),
                 "v 5 2 k,other");
        CHECK_EQ(h.run("sessionStorage.k = 1; console.log(sessionStorage.k, localStorage.k)"), "1 v");
        // The prelude ran to its end: the natives it uses are gone.
        CHECK_EQ(h.run("console.log(typeof __localStorage, typeof __sessionStorage)"), "undefined undefined");
        CHECK_EQ(h.run("const u = new URL('../a/b?x=1&y=2#h', location.href); u.searchParams.append('z', 'a b');"
                       "console.log(u.href, u.searchParams.get('y'), [...u.searchParams.keys()].join())"),
                 "http://example.test/a/b?x=1&y=2&z=a+b#h 2 x,y,z");
        CHECK_EQ(h.run("try { new URL('nope') } catch (e) { console.log(e instanceof TypeError) }"), "true");
        CHECK_EQ(h.run("console.log(btoa('hello'), atob('aGVsbG8='), atob(btoa('\\xff\\x00')).charCodeAt(0))"), "aGVsbG8= hello 255");
        CHECK_EQ(h.run("const b = new TextEncoder().encode('é€'); console.log(b.length, new TextDecoder().decode(b))"), "5 é€");
        // A decoder that streams keeps a sequence that is not complete for the next call.
        CHECK_EQ(h.run("const d = new TextDecoder(); console.log(d.decode(new Uint8Array([0x61, 0xE2, 0x82]), { stream: true }) + '|' +"
                       " d.decode(new Uint8Array([0xAC])))"),
                 "a|€");
        // Streams: a reader, a pulled stream through a TextDecoderStream, stream bodies, a TransformStream, a sink.
        CHECK_EQ(h.run("const out = []; const rs = new ReadableStream({ start(c) { c.enqueue('a'); c.enqueue('b'); c.close(); } });"
                       " const r = rs.getReader(); r.read().then(x => out.push(x.value)).then(() => r.read()).then(x => out.push(x.value))"
                       ".then(() => r.read()).then(x => { out.push(x.done, rs.locked); r.releaseLock(); out.push(rs.locked); console.log(out.join()) })"),
                 "a,b,true,true,false");
        CHECK_EQ(h.run("const bytes = new TextEncoder().encode('é€!'); let i = 0;"
                       " const src = new ReadableStream({ pull(c) { if (i < bytes.length) c.enqueue(bytes.slice(i, ++i)); else c.close(); } });"
                       " (async () => { let s = ''; for await (const t of src.pipeThrough(new TextDecoderStream())) s += t; console.log(s, i) })()"),
                 "é€! 6");
        CHECK_EQ(h.run("(async () => { const j = await new Response(new ReadableStream({ start(c) {"
                       " c.enqueue(new TextEncoder().encode('{\"a\":')); c.enqueue('1}'); c.close(); } })).json();"
                       " const r = await new Response('xyz').body.getReader().read(); const w = [];"
                       " const ws = new WritableStream({ write(c) { w.push(c); } });"
                       " await new Response('hi').body.pipeThrough(new TextDecoderStream())"
                       ".pipeThrough(new TransformStream({ transform(c, k) { k.enqueue(c.toUpperCase()); } })).pipeTo(ws);"
                       " console.log(j.a, r.value.length, w.join(), new Response(null).body) })()"),
                 "1 3 HI null");
        CHECK_EQ(h.run("const o = { a: [1, { b: 2 }] }; const c = structuredClone(o); console.log(c !== o, c.a[1].b)"), "true 2");
        // A page that replaces URLSearchParams (a polyfill) does not change url.searchParams.
        CHECK_EQ(h.run("const P = URLSearchParams; window.URLSearchParams = class {};"
                       " const sp = new URL('https://a/?q=1').searchParams; console.log(sp instanceof P, sp.get('q'));"
                       " window.URLSearchParams = P"),
                 "true 1");
        CHECK_EQ(h.run("const u = new URL('https://a/?a=1&b=2&c=3'); let seen = '';"
                       " u.searchParams.forEach((v, k) => { u.searchParams.delete('b'); seen += k + v; }); console.log(seen, u.href)"),
                 "a1c3 https://a/?a=1&c=3");
        // What the fast native copy leaves out: many shared objects, Date, Map, Set, RegExp, typed arrays, errors, a cycle.
        CHECK_EQ(h.run("const big = Array.from({ length: 100 }, (_, i) => ({ i })); const two = { a: big, b: [...big] };"
                       " const cb = structuredClone(two); console.log(cb.a.length, cb.b[99].i, cb.a[7] === cb.b[7], cb.a[7] !== big[7])"),
                 "100 99 true true");
        CHECK_EQ(h.run("const r = { d: new Date(5), m: new Map([[1, { x: 2 }]]), t: new Set(['a']), re: /a+/gi,"
                       " u: new Uint16Array([1, 2]), e: new RangeError('bad') }; r.self = r; const k = structuredClone(r);"
                       " console.log(k.d.getTime(), k.m.get(1).x, k.t.has('a'), String(k.re), k.u[1], k.u instanceof Uint16Array,"
                       " k.e instanceof RangeError, k.e.message, k.self === k, k.d !== r.d)"),
                 "5 2 true /a+/gi 2 true true bad true true");
        CHECK_EQ(h.run("try { structuredClone({ f() {} }); } catch (e) { console.log(e.name) }"
                       " try { structuredClone(document.body); } catch (e) { console.log(e.name) }"),
                 "DataCloneError|DataCloneError");
        h.run("webkit.messageHandlers.native.postMessage({ hi: [1, 2] })");
        CHECK(h.messages.size() == 1 && h.messages[0] == "native:{\"hi\":[1,2]}");
        CHECK_EQ(h.run("console.log(typeof crypto.randomUUID(), crypto.randomUUID().length, crypto.getRandomValues(new Uint8Array(4)).length)"),
                 "string 36 4");
        CHECK_EQ(h.run("console.log(matchMedia('(min-width: 500px)').matches, matchMedia('(max-width: 500px)').matches)"), "true false");
        CHECK_EQ(h.run("console.log(new Intl.NumberFormat('en-US').format(1234567.891), (1234.5).toLocaleString('de-DE'))"),
                 "1,234,567.891 1.234,5");
        CHECK_EQ(h.run("console.log(['b', 'a', 'C'].sort(new Intl.Collator('en').compare).join())"), "a,b,C");
        CHECK_EQ(h.run("const d = new Date(Date.UTC(2026, 0, 2)); console.log(d.toLocaleDateString('en-US', { timeZone: 'UTC' }))"), "1/2/2026");
        // Intl and Temporal are the engine's.
        CHECK_EQ(h.run("console.log('i'.toLocaleUpperCase('tr'), (12345678901234567890n).toLocaleString('en-US'),"
                       " Temporal.PlainDate.from('2026-12-17').add({ days: 20 }).toString())"),
                 "\u0130 12,345,678,901,234,567,890 2027-01-06");
        CHECK_EQ(h.run("try { localStorage.setItem('big', 'x'.repeat(11 << 20)) } catch (e) { console.log(e.name, e instanceof DOMException) }"),
                 "QuotaExceededError true");
    }
    {
        // Layout through the bindings.
        Host h("<style>body{margin:0} #b{width:100px;height:50px;margin-left:10px}</style><div id=b></div>");
        CHECK_EQ(h.run("const cs = (s) => { const d = document.createElement('div'); d.style.cssText = 'width:200px;height:10px;' + s;"
                       " document.body.append(d); return getComputedStyle(d).transform; };"
                       "console.log(cs('transform:translateX(-50%)'), cs(''), cs('transform:rotate(90deg) scale(2)'))"),
                 "matrix(1, 0, 0, 1, -100, 0) none matrix(0, 2, -2, 0, 0, 0)");
        // The content of a ::before or ::after: none when it has no content.
        CHECK_EQ(h.run("const ps = document.createElement('p'); ps.className = 'ps'; document.body.append(ps);"
                       " document.head.append(Object.assign(document.createElement('style'), { textContent: '.ps::after { content: \\'m\\' }' }));"
                       " console.log(getComputedStyle(ps, '::before').content, getComputedStyle(ps, '::after').content)"),
                 "none \"m\"");
        CHECK_EQ(h.run("const r = document.getElementById('b').getBoundingClientRect(); console.log(r.x, r.y, r.width, r.height)"),
                 "10 0 100 50");
        CHECK_EQ(h.run("console.log(getComputedStyle(document.getElementById('b')).width, document.getElementById('b').offsetWidth)"),
                 "100px 100");
        // The resolved value of a size, a margin, a padding and the tracks of a grid is the used value, when there is a box.
        CHECK_EQ(h.run("const u = document.createElement('div'); document.body.append(u);"
                       " u.innerHTML = '<div id=u1 style=\"width:50%;padding:0 10%;margin:0 auto;box-sizing:border-box\">x</div>"
                       "<div id=u2 style=\"height:auto\"><div style=\"height:30px\"></div></div><span id=u3 style=\"width:9px\">s</span>"
                       "<div id=u4 style=\"display:none;width:50%\"></div>"
                       "<div id=u5 style=\"display:grid;width:300px;grid-template-columns:1fr 2fr;grid-auto-rows:20px\"><i></i><i></i><i style=\"grid-area:2 / 1\"></i>"
                       "<b style=\"grid-area:a\"></b><b style=\"grid-area:1 / 2 / 3 / 3\"></b><b style=\"grid-row:2;grid-column:1 / span 2\"></b></div>';"
                       " u.style.width = '400px'; const cs = (id) => getComputedStyle(document.getElementById(id));"
                       " const g = [...document.querySelectorAll('#u5 > *')].map((x) => getComputedStyle(x));"
                       " console.log([cs('u1').width, cs('u1').paddingLeft, cs('u1').marginLeft, cs('u1').inlineSize, cs('u2').height, cs('u3').width,"
                       " cs('u4').width, cs('u5').gridTemplateColumns, cs('u5').gridTemplateRows, g[2].gridArea, g[3].gridArea, g[4].gridArea,"
                       " g[5].gridRow, g[5].gridColumn, g[0].gridArea].join('|'))"),
                 "200px|40px|100px|200px|30px|9px|50%|100px 200px|20px 20px 20px|2 / 1|a|1 / 2 / 3 / 3|2|1 / span 2|auto");
    }
    {
        // Shadow trees: the API, layout inside them, custom elements in them, and events out of them.
        Host h("<style>body{margin:0} div{height:5px}</style><div id=h><b id=l slot=s>light</b>text</div>");
        CHECK_EQ(h.run("const host = document.getElementById('h'); const sr = host.attachShadow({ mode: 'open' });"
                       " sr.innerHTML = '<style>:host{display:block;width:200px} #in{width:30px;height:20px}</style>"
                       "<div id=in></div><slot name=s></slot><slot></slot>';"
                       " const inner = sr.getElementById('in'); const r = inner.getBoundingClientRect();"
                       " console.log(host.shadowRoot === sr, sr.host === host, sr.mode, sr instanceof ShadowRoot, r.width, r.height,"
                       " host.getBoundingClientRect().width, document.querySelector('#in'), inner.getRootNode() === sr,"
                       " inner.getRootNode({ composed: true }) === document, inner.isConnected)"),
                 "true true open true 30 20 200 null true true true");
        CHECK_EQ(h.run("const host = document.getElementById('h'); const slots = host.shadowRoot.querySelectorAll('slot');"
                       " console.log(slots[0].assignedNodes().length, slots[0].assignedElements()[0].id,"
                       " slots[1].assignedNodes().length, document.getElementById('l').assignedSlot === slots[0])"),
                 "1 l 1 true");
        CHECK_EQ(h.run("try { document.getElementById('h').attachShadow({ mode: 'open' }) } catch (e) { console.log(e.name) }"
                       " const c = document.createElement('p'); c.attachShadow({ mode: 'closed' }); console.log(c.shadowRoot)"),
                 "NotSupportedError|null");
        // Events: a listener outside sees the host; a composed event leaves the tree, another does not.
        CHECK_EQ(h.run("const host = document.getElementById('h'); const inner = host.shadowRoot.getElementById('in'); const seen = [];"
                       " inner.addEventListener('x', (e) => seen.push('in:' + e.target.id));"
                       " document.addEventListener('x', (e) => seen.push('doc:' + e.target.id + ':' + e.composedPath()[0].id));"
                       " inner.dispatchEvent(new Event('x', { bubbles: true, composed: true }));"
                       " inner.dispatchEvent(new Event('x', { bubbles: true }));"
                       " console.log(seen.join())"),
                 "in:in,doc:h:in,in:in");
        // The innerHTML of a <template> from createElement goes into its content.
        CHECK_EQ(h.run("const t = document.createElement('template'); t.innerHTML = '<b>x</b>';"
                       " console.log(t.content.childNodes.length, t.childNodes.length, t.innerHTML)"),
                 "1 0 <b>x</b>");
        // A custom element that renders into its shadow tree, with another custom element in it.
        CHECK_EQ(h.run("const log = []; customElements.define('x-in', class extends HTMLElement { connectedCallback() { log.push('in') } });"
                       " customElements.define('x-out', class extends HTMLElement { constructor() { super();"
                       " this.attachShadow({ mode: 'open' }).innerHTML = '<x-in></x-in><p>s</p>' }"
                       " connectedCallback() { log.push('out') } });"
                       " document.body.append(document.createElement('x-out'));"
                       " const p = document.querySelector('x-out').shadowRoot.querySelector('p');"
                       " console.log(log.join(), p.getBoundingClientRect().height > 0)"),
                 "out,in true");
    }
    {
        // Custom elements.
        Host h("<x-hello name=w></x-hello>");
        CHECK_EQ(h.run("customElements.define('x-hello', class extends HTMLElement {"
                       "  static observedAttributes = ['name'];"
                       "  connectedCallback() { console.log('connected', this.getAttribute('name')) }"
                       "  attributeChangedCallback(n, o, v) { console.log('attr', n, o, v) }"
                       "});"
                       "document.querySelector('x-hello').setAttribute('name', 'z');"
                       "const e = document.createElement('x-hello'); document.body.append(e); console.log(e instanceof HTMLElement)"),
                 "attr name null w|connected w|attr name w z|connected null|true");
    }
    {
        // A constructor that gives the element another prototype (the adapter of Polymer for ES5 classes): the callbacks
        // are those of define(), and they run.
        Host h("<x-old name=w></x-old>");
        CHECK_EQ(h.run("function Old() {} Old.prototype = Object.create(HTMLElement.prototype); Old.prototype.old = true;"
                       "class Shim extends HTMLElement { static observedAttributes = ['name'];"
                       "  constructor() { super(); Object.setPrototypeOf(this, Old.prototype) } }"
                       "for (const n of ['connected', 'disconnected', 'attributeChanged'])"
                       "  Shim.prototype[n + 'Callback'] = function () { console.log(n, this.old) };"
                       "customElements.define('x-old', Shim); Shim.prototype.connectedCallback = null;"
                       "const e = document.createElement('x-old'); document.body.append(e); e.setAttribute('name', 'z'); e.remove()"),
                 "attributeChanged true|connected true|connected true|attributeChanged true|disconnected true");
        // An element that a constructor makes is an element of its own; one whose constructor throws gets no callbacks.
        CHECK_EQ(h.run("class In extends HTMLElement {} customElements.define('x-inner', In);"
                       "customElements.define('x-outer', class extends HTMLElement { constructor() { const i = new In(); super(); this.i = i } });"
                       "const o = document.createElement('x-outer'); console.log(o.localName, o.i.localName);"
                       "let made = 0; customElements.define('x-bad', class extends HTMLElement { constructor() { super(); ++made; throw 1 }"
                       " connectedCallback() { console.log('no') } }); const b = document.createElement('x-bad');"
                       "document.body.append(b); b.remove(); document.body.append(b); console.log(made)"),
                 "x-outer x-inner|E:Uncaught 1|1");
        // The definition finds the elements of the shadow trees too.
        CHECK_EQ(h.run("const s = document.createElement('div'); document.body.append(s); s.attachShadow({ mode: 'open' }).innerHTML = '<x-late></x-late>';"
                       "customElements.define('x-late', class extends HTMLElement { connectedCallback() { console.log('late') } })"),
                 "late");
        // A clone and an import have their elements upgraded at once, in the order of the tree. The content of a template
        // and its clones wait, as does what innerHTML makes in a tree that is not in the document.
        CHECK_EQ(h.run("let ups = 0; customElements.define('x-up', class extends HTMLElement { constructor() { super(); this.up = ++ups } });"
                       "const t = document.createElement('template'); t.innerHTML = '<p><x-up></x-up><x-up></x-up></p>';"
                       "const is = (r) => { ups = 0; return [...r.querySelectorAll('x-up')].map(e => e.up ?? '-').join('') };"
                       "const of = (f) => { ups = 0; const r = f(); return is(r) };"
                       "const d = document.createElement('div'); d.innerHTML = '<x-up></x-up>'; const wait = is(d);"
                       "const c = t.content.cloneNode(true); const e = document.createElement('div');"
                       "const all = [of(() => document.importNode(t.content, true)), of(() => document.importNode(t.content.firstChild, true)),"
                       " of(() => d.cloneNode(true)), wait, is(c), of(() => c.cloneNode(true)), of(() => t.content.firstChild.cloneNode(true)),"
                       " of(() => t.cloneNode(true).content)]; e.append(c); all.push(is(e)); customElements.upgrade(e); all.push(is(e)); console.log(all.join())"),
                 "12,12,1,-,--,--,--,--,--,12");
        // A child that the connectedCallback of its parent removes: its own connectedCallback comes first. One that is
        // not upgraded yet gets its constructor alone.
        CHECK_EQ(h.run("const log = []; class Log extends HTMLElement { constructor() { super(); log.push('new ' + this.id) }"
                       " connectedCallback() { log.push('in ' + this.id); if (this.id === 'p') this.textContent = '' }"
                       " disconnectedCallback() { log.push('out ' + this.id) } } customElements.define('x-log', Log);"
                       "const d = document.createElement('div'); d.innerHTML = '<x-log id=p><x-log id=c></x-log></x-log>'; const e = d.cloneNode(true);"
                       "document.body.append(e); console.log(log.join()); log.length = 0; document.body.append(d); console.log(log.join());"
                       // One that leaves a tree outside the document gets no callback.
                       "const g = document.createElement('div'), x = document.createElement('x-log'); x.id = 'x'; g.append(x); log.length = 0;"
                       "x.remove(); g.append(x); document.body.append(x); console.log(log.join())"),
                 "new p,new c,in p,in c,out c|new p,in p,new c|in x");
        CHECK_EQ(h.run("console.log(Math.abs(performance.timeOrigin + performance.now() - Date.now()) < 100)"), "true");
    }
    {
        // fetch and XMLHttpRequest on data: URLs (the network path is test_net's).
        Host h("<body>");
        h.run("fetch('data:text/plain,hi%20there').then(r => r.text()).then(t => console.log('fetch', t));"
              "const x = new XMLHttpRequest(); x.open('GET', 'data:application/json,{\"a\":3}'); x.responseType = 'json';"
              "x.onload = () => console.log('xhr', x.status, x.response.a); x.send();");
        h.spin(100);
        const std::string out = h.joined();
        CHECK(out == "fetch hi there|xhr 200 3" || out == "xhr 200 3|fetch hi there");
        if (out != "fetch hi there|xhr 200 3" && out != "xhr 200 3|fetch hi there")
            std::fprintf(stderr, "  fetch/xhr: %s\n", out.c_str());
        // style.cssFloat is float.
        Host hf("<p id=f></p>");
        CHECK_EQ(hf.run("const pf = document.getElementById('f'); pf.style.cssFloat = 'left';"
                        " console.log(pf.style.float, pf.style.cssFloat, getComputedStyle(pf).cssFloat, pf.getAttribute('style'))"),
                 "left left left float: left;");
        // A custom property takes a number.
        CHECK_EQ(hf.run("pf.style.setProperty('--ar', 1.5); console.log(pf.style.getPropertyValue('--ar'))"), "1.5");
        // A blob: URL of the page's origin serves the bytes of its Blob until it is revoked.
        Host hb("<body>");
        hb.run("window.bu = URL.createObjectURL(new Blob(['h\u00e9'], { type: 'text/plain;charset=utf-8' }));"
               " window.bo = [/^blob:http:\\/\\/example\\.test\\/[0-9a-f-]{36}$/.test(bu)];"
               " fetch(bu).then(r => r.text().then(t => { bo.push(r.headers.get('content-type'), t);"
               "   URL.revokeObjectURL(bu); return fetch(bu); })).catch(e => bo.push(e.name));");
        hb.spin(100);
        CHECK_EQ(hb.run("console.log(bo.join())"), "true,text/plain;charset=utf-8,h\u00e9,TypeError");
    }
    return check::finish("js");
}
