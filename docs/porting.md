<!-- Copyright (c) 2026 Philipp Orlov -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Porting libwebkit to a new system

The engine does not use system calls directly for fonts, images, drawing and the main loop. It uses the `webkit::platform::Platform` interface in `include/webkit/platform.hpp`. A port implements this interface. The network code is libhttp and libcore, which already run on macOS, Linux and Windows.

The status of the ports:

| System  | Platform file                                | Status                                   |
| ------- | -------------------------------------------- | ---------------------------------------- |
| macOS   | `src/platform/mac/platform_mac.mm`           | Done: Core Text, ImageIO, Core Graphics  |
| Linux   | `src/platform/linux/platform_linux.cpp`      | Stub: returns the headless platform      |
| Windows | `src/platform/windows/platform_windows.cpp`  | Done: DirectWrite, WIC, Direct2D         |

The headless platform (`src/platform/headless.cpp`) has fixed font metrics: a character is half an em wide. It decodes no images and draws nothing. The tests use it. It also keeps the Linux build working before its port exists.

## What a port supplies

1. A `RunLoop` on the main thread:
   - `post` runs a task soon. Other threads (the network threads) call it, so it must be thread-safe.
   - `addTimer` and `cancelTimer` run a task after a delay. Only the main thread calls them.
   - `run` and `stop` are for tests and command-line tools. A GUI application runs its own loop.
2. A `FontBackend`:
   - `font` gives a `Font` for a family list, a size, a weight and a style. The backend keeps the fonts. The display lists point to them, so do not delete a font while a view exists.
   - `Font::measure` gives the advance of UTF-8 text. `Font::offsetForX` gives the byte offset nearest to a position.
   - `FontDescription::features` is a list with commas: OpenType features (`ss02=1`), variations (`@wght=450`), and `!opsz` (`font-optical-sizing: none`: the optical size does not follow the font size).
   - A family without an italic face: give the upright face its usual widths, and slant the glyphs when you draw them.
   - `registerFont` adds a web font (`@font-face`) from its file data. After this call, `font` must not give the fonts that it found before for that family.
3. `decodeImage`: decode PNG, JPEG, GIF and WebP (and SVG if the system can). Return null if the data is not an image.
4. `render`: draw a `DisplayList` (`include/webkit/display_list.hpp`) into an RGBA `Bitmap`. `WebView::takeSnapshot` uses it.
5. `genericFamily`: the font family of `serif`, `sans-serif`, `monospace`, `cursive`, `fantasy` and `system-ui`.
6. `createCanvas` (optional): give the pixels of a `<canvas>` and draw paths, text and images on them (`Canvas` in `platform.hpp`). The default gives null: the 2D context keeps its state but draws nothing. `MacCanvas` in `platform_mac.mm` is an example on Core Graphics.
7. `createMediaPlayer` and `canPlayMedia` (optional): give a player for the file of a `<video>` or an `<audio>` element (`MediaPlayer` in `platform.hpp`). The player loads the file and plays the sound. The page reads its state and its frame on a timer (`src/page/media.cpp`); the player makes no calls into the engine. The default gives null: the elements have no source that plays. `media_mac.mm` is an example on AVFoundation, `media_windows.cpp` one on the media engine of Media Foundation.
8. `dateFormat` (optional): set this member from the user's region. It gives the formats of date and time fields (`DateFormat` in `platform.hpp`). The default is the format of the United States.
9. `defaultPlatform()`: return the platform of the port.

## The view

The engine does not create windows. A `WebView` gives a display list (`WebView::displayList()`) and takes input (`mouseDown`, `keyDown`, `insertText` and the other input calls). It tells the application what it needs through `WebViewHost`: `setNeedsDisplay`, `setCursor`, the clipboard and the link under the pointer.

On macOS, `WebView::nativeView()` gives an `NSView` (`src/platform/mac/view_mac.mm`) that does this work. On Windows, it gives an `HWND` (`src/platform/windows/view_windows.cpp`). A port for another system can supply the same type of view:

1. Make a widget for the system's toolkit (for example, GTK or Win32).
2. On a paint event, draw `WebView::displayList()` with the system's 2D library. Scale it by `WebView::pageZoom()`.
3. Send the mouse, wheel and key events to the `WebView` input calls. Use CSS px, with the origin at the top left.
4. Set `WebView::host` to an object that redraws the widget on `setNeedsDisplay`.

## The display list

A display list is a flat array of `DisplayItem` values. Draw them in order. The coordinates are CSS px with y down.

- `Rect`, `Border`, `Text`, `Image`, `Gradient`, `Shadow` and `Line` draw.
- `Clip`, `Opacity` and `Transform` save the state and change it. `Restore` ends the last of them.
- `Text` items point to a `Font` of your backend. Their text is in `DisplayList::text`.
- `Filter` starts a group that ends at its `Restore`. Draw the items of the group into a picture of float pixels. Call `runFilter` on the picture. Draw the picture. `drawFiltered` in `platform_mac.mm` is the example.

The macOS renderer (`drawDisplayList` in `platform_mac.mm`) is a complete example of about 400 lines.

## Performance

A frame has four steps. The engine does the first three. The port does the last one.

| Step   | What it does                                        | Who      |
| ------ | --------------------------------------------------- | -------- |
| Style  | Computes the styles that a change can affect        | Engine   |
| Layout | Makes the boxes again, unless only paint changed    | Engine   |
| Paint  | Makes the display list for the viewport             | Engine   |
| Draw   | Draws the display list with the system's 2D library | Port     |

The numbers below are from macOS (Core Graphics, 1200 x 900 CSS px at scale 2, an article of en.wikipedia.org). Use them to judge a new port.

| Case                                   | Time      |
| -------------------------------------- | --------- |
| Paint after a scroll                   | 0.4 ms    |
| Draw after a scroll                    | 0.8 ms    |
| A color change of one element          | 0.4 ms    |
| A pointer move                         | 0.4 ms    |
| A full style pass and layout           | 6.6 ms    |

### What the engine does for the port

1. The engine takes the items outside the viewport out of the display list (`cullDisplayList` in `src/paint/painter.cpp`). Draw the whole list on each paint event. Do not cull it again.
2. The engine gives each `Opacity` item the bounds of its content in `x`, `y`, `w`, `h` (`w` is 0 when the bounds are not known).
3. The engine calls `WebViewHost::setNeedsDisplay` only when the picture can change. Do not draw on a timer.
4. The engine keeps the widths of words of 64 bytes or less (`measureText` in `src/layout/layout.cpp`). `Font::measure` gets each other text again.
5. The engine gives the damage of each frame (`WebView::takeDamage`): the move of the old picture by the scroll, and the rectangles to draw again. See "Damage" below.

### What the port must do

1. Make each opacity layer as small as its bounds. A layer without bounds is as large as the clip, and the system then blends the full view for each small icon. On macOS, the cull pass and this change together made the draw step 20 times faster (27 ms to 1.3 ms).
   - Linux (Cairo): call `cairo_rectangle` and `cairo_clip` with the bounds, then `cairo_push_group`. End with `cairo_pop_group_to_source` and `cairo_paint_with_alpha`.
   - Linux (Skia): call `SkCanvas::saveLayerAlphaf` with the bounds.
   - Windows (Direct2D): call `PushLayer` with `D2D1_LAYER_PARAMETERS1::contentBounds` set to the bounds and `opacity` set to the alpha.
2. Keep the shaped text. Shaping (glyph choice, kerning) costs much more than drawing. Layout measures a text and each frame draws it again. On macOS, a map in each font from (letter spacing, text) to the shaped line took 30% off the draw step and 10% to 20% off a full style and layout pass.
   - Linux (Pango or HarfBuzz): keep the `PangoGlyphString` or the glyphs and positions of the `hb_buffer_t`. Use the same map for `Font::measure` and for the `Text` items.
   - Windows (DirectWrite): keep the `IDWriteTextLayout`, or the glyph run from `IDWriteTextAnalyzer`. Use it for `Font::measure` and for `DrawGlyphRun`.
   - Do not put the color in the key. Set the color when you draw (the Cairo source, the Direct2D brush).
   - Limit the map. The macOS font drops all lines when it has 4096.
3. Draw into the window's surface in the paint event. Do not use `Platform::render` for the view: it copies the pixels to an RGBA bitmap, which is for snapshots only.
4. Decode each image one time, into the pixel format that the 2D library draws without a conversion (Cairo: premultiplied `CAIRO_FORMAT_ARGB32`; Direct2D: an `ID2D1Bitmap` of the render target). Keep that object in your `Image` subclass. Keep also the last scaled copy of each image, at its size in device pixels, and draw it at whole device pixels (`MacImage::scaled`): a page draws an image at the same size frame after frame, and good scaling costs much more than a copy. On macOS this took the image part of a frame of amazon.com from 42% to 11%.
5. Keep each `Font` for its `FontDescription`. The engine asks for the font of each style, so `FontBackend::font` must be a map lookup in the usual case.
6. Keep the system's font objects for the generic families and the fallback fonts. Do not search the system's font list for each text.

### Damage

A view that keeps its last picture draws much less. On macOS at 1300 x 950 px, a frame of a scroll of amazon.com went from 5.5 ms to 0.8 ms or less, and a pointer move from 5.5 ms to 0.02 ms.

1. Keep the picture of the last frame in a buffer of the size of the view, in device pixels.
2. In the paint event, call `WebView::displayList()`, then `WebView::takeDamage()`.
3. If `Damage::all` is set, draw the whole list.
4. Else move the old picture by `scrollX`, `scrollY` (multiply by the device pixels for each px: the result is a whole number).
5. For each rectangle in `Damage::rects`: set the clip to the rectangle in whole device pixels, call `displayItemsIn(list, rect, items)`, and draw `items` as you draw `DisplayList::items`.
6. Use two or more buffers when the system can still read the buffer that it shows. Copy the last picture to the next buffer with the move. The macOS view does this with `IOSurface` objects (`updateLayer` in `src/platform/mac/view_mac.mm`). The Windows view keeps two Direct2D bitmaps on the GPU, copies the picture to the back buffer of a flip-model swap chain, and gives `Present1` the damage rectangles (`frame` in `src/platform/windows/view_windows.cpp`).
7. Draw the whole list when that is faster than the copy. The macOS view measures both.
8. Test the port: draw the whole list into a second buffer after each frame, and compare the two buffers. Pixels can differ by 2 steps of 255, because a box at another scroll offset has other rounding. The macOS and Windows views do this check when `WEBKIT_DAMAGE_CHECK` is set, and print frame times when `WEBKIT_DAMAGE_LOG` is set.

How the engine finds the damage: `diffDisplayLists` in `src/paint/painter.cpp` gives each drawing item a key of all that decides its pixels (the item, its place on the view, the groups around it). Items of the two lists with the same key, in the same order, drew the same pixels. The other items are the damage. A comparison takes 0.02 to 0.07 ms for 150 to 550 items.

### How to measure a port

1. Time `WebView::displayList()` and your draw function for each frame of a scroll. `displayList()` includes style, layout and paint.
2. Read `Page::fullStylePasses`, `Page::layoutPasses` and `Page::paintOnlyUpdates` (`src/page/page.hpp`) to see which steps ran.
3. Profile the draw function. If one system call has most of the time, look for a layer, a text or an image that the port makes again for each frame.
4. Set `Page::verifyPaintOnly` in tests. The engine then makes a layout after each update that kept the boxes, and counts the display lists that differ in `Page::paintOnlyMismatches`.
5. Set `Page::verifyRestyle` in tests. The engine then computes all styles after each style pass for a part of the tree, and counts the display lists that differ in `Page::restyleMismatches`.

### What the engine does not do yet

- A resize of the view computes all styles again when a media query has another result or a length has a viewport unit. Otherwise only the layout runs.
- A layout makes all boxes again. No part of the box tree stays. (A layout of en.wikipedia.org/wiki/Cat, 14050 elements, takes 5 ms on macOS.)
- A node that comes or goes computes the styles of a large part of the page when the argument of a `:has()` reads the place of an element (`:has(+ p)`, `:has(:nth-child(2))`), or when the change has what the argument reads and the compound with `:has()` has no tag, class or id (en.wikipedia.org, github.com: 20 ms to 25 ms).
- The engine has no tiles and no layers of its own. A scroll paints the viewport again; the view draws only the damage.
- Large gradients and blurred shadows are drawn again for each frame. On a page with many of them (amazon.com), they are half of the draw step (6 ms a frame on macOS).

## Steps for a new port

1. Copy `src/platform/headless.cpp` to the platform file of the system. Keep the class names unique.
2. Write the run loop. Run the tests: `webkit_test_net`, `webkit_test_js` and `webkit_test_webview` use the run loop.
3. Write the font backend. Compare the layout of a page with the same page in a browser of that system.
4. Write the image decoder and the renderer. Add a test like `tests/test_mac.cpp`, which checks the pixels of a snapshot.
5. Write the canvas. The canvas part of `tests/test_mac.cpp` shows the pixels to check.
6. Write the native view and an example browser for the system.
