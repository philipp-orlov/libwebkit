# Baseline of 2026-12-18

The state of libwebkit before the tasks of the Motor plan. The commit is `e9f62ac`.

## Build

- Computer: Apple silicon, macOS 26, Apple clang 21.
- Configuration: Release, Ninja, `-DWEBKIT_LIBS_DIR=/Users/philipp/projects/develop`, `-DWEBKIT_BUILD_EXAMPLES=ON`.
- Build folder: `/Users/philipp/projects/develop/build/webkit`.

## Tests

`ctest` reports 0 failures: 8 of 8 tests pass.

| Test | Result |
| --- | --- |
| `webkit_url` | Passed |
| `webkit_html` | Passed |
| `webkit_style` | Passed |
| `webkit_layout` | Passed |
| `webkit_net` | Passed |
| `webkit_js` | Passed |
| `webkit_webview` | Passed |
| `webkit_mac` | Passed |

## Pages in the browser

Each page was opened in `WebBrowser.app` with an empty data folder. The check is the title that the browser wrote to its history.

| Address | Result | Title |
| --- | --- | --- |
| `https://example.com/` | Loaded | Example Domain |
| `https://www.wikipedia.org/` | Loaded | Wikipedia |
| `https://news.ycombinator.com/` | Loaded | Hacker News |

No page failed. The pages were not compared by eye: the computer refused a picture of the window on this day.
