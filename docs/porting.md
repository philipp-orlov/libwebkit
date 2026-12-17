<!-- Copyright (c) 2026 Philipp Orlov -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Porting libwebkit to a new system

The engine does not use system calls directly for fonts, images, drawing and the main loop. It uses the `webkit::platform::Platform` interface in `include/webkit/platform.hpp`. A port implements this interface. The network code is libhttp and libcore, which already run on macOS, Linux and Windows.

The status of the ports:

| System  | Platform file                                | Status                                   |
| ------- | -------------------------------------------- | ---------------------------------------- |
| macOS   | `src/platform/mac/platform_mac.mm`           | Done: Core Text, ImageIO, Core Graphics  |
| Linux   | `src/platform/linux/platform_linux.cpp`      | Stub: returns the headless platform      |
| Windows | `src/platform/windows/platform_windows.cpp`  | Stub: returns the headless platform      |

The headless platform (`src/platform/headless.cpp`) has fixed font metrics: a character is half an em wide. It decodes no images and draws nothing. The tests use it. It also keeps the Linux and Windows builds working before their ports exist.

## What a port supplies

1. A `RunLoop` on the main thread:
   - `post` runs a task soon. Other threads (the network threads) call it, so it must be thread-safe.
   - `addTimer` and `cancelTimer` run a task after a delay. Only the main thread calls them.
   - `run` and `stop` are for tests and command-line tools. A GUI application runs its own loop.
2. A `FontBackend`:
   - `font` gives a `Font` for a family list, a size, a weight and a style. The backend keeps the fonts. The display lists point to them, so do not delete a font while a view exists.
   - `Font::measure` gives the advance of UTF-8 text. `Font::offsetForX` gives the byte offset nearest to a position.
   - `registerFont` adds a web font (`@font-face`) from its file data. After this call, `font` must not give the fonts that it found before for that family.
3. `decodeImage`: decode PNG, JPEG, GIF and WebP (and SVG if the system can). Return null if the data is not an image.
4. `render`: draw a `DisplayList` (`include/webkit/display_list.hpp`) into an RGBA `Bitmap`. `WebView::takeSnapshot` uses it.
5. `genericFamily`: the font family of `serif`, `sans-serif`, `monospace`, `cursive`, `fantasy` and `system-ui`.
6. `createCanvas` (optional): give the pixels of a `<canvas>` and draw paths, text and images on them (`Canvas` in `platform.hpp`). The default gives null: the 2D context keeps its state but draws nothing. `MacCanvas` in `platform_mac.mm` is an example on Core Graphics.
7. `defaultPlatform()`: return the platform of the port.

## The view

The engine does not create windows. A `WebView` gives a display list (`WebView::displayList()`) and takes input (`mouseDown`, `keyDown`, `insertText` and the other input calls). It tells the application what it needs through `WebViewHost`: `setNeedsDisplay`, `setCursor`, the clipboard and the link under the pointer.

On macOS, `WebView::nativeView()` gives an `NSView` (`src/platform/mac/view_mac.mm`) that does this work. A port for another system can supply the same type of view:

1. Make a widget for the system's toolkit (for example, GTK or Win32).
2. On a paint event, draw `WebView::displayList()` with the system's 2D library. Scale it by `WebView::pageZoom()`.
3. Send the mouse, wheel and key events to the `WebView` input calls. Use CSS px, with the origin at the top left.
4. Set `WebView::host` to an object that redraws the widget on `setNeedsDisplay`.

## The display list

A display list is a flat array of `DisplayItem` values. Draw them in order. The coordinates are CSS px with y down.

- `Rect`, `Border`, `Text`, `Image`, `Gradient`, `Shadow` and `Line` draw.
- `Clip`, `Opacity` and `Transform` save the state and change it. `Restore` ends the last of them.
- `Text` items point to a `Font` of your backend. Their text is in `DisplayList::text`.

The macOS renderer (`drawDisplayList` in `platform_mac.mm`) is a complete example of about 400 lines.

## Steps for a new port

1. Copy `src/platform/headless.cpp` to the platform file of the system. Keep the class names unique.
2. Write the run loop. Run the tests: `webkit_test_net`, `webkit_test_js` and `webkit_test_webview` use the run loop.
3. Write the font backend. Compare the layout of a page with the same page in a browser of that system.
4. Write the image decoder and the renderer. Add a test like `tests/test_mac.cpp`, which checks the pixels of a snapshot.
5. Write the canvas. The canvas part of `tests/test_mac.cpp` shows the pixels to check.
6. Write the native view and an example browser for the system.
