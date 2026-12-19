# Silent requests: the approved list

A silent request is a request that the browser makes by itself, which the user did not ask for and the open page did not ask for. Motor must make none (the update check of the plan, when it is there, is the only exception).

## The check

Run this command before each release. Each result must be on the approved list.

```sh
grep -rnE "NSURLSession|CFNetwork|NSURLConnection|AVPlayer|AVURLAsset|initWithContentsOfURL|dataWithContentsOfURL" src include examples
```

## The approved list (2026-12-18)

| Result | Why it is safe |
| --- | --- |
| `src/platform/mac/media_mac.mm`: `AVPlayer`, `AVPlayerItem`, `AVURLAsset` | The player of `<video>` and `<audio>`. It loads only the media that the open page asks for. These requests do not go through the loader yet (task P3.5 of the plan). |
| `examples/webbrowser/Data.mm`: `initWithContentsOfURL` in `cachedIconForHost` | The URL is a file in the `Icons` folder of the data folder. |

These calls read local files and are not in the pattern: `arrayWithContentsOfURL` for `History.plist` and `Bookmarks.plist` (`Data.mm`).

## System services

- **The page (the class `WebKitView`).** The view is not a text view of the system and does not use the text input interface of the system. It has no spell check, no automatic text replacement, no Look Up, no data detectors, and no link previews. Nothing must be turned off.
- **The address field.** Automatic completion, spelling correction, continuous spell check, text replacement, and inline prediction are off (`AddressField.mm`). The field completes only from the local history and the bookmarks.
- **The share item.** It gives the address of the page to an application that the user selects. This is an action of the user.

## Rules

1. Do not add search suggestions from a search engine.
2. Do not add a service that sends visited addresses, or their hashes, to a company.
3. Do not add telemetry, crash upload, or a usage count.
4. Keep DuckDuckGo as the default search engine.

## The result of 2026-12-18

Motor ran for 5 minutes on the start page with an empty data folder. Text was typed in the address field without Return. The request log had no line. One sample each second showed no TCP or UDP connection of the process.
