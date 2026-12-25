<!-- Copyright (c) 2026 Philipp Orlov -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# libwebkit

libwebkit is a web view for C++ applications. Its API has the shape of WebKit's `WKWebView`. The engine is native C++ (HTML, CSS, layout, painting, the DOM and events) on a small memory budget. JavaScript runs on libscript through a thin binding layer.

`examples/window` is a small application for macOS and Windows that uses the library. See [The example and the browser](#the-example-and-the-browser).

## Design

- **Native C++.** The parser, the DOM, style, layout, painting and the event dispatch are C++. Script sees the DOM through bindings. A small prelude (`src/js/prelude.js`) adds the web APIs that are thin wrappers, such as `fetch` and `Headers`.
- **Memory.** DOM nodes come from a local heap. Style and layout use arenas, which the engine resets on each pass, so the heap does not fragment. A page with large layout (an encyclopedia article) uses about 120 MB of resident memory in total, with the process, the system fonts and ICU included.
- **One thread.** The view, the DOM and script run on the main thread. The network runs on libcore's I/O threads and posts its results to the main run loop.
- **Ports.** Fonts, images, drawing and the run loop are behind `webkit::platform::Platform`. macOS and Windows are done. Linux uses the headless platform until its port exists. See [docs/porting.md](docs/porting.md).

## What it supports

- HTML parsing (the HTML5 tree construction with quirks mode), the DOM, events, forms and their submission, history and same-document navigation.
- Files: `<input type=file>` through `UIDelegate::runOpenPanel`, `DataTransfer`, files that the user drops on the page (on macOS the view does not take a drop yet), and their upload. A paste gives the page a `paste` event with `clipboardData` (on Windows also copied files and a copied image). Not done: the drag of an element of the page, folders, and the paste of files on macOS.
- Shadow DOM: `attachShadow`, declarative shadow roots (`<template shadowrootmode>`), slots, scoped styles with `:host` and `::slotted()`, and events that leave a shadow tree through its host.
- SVG in a page (`<svg>`) and as an image (`<img>`, CSS backgrounds): paths, the basic shapes, transforms, `viewBox`, `<use>` and `<symbol>`, gradient and `<pattern>` fills, `clip-path`, `<mask>`, markers, `<image>`, text (`<text>`, `<tspan>`, `text-anchor`, `dominant-baseline`), dashed strokes, `vector-effect: non-scaling-stroke`, presentation attributes and CSS. Mouse events and `elementFromPoint` find the shape or the text at a point; a `<title>` shows as a tooltip.
- Speed: the display list holds only what the viewport shows; a change that only the painter reads (a color on `:hover`, an opacity that animates) keeps the boxes; a pointer state that no selector reads changes no style; a node that comes or goes, or text that changes, computes the styles of the elements that a selector can match differently (the new element, the siblings that `+`, `~`, `:nth-child()` or `:empty` reach, the elements with a `:has()` that reads the node), not of the document; the view draws only the damage of a frame (`WebView::takeDamage`: the move of the last picture by the scroll, and the rectangles that changed). `docs/porting.md` has the measurements and the rules for a port.
- CSS: cascade, inheritance, custom properties, media queries, `@font-face` (with `unicode-range`, weight ranges of variable fonts and `size-adjust`; EOT and SVG fonts are skipped), `@import`; block, inline, float, positioned, flex, grid and table layout; 2D transforms and the `translate`, `rotate` and `scale` properties (3D functions: the option `WEBKIT_WITH_TRANSFORMS_3D`), `text-overflow: ellipsis` and `-webkit-line-clamp` (in a `-webkit-box`; the lines after the clamp are not laid out, so the scroll height is that of the shown lines); `text-box-trim` and `text-box-edge` (`text`, `cap`, `ex`, `alphabetic`); `font-feature-settings`, `font-variant-numeric`, `font-variation-settings`, `font-kerning`, `text-rendering` and `font-size-adjust` with a number (`font-optical-sizing` is not supported); bold text in a family without a bold face is made bold; opacity, shadows, gradients (linear, radial with shape and position, conic, repeating) and rounded corners; `::part()` and `exportparts`; `mask-image` (an image or a gradient: its alpha is the share of the box that shows); a background clipped to text gives the text its mean color.
- JavaScript: classic, `defer`, `async` and module scripts, import maps; timers, `requestAnimationFrame`, `MutationObserver`, `IntersectionObserver`, `ResizeObserver`; `fetch`, `XMLHttpRequest`, `URL`, `TextEncoder`, `localStorage`, `sessionStorage`, IndexedDB (kept with the website data; each page and worker works on its own copy and reads a database as the others left it when it first opens it), `blob:` URLs, `Intl` and `Temporal` (libscript's, on the system ICU), `ShadowRealm` with `importValue` (libscript's; each shadow realm has its own module map), frames (an `<iframe>` shows its page and takes the input over it, and a lazy one loads near the viewport; a frame of the page's origin has a realm in the page's script context, so the two reach each other's objects: `contentDocument`, `contentWindow`, `frameElement`, `frames[i]` (in the order the frames were made), and `document.open()` and `write()` on the frame's document; the window of a frame of another origin, or of a sandboxed one, is a proxy with `postMessage`, `location`, `parent` and `top`), custom elements, dedicated workers (they run on the thread of the page) and the ports of `MessageChannel` to and from them; `crypto.subtle` on libcore's libcrypt: SHA digests, HMAC, AES-GCM, AES-CTR and AES-CBC (keys of 128 or 256 bits), Ed25519, X25519, PBKDF2, HKDF, and the verification of ECDSA (P-256, P-384, P-521) and RSASSA-PKCS1-v1_5 signatures, in the formats raw, jwk, spki and pkcs8; `WebAssembly` on libwasm (its JavaScript API, `wasm::js`; made at the first use).
- Networking: HTTP/1.1, HTTP/2 (by ALPN: one connection for each origin), WebSocket (`ws:` and `wss:`; `bufferedAmount` stays 0) and TLS through libhttp, redirects, cookies, `gzip`, `deflate` and `br` content encoding, `data:` and `file:` URLs.
- The API: navigation and UI delegates, the back-forward list, user scripts, script message handlers, a website data store that saves cookies and `localStorage`, snapshots, find, and the clipboard.

Video and audio (macOS and Windows): the player of the system (AVFoundation on macOS, the media engine of Media Foundation on Windows) loads and plays the file of a `<video>` or an `<audio>` element (http, https, file: MP4, MOV, MP3, AAC, WAV and what the system plays). On macOS the engine also plays WebM with VP9 video: it reads the file, and VideoToolbox decodes the frames; the sound of a WebM file does not play. The element has the HTMLMediaElement interface (`play()`, `pause()`, `currentTime`, `duration`, `volume`, `muted`, `playbackRate`, `loop`, `autoplay` for a muted element, `canPlayType()`, the events from `loadstart` to `ended`), takes the size of the video, shows the frame of the time (also in `drawImage` of a canvas) and, with `controls`, a bar with the play button, the times and the track. Media Source Extensions and `blob:` sources: the option `WEBKIT_WITH_MEDIA_SOURCE`. Not done: text tracks, full screen, a volume control in the bar. The loader of the engine makes the requests of an http or https file, in byte ranges, so the player makes no request of its own. HLS does not play: the system would load its parts itself.

Backgrounds and masks have image layers (`background: a, b`): each longhand keeps the list of its values for a maximum of 8 layers. `content` has `counter()` and `counters()` with `counter-reset`, `counter-increment` and `counter-set`. `font-variant: small-caps` draws the ASCII lowercase letters as small capitals of the same font. `font-variant-alternates` takes its names from the `@font-feature-values` rules of the font family. `font-optical-sizing: none` stops the optical size axis. Date and time fields show the formats of the user's region (macOS and Windows). The load event of a window waits for the frames of the page.

Scroll bars: `::-webkit-scrollbar` with a size gives a box or the viewport (a rule for the root or the body) bars with the look of the page; they always show and take room. `::-webkit-scrollbar-thumb`, `::-webkit-scrollbar-track` and `::-webkit-scrollbar-corner` style the parts (backgrounds, borders, radii, shadows). `display: none` or a width of 0 takes the bars away; `scrollbar-width: none` does the same. When the system always shows its scroll bars, the bars take 17 px of room. These are not done: the buttons and the track pieces of `::-webkit-scrollbar`, the states of the parts (`:hover`, `:horizontal`), `scrollbar-color`, `scrollbar-gutter`. SVG filters: `filter="url(#id)"` on an SVG element runs the primitives `feGaussianBlur`, `feOffset`, `feFlood`, `feColorMatrix`, `feComposite`, `feMerge`, `feBlend` (normal, multiply, screen, darken, lighten), `feDropShadow`, `feMorphology` and `feComponentTransfer`; an element whose filter has another primitive (`feImage`, `feTile`, `feTurbulence`, the lights, `feDisplacementMap`, `feConvolveMatrix`) or the input `BackgroundImage`, `FillPaint` or `StrokePaint` shows without the filter. `<textPath>` puts its text on a `<path>`. The CSS `filter` property on HTML elements: the option `WEBKIT_WITH_FILTERS`; `clip-path` on them: `WEBKIT_WITH_CLIP_PATH`. These are not done in SVG: `<textPath>` on a basic shape and its `side`, `method` and `spacing`, a position for each character of text, the geometry methods other than `getBBox` (`getBBox` and `getBoundingClientRect` of a shape, a group or a text give the bounds of the fills, without the strokes), and SVG documents as pages; WebGL without the option `WEBKIT_WITH_WEBGL` (a `<canvas>` then has the 2D context only), `<video>` (its poster shows, no frames) and `<audio>`, the layers of a CSS mask after the first one and `mask-composite`, shared workers without the option `WEBKIT_WITH_SHARED_WORKERS`, service workers without the option `WEBKIT_WITH_SERVICE_WORKERS` (`navigator.serviceWorker` refuses to register one), in `crypto.subtle`: AES-KW, ECDH, RSA-PSS, RSA-OAEP, AES keys of 192 bits, the signing of ECDSA and RSA, and their key generation (they reject with `NotSupportedError`).

## Build

The library uses libcore, libhttp, libscript and libwasm. They are git submodules in `deps/`.

1. Get the submodules:

   ```sh
   git submodule update --init
   ```

2. Configure and build:

   ```sh
   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
   cmake --build build
   ```

3. Run the tests:

   ```sh
   ctest --test-dir build
   ```

4. Start the example (macOS and Windows):

   ```sh
   build/examples/window/webkit_window https://example.com/
   ```

On Windows, build with clang-cl (MSVC's `cl.exe` is not tested):

1. Open a "x64 Native Tools Command Prompt for VS 2022". It gives the Windows SDK, CMake and Ninja.
2. Put the `bin` folder of LLVM (clang-cl) on the `PATH`.
3. Configure and build:

   ```bat
   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl ^
         -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
   cmake --build build
   ```

4. Recommended: give static builds of zlib, zstd and Brotli. Add `-DCMAKE_PREFIX_PATH=<prefix>` and `-DZLIB_LIBRARY_RELEASE=<prefix>/lib/zlibstatic.lib` (`zlib.lib` is the import library of the DLL). Windows does not supply zlib. Without it, the engine has no gzip, zstd and Brotli bodies, no `CompressionStream`, no zip API and no PNG from `canvas.toDataURL()`, and `webkit_test_webview` fails.

The Windows port uses Direct3D 11, Direct2D, DirectWrite and WIC. A program needs only the system DLLs. Set `WEBKIT_WARP=1` to draw with WARP, the software rasterizer of Direct3D.

To use checkouts of the libraries in one folder instead of the submodules, set `-DWEBKIT_LIBS_DIR=<folder>`.

The options:

| Option                  | Default | What it does                                          |
| ----------------------- | ------- | ----------------------------------------------------- |
| `WEBKIT_BUILD_TESTS`    | `ON`    | Build the tests in `tests/`.                          |
| `WEBKIT_BUILD_EXAMPLES` | `ON`    | Build the example (macOS and Windows).                |
| `WEBKIT_WITH_TLS`       | `ON`    | Load `https:` URLs (OpenSSL; SChannel on Windows).    |

The features that a program can do without are off by default. An option that is off adds no source file to the engine. Each option is also a public definition with the value 1, for `#if` in the program.

| Option                       | Default | What it does                                          |
| ---------------------------- | ------- | ----------------------------------------------------- |
| `WEBKIT_WITH_CLIPBOARD`      | `OFF`   | `navigator.clipboard.writeText()`, `write()` with plain text, and `document.execCommand('copy')` and `('cut')`, for 5 seconds after a click or a key. A page cannot read the clipboard. |
| `WEBKIT_WITH_SELECTION`      | `OFF`   | The user selects the text of a page; `Selection` and `Range`; the `copy`, `cut` and `paste` events. Not done: a selection in a shadow tree, `::selection`. |
| `WEBKIT_WITH_EDITING`        | `OFF`   | Rich text: `contenteditable`, `document.execCommand()`, `beforeinput` and `input` events. Turns `WEBKIT_WITH_SELECTION` on. The paste is plain text. |
| `WEBKIT_WITH_CLIP_PATH`      | `OFF`   | `clip-path` on HTML elements: `inset()`, `rect()`, `xywh()`, `circle()`, `ellipse()`, `polygon()`, `path()`, the boxes, and `url(#id)` with a `<clipPath>` of the page. The hit test follows the shape. Shapes of the same type animate. Not done: `shape()`, the animation of `path()`, a position with an offset from an edge (`right 10px`), a `<clipPath>` of another file. |
| `WEBKIT_WITH_TRANSFORMS_3D`  | `OFF`   | `perspective`, `perspective-origin`, `transform-style: preserve-3d`, `backface-visibility` and the 3D functions. Without it, the 3D functions are ignored. Not done: planes that go through each other are not cut; on macOS a perspective has no slant. |
| `WEBKIT_WITH_FILTERS`        | `OFF`   | The CSS `filter` functions on HTML elements, and `backdrop-filter` (Windows only). Not done: `url()`. |
| `WEBKIT_WITH_HTTP_AUTH`      | `OFF`   | Basic and Digest logins. The program asks the user in `WebViewConfiguration::authenticate`. Not done: NTLM, Negotiate, proxies, WebSocket. |
| `WEBKIT_WITH_MEDIA_SOURCE`   | `OFF`   | `MediaSource` (the players of the large video sites, hls.js), and video from `blob:` and `data:` URLs. Windows only: on macOS a page finds no `MediaSource`. Not done: protected media (EME). |
| `WEBKIT_WITH_EVENT_STREAMS`  | `OFF`   | `EventSource`, and `fetch()` bodies of `text/event-stream` and NDJSON that arrive piece by piece. |
| `WEBKIT_WITH_WEBGL`          | `OFF`   | WebGL 1 and 2 with Direct3D 11 and `d3dcompiler_47.dll`, which is a part of Windows. Windows only: on macOS a page finds no WebGL. With `WEBKIT_WARP=1` the processor draws. Not done: `OffscreenCanvas`, integer cube textures, a scaled copy of stencil data, one layer of a 3D texture together with a depth buffer. |
| `WEBKIT_WITH_WEB_AUDIO`      | `OFF`   | `AudioContext`, `OfflineAudioContext` and their nodes, with WASAPI and Media Foundation. A context plays after the first click or key of the user. Windows only: on macOS a page finds no `AudioContext`. Not done: `AudioWorklet`, the HRTF of a `PannerNode` (it sounds as `equalpower`), `oversample`, the samples of a `MediaElementAudioSourceNode` (the element plays its sound itself). |
| `WEBKIT_WITH_SERVICE_WORKERS`| `OFF`   | Service workers (install, update, `fetch` events for pages and what they load, messages, `clients`) and the Cache API (100 MB of text for each origin). Each view runs its own workers, and `clients` has the pages of that view only. A worker with no events stops after 30 seconds. Not done: push messages, background sync, navigation preload, the loads of `<video>` and `<audio>`. |
| `WEBKIT_WITH_SHARED_WORKERS` | `OFF`   | `SharedWorker`. The pages and frames of one view with the origin of the top page share a worker. It ends when the top page goes. Not done: a worker that more views share. |
| `WEBKIT_WITH_GEOLOCATION`    | `OFF`   | `navigator.geolocation` with the location service of Windows. The program asks the user in `WebViewConfiguration::askPermission`; without it, a page gets no position. A frame of another origin needs `allow="geolocation"`. Windows only. |
| `WEBKIT_WITH_NOTIFICATIONS`  | `OFF`   | `Notification`, and with `WEBKIT_WITH_SERVICE_WORKERS` `showNotification()` and the event `notificationclick`. The program shows them and keeps the answers of the user (`WebViewConfiguration::notifications`); without it, the permission is `denied`. A page can ask only after a click or a key. Not done: push messages, buttons, and pictures are not given to the program. |
| `WEBKIT_WITH_MEDIA_CAPTURE`  | `OFF`   | `getUserMedia()`, `MediaStream`, `srcObject`, and the stream nodes of Web Audio. Turns `WEBKIT_WITH_WEB_AUDIO` on. The program asks the user in `WebViewConfiguration::askPermission`; without it, a page gets no device. Windows only: on macOS a page finds no `mediaDevices`. Not done: `getDisplayMedia()`, `MediaRecorder`, `captureStream()`, the changes of `applyConstraints()`, `facingMode`. |
| `WEBKIT_WITH_WEBRTC`         | `OFF`   | `RTCPeerConnection` and `RTCDataChannel`: ICE with STUN and TURN over UDP, DTLS 1.2, SRTP, SCTP. Turns `WEBKIT_WITH_MEDIA_CAPTURE` on. Video is H.264. Sound that comes is Opus or G.711; sound that goes is G.711 only, because Windows has no encoder for Opus. A service that takes only Opus does not hear the user. Windows only. Not done: TURN over TCP or TLS, VP8, VP9 and AV1, simulcast, `RTCDTMFSender`, connections without `BUNDLE`. |

## Use

```cpp
#include <webkit/webkit.hpp>

struct Delegate : webkit::NavigationDelegate {
    void didFinishNavigation(webkit::WebView& view, const webkit::Navigation&) override {
        view.evaluateJavaScript("document.title", [](const std::string& json, const webkit::Error* error) {
            // json is the result as JSON, for example "\"Example Domain\"".
        });
    }
};

webkit::WebViewConfiguration config;
webkit::WebView view(config);
Delegate delegate;
view.navigationDelegate = &delegate;
view.setFrame(1024, 768);
view.load(webkit::URLRequest("https://example.com/"));

// macOS: put the view in a window.
NSView* nsView = (__bridge NSView*)view.nativeView();

// Windows: the view is a child window. Put it in your window and give it a size.
HWND child = static_cast<HWND>(view.nativeView());
SetParent(child, window);
MoveWindow(child, 0, 0, width, height, TRUE);
```

The application runs the main run loop (`NSApplication` on macOS). Without a GUI, call `webkit::platform::defaultPlatform().runLoop().run()`. On Windows, the run loop uses the messages of the thread: the application's own message loop (`GetMessage`, `DispatchMessage`) also runs it. The view follows the DPI of its window when the application is per-monitor DPI aware (see `examples/window/window.manifest`).

Pages talk to the application through `window.webkit.messageHandlers.<name>.postMessage(value)`:

```cpp
struct Handler : webkit::ScriptMessageHandler {
    void didReceiveScriptMessage(webkit::UserContentController&, const webkit::ScriptMessage& message) override {
        // message.body is the value as JSON.
    }
};
Handler handler;
config.userContentController->addScriptMessageHandler(&handler, "native");
```

## The example and the browser

`examples/window` is the smallest application: one window with one web view (about 80 lines; `main.mm` for macOS, `main_windows.cpp` for Windows). Start it with an address:

```sh
build/examples/window/webkit_window https://example.com/
```

Motor, a browser for macOS on this library, is in its own repository, `motor-browser`. It has this repository as a submodule.

## License

Apache License 2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
