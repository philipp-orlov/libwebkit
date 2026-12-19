// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The smallest application on libwebkit for Windows: one window with one web view. The title of the window is the
// title of the page.
//
// Usage: webkit_window [url]

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <memory>
#include <string>

#include "webkit/platform.hpp"
#include "webkit/webkit.hpp"

using namespace webkit;

namespace {

std::wstring widen(const std::string& utf8)
{
    std::wstring out(std::size_t(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), out.data(), int(out.size()));
    return out;
}

std::string narrow(const wchar_t* utf16)
{
    std::string out(std::size_t(WideCharToMultiByte(CP_UTF8, 0, utf16, -1, nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, utf16, -1, out.data(), int(out.size()), nullptr, nullptr);
    out.resize(out.size() - 1);
    return out;
}

/// The delegates of the view: this example only writes a load that failed to the debugger's output.
struct Host final : NavigationDelegate
{
    void didFailProvisionalNavigation(WebView&, const Navigation&, const Error& error) override
    {
        OutputDebugStringW(widen("The page did not load: " + error.description + "\n").c_str());
    }
};

HWND child = nullptr;

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    switch (message) {
    case WM_SIZE:
        // The view fills the window.
        if (child)
            MoveWindow(child, 0, 0, LOWORD(l), HIWORD(l), TRUE);
        return 0;
    case WM_SETFOCUS:
        if (child)
            SetFocus(child);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, w, l);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = windowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"WebKitWindow";
    RegisterClassExW(&wc);

    // The size is in px: the window has it at any DPI.
    const UINT dpi = GetDpiForSystem();
    RECT frame{0, 0, MulDiv(1000, int(dpi), 96), MulDiv(700, int(dpi), 96)};
    AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"WebKit", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                                  frame.right - frame.left, frame.bottom - frame.top, nullptr, nullptr, instance, nullptr);

    // A view with the default configuration keeps its cookies and its storage in the default website data store.
    auto view = std::make_unique<WebView>(WebViewConfiguration());
    Host host;
    view->navigationDelegate = &host;
    view->onChange = [window](WebView& v) { SetWindowTextW(window, widen(v.title().empty() ? std::string("WebKit") : v.title()).c_str()); };
    child = static_cast<HWND>(view->nativeView());
    SetParent(child, window);
    RECT client;
    GetClientRect(window, &client);
    MoveWindow(child, 0, 0, client.right, client.bottom, FALSE);

    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    view->load(URLRequest(count > 1 ? narrow(arguments[1]) : std::string("https://example.com/")));
    LocalFree(arguments);

    ShowWindow(window, show);
    SetFocus(child);
    platform::defaultPlatform().runLoop().run();
    child = nullptr;
    view.reset();
    return 0;
}
