// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The window of a WebView on Windows (class "WebKitView", a child window): it shows the view's display list through a
// DXGI swap chain of the flip model, and gives the view the mouse, the wheel, the keys and the text of an input
// method. The view keeps its last picture on the GPU: for a new frame it moves that picture by the scroll and draws
// only the damage (WebView::takeDamage), then gives the swap chain the picture and the rectangles that changed. Its
// own WebViewHost passes what it does not do itself to the host that the application set before nativeView()
// (setNeedsDisplay, the cursor, the tooltip and the clipboard are the window's).

#include "platform/windows/win.hpp"

#include <commctrl.h>
#include <dxgi1_3.h>
#include <imm.h>
#include <ole2.h>
#include <shellapi.h>
#include <windowsx.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "webkit/webkit.hpp"

using namespace webkit;
using namespace webkit::platform::win;

namespace {

double milliseconds()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

class ViewWindow;

struct ViewHost final : WebViewHost
{
    ViewWindow* window = nullptr;
    WebViewHost* next = nullptr;

    void setNeedsDisplay(WebView& v) override;
    void setCursor(WebView& v, CursorType cursor) override;
    void setToolTip(WebView& v, const std::string& text) override;
    void hoverLink(WebView& v, const std::string& url) override
    {
        if (next)
            next->hoverLink(v, url);
    }
    void consoleMessage(WebView& v, int level, const std::string& text) override
    {
        if (next)
            next->consoleMessage(v, level, text);
    }
    void writeClipboard(const std::string& text) override;
    std::string readClipboard() override;
    std::vector<WebFile> readClipboardFiles() override;
};

/// The page of the view of a WebView: the WebView itself.
struct WebViewPage final : ViewPage
{
    explicit WebViewPage(WebView& v) : view(v) {}
    WebView& view;

    void setFrame(float width, float height) override { view.setFrame(width, height); }
    void setDeviceScale(float scale) override { view.setDeviceScale(scale); }
    void setPrefersDarkColorScheme(bool dark) override { view.setPrefersDarkColorScheme(dark); }
    void setFocused(bool focused) override { view.setFocused(focused); }
    void mouseMove(float x, float y, int modifiers) override { view.mouseMove(x, y, modifiers); }
    void mouseDown(float x, float y, MouseButton button, int clickCount, int modifiers) override { view.mouseDown(x, y, button, clickCount, modifiers); }
    void mouseUp(float x, float y, MouseButton button, int clickCount, int modifiers) override { view.mouseUp(x, y, button, clickCount, modifiers); }
    void mouseExit() override { view.mouseExit(); }
    void scrollWheel(float x, float y, float deltaX, float deltaY, int modifiers) override { view.scrollWheel(x, y, deltaX, deltaY, modifiers); }
    void keyDown(const KeyEventInfo& key) override { view.keyDown(key); }
    void keyUp(const KeyEventInfo& key) override { view.keyUp(key); }
    void copy() override { view.copy(); }
    void cut() override { view.cut(); }
    void paste() override { view.paste(); }
    void selectAll() override { view.selectAll(); }
    void insertText(const std::string& text) override { view.insertText(text); }
    bool dragMove(float x, float y, int modifiers, const std::vector<std::string>& types) override { return view.dragMove(x, y, modifiers, types); }
    void dragExit() override { view.dragExit(); }
    void dropFiles(float x, float y, int modifiers, const std::vector<std::string>& paths) override
    {
        std::vector<WebFile> files;
        for (const std::string& path : paths)
            if (WebFile file; readFile(path, file))
                files.push_back(std::move(file));
        view.dropFiles(x, y, modifiers, std::move(files));
    }
    AccessibilityNode accessibilityTree() override { return view.accessibilityTree(); }
    bool accessibilityPress(std::uint64_t id) override { return view.accessibilityPress(id); }
    bool accessibilityFocus(std::uint64_t id) override { return view.accessibilityFocus(id); }
    bool frame(const std::function<void(const std::uint8_t*, std::size_t, std::size_t, std::size_t)>&) override { return false; }
};

int modifiers()
{
    int m = 0;
    if (GetKeyState(VK_SHIFT) < 0)
        m |= ModifierShift;
    if (GetKeyState(VK_CONTROL) < 0)
        m |= ModifierControl;
    if (GetKeyState(VK_MENU) < 0)
        m |= ModifierAlt;
    if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0)
        m |= ModifierMeta;
    if (GetKeyState(VK_CAPITAL) & 1)
        m |= ModifierCapsLock;
    return m;
}

/// KeyboardEvent.code, key and keyCode of the keys that type no text.
struct SpecialKey
{
    UINT virtualKey;
    const char* code;
    const char* key;
    int keyCode;
};

const SpecialKey kSpecial[] = {
    {VK_RETURN, "Enter", "Enter", 13},       {VK_TAB, "Tab", "Tab", 9},
    {VK_BACK, "Backspace", "Backspace", 8},  {VK_DELETE, "Delete", "Delete", 46},
    {VK_ESCAPE, "Escape", "Escape", 27},     {VK_INSERT, "Insert", "Insert", 45},
    {VK_LEFT, "ArrowLeft", "ArrowLeft", 37}, {VK_RIGHT, "ArrowRight", "ArrowRight", 39},
    {VK_UP, "ArrowUp", "ArrowUp", 38},       {VK_DOWN, "ArrowDown", "ArrowDown", 40},
    {VK_HOME, "Home", "Home", 36},           {VK_END, "End", "End", 35},
    {VK_PRIOR, "PageUp", "PageUp", 33},      {VK_NEXT, "PageDown", "PageDown", 34},
    {VK_F1, "F1", "F1", 112},  {VK_F2, "F2", "F2", 113},  {VK_F3, "F3", "F3", 114},  {VK_F4, "F4", "F4", 115},
    {VK_F5, "F5", "F5", 116},  {VK_F6, "F6", "F6", 117},  {VK_F7, "F7", "F7", 118},  {VK_F8, "F8", "F8", 119},
    {VK_F9, "F9", "F9", 120},  {VK_F10, "F10", "F10", 121}, {VK_F11, "F11", "F11", 122}, {VK_F12, "F12", "F12", 123},
};

/// KeyboardEvent.code of the keys that type text, by scan code (the US layout's names, as browsers give them).
const char* codeOf(UINT scan)
{
    switch (scan) {
    case 0x1E: return "KeyA"; case 0x30: return "KeyB"; case 0x2E: return "KeyC"; case 0x20: return "KeyD";
    case 0x12: return "KeyE"; case 0x21: return "KeyF"; case 0x22: return "KeyG"; case 0x23: return "KeyH";
    case 0x17: return "KeyI"; case 0x24: return "KeyJ"; case 0x25: return "KeyK"; case 0x26: return "KeyL";
    case 0x32: return "KeyM"; case 0x31: return "KeyN"; case 0x18: return "KeyO"; case 0x19: return "KeyP";
    case 0x10: return "KeyQ"; case 0x13: return "KeyR"; case 0x1F: return "KeyS"; case 0x14: return "KeyT";
    case 0x16: return "KeyU"; case 0x2F: return "KeyV"; case 0x11: return "KeyW"; case 0x2D: return "KeyX";
    case 0x15: return "KeyY"; case 0x2C: return "KeyZ";
    case 0x02: return "Digit1"; case 0x03: return "Digit2"; case 0x04: return "Digit3"; case 0x05: return "Digit4";
    case 0x06: return "Digit5"; case 0x07: return "Digit6"; case 0x08: return "Digit7"; case 0x09: return "Digit8";
    case 0x0A: return "Digit9"; case 0x0B: return "Digit0";
    case 0x39: return "Space"; case 0x0C: return "Minus"; case 0x0D: return "Equal"; case 0x1A: return "BracketLeft";
    case 0x1B: return "BracketRight"; case 0x2B: return "Backslash"; case 0x27: return "Semicolon"; case 0x28: return "Quote";
    case 0x33: return "Comma"; case 0x34: return "Period"; case 0x35: return "Slash"; case 0x29: return "Backquote";
    case 0x56: return "IntlBackslash";
    default: return "";
    }
}

/// The key of a WM_KEYDOWN or WM_KEYUP; `typed` is the text of its WM_CHAR messages.
KeyEventInfo keyInfo(WPARAM vk, LPARAM l, bool down, const std::wstring& typed)
{
    KeyEventInfo info;
    info.modifiers = modifiers();
    info.repeat = down && (l & (1 << 30));
    const UINT scan = UINT((l >> 16) & 0xFF);
    const bool extended = (l >> 24) & 1;
    for (const SpecialKey& s : kSpecial)
        if (s.virtualKey == vk) {
            info.code = vk == VK_RETURN && extended ? "NumpadEnter" : s.code;
            info.key = s.key;
            info.keyCode = s.keyCode;
            return info;
        }
    info.code = codeOf(scan);
    // The key without Control and Alt (Ctrl+C is "c"); with them, the character that the layout gives (AltGr).
    std::string key = narrow(typed);
    if (key.empty() || std::uint8_t(key[0]) < 0x20) {
        BYTE state[256] = {};
        GetKeyboardState(state);
        state[VK_CONTROL] = state[VK_LCONTROL] = state[VK_RCONTROL] = 0;
        state[VK_MENU] = state[VK_LMENU] = state[VK_RMENU] = 0;
        wchar_t buffer[8] = {};
        const int n = ToUnicodeEx(UINT(vk), scan, state, buffer, 8, 4 /* no change of the keyboard's state */, GetKeyboardLayout(0));
        key = n > 0 ? narrow(std::wstring_view(buffer, std::size_t(n))) : std::string();
    }
    info.key = key.empty() ? std::string("Unidentified") : key;
    // (The legacy code of Windows browsers is the virtual key: 65 for A, 186 for ";" on a US keyboard.)
    info.keyCode = int(vk);
    // Text: the characters the key typed (not control characters). AltGr is Control and Alt: its text is text.
    if (!typed.empty() && typed[0] >= 0x20 && typed[0] != 0x7F) {
        info.text = narrow(typed);
        if ((info.modifiers & ModifierControl) && (info.modifiers & ModifierAlt))
            info.modifiers &= ~(ModifierControl | ModifierAlt);
    }
    return info;
}

/// The files that the user drags over a view. OLE can hold it longer than the window lives: window is null then.
class DropTarget final : public IDropTarget
{
public:
    explicit DropTarget(ViewWindow* w) : window(w) {}
    ViewWindow* window;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        *out = id == IID_IUnknown || id == IID_IDropTarget ? this : nullptr;
        if (!*out)
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++count_); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const long left = --count_;
        if (left == 0)
            delete this;
        return ULONG(left);
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL at, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL at, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL at, DWORD* effect) override;

private:
    long count_ = 1;
    std::vector<std::string> types_;  ///< of the files of the drag
};

class ViewWindow
{
public:
    static ViewWindow* of(HWND hwnd) { return reinterpret_cast<ViewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)); }

    HWND hwnd = nullptr;
    ViewPage* page = nullptr;  ///< where the input goes; null after detach
    WebView* view = nullptr;   ///< null for the page of another process (and after detach)
    std::unique_ptr<WebViewPage> own;  // (the page of a WebView)
    ViewHost host;
    std::unique_ptr<WindowAccessibility> accessibility;
    HCURSOR cursor = LoadCursor(nullptr, IDC_ARROW);
    bool cursorHidden = false;

    void detach()
    {
        if (view && view->host == &host)
            view->host = host.next;
        view = nullptr;
        page = nullptr;
    }

    /// Draws a frame soon (once for any number of calls before it).
    void scheduleFrame()
    {
        if (frameScheduled_)
            return;
        frameScheduled_ = true;
        auto alive = alive_;
        platform::defaultPlatform().runLoop().post([this, alive] {
            if (!*alive)
                return;
            frameScheduled_ = false;
            frame(false);
        });
    }

    void setToolTip(const std::string& text)
    {
        if (!tooltip_)
            return;
        std::wstring wide = widen(text);
        TOOLINFOW info{};
        info.cbSize = sizeof info;
        info.hwnd = hwnd;
        info.uId = 1;
        info.lpszText = wide.data();
        SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, LPARAM(&info));
        SendMessageW(tooltip_, TTM_ACTIVATE, !text.empty(), 0);
    }

    LRESULT handle(UINT message, WPARAM w, LPARAM l);
    float scale() const { return float(GetDpiForWindow(hwnd)) / 96.f; }

private:

    void sizeChanged()
    {
        RECT r;
        GetClientRect(hwnd, &r);
        if (page) {
            page->setDeviceScale(scale());
            page->setFrame(float(r.right - r.left) / scale(), float(r.bottom - r.top) / scale());
        }
        if (tooltip_) {
            TOOLINFOW info{};
            info.cbSize = sizeof info;
            info.hwnd = hwnd;
            info.uId = 1;
            info.rect = r;
            SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, LPARAM(&info));
        }
    }

    void themeChanged()
    {
        DWORD light = 1, size = sizeof light;
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                     RRF_RT_REG_DWORD, nullptr, &light, &size);
        if (page)
            page->setPrefersDarkColorScheme(light == 0);
    }

    void dropSurfaces()
    {
        if (context_)
            context_->SetTarget(nullptr);
        backBuffer_.Reset();
        pictures_[0].Reset();
        pictures_[1].Reset();
        front_ = -1;
    }

    void dropSwapChain()
    {
        dropSurfaces();
        if (wait_)
            UnregisterWaitEx(wait_, INVALID_HANDLE_VALUE);  // (also waits for a callback that runs now)
        wait_ = nullptr;
        waiting_ = signaled_ = false;
        ++chain_;
        if (waitable_)
            CloseHandle(waitable_);
        waitable_ = nullptr;
        swapChain_.Reset();
        context_.Reset();
        width_ = height_ = 0;
    }

    bool ensureSwapChain(UINT w, UINT h)
    {
        Graphics& g = graphics();
        if (swapChain_ && generation_ != g.generation)
            dropSwapChain();
        if (!swapChain_) {
            if (!g.dxgi)
                return false;
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory2> factory;
            if (FAILED(g.dxgi->GetAdapter(adapter.GetAddressOf())) || FAILED(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf()))))
                return false;
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = w;
            desc.Height = h;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 2;
            desc.Scaling = DXGI_SCALING_NONE;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            ComPtr<IDXGISwapChain1> chain;
            if (FAILED(factory->CreateSwapChainForHwnd(g.d3d.Get(), hwnd, &desc, nullptr, nullptr, chain.GetAddressOf())) ||
                FAILED(chain.As(&swapChain_)))
                return false;
            factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
            // (One frame in the queue: the main thread does not wait in Present, and the picture is not late.)
            swapChain_->SetMaximumFrameLatency(1);
            waitable_ = swapChain_->GetFrameLatencyWaitableObject();
            context_ = g.createContext();
            generation_ = g.generation;
            width_ = w;
            height_ = h;
            return context_ != nullptr;
        }
        if (w != width_ || h != height_) {
            dropSurfaces();
            if (FAILED(swapChain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))) {
                dropSwapChain();
                return false;
            }
            width_ = w;
            height_ = h;
        }
        return true;
    }

    /// The pictures of the view and the bitmap of the back buffer.
    bool ensureSurfaces()
    {
        const D2D1_BITMAP_PROPERTIES1 picture{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE}, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
        // (The page of another process has one: a new frame goes into it.)
        for (int i = 0; i < (view ? 2 : 1); ++i)
            if (!pictures_[i] && FAILED(context_->CreateBitmap(D2D1::SizeU(width_, height_), nullptr, 0, picture, pictures_[i].GetAddressOf())))
                return false;
        if (!backBuffer_) {
            ComPtr<IDXGISurface> surface;
            const D2D1_BITMAP_PROPERTIES1 buffer{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE}, 96, 96,
                                                 D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, nullptr};
            if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(surface.GetAddressOf()))) ||
                FAILED(context_->CreateBitmapFromDxgiSurface(surface.Get(), buffer, backBuffer_.GetAddressOf())))
                return false;
        }
        return true;
    }

    /// True when the swap chain can take a frame now (the wait took the signal of its waitable object); else a frame
    /// comes when it can.
    bool ready()
    {
        if (!waitable_ || WaitForSingleObject(waitable_, 0) == WAIT_OBJECT_0)
            return true;
        if (waiting_)
            return false;
        struct Arg
        {
            ViewWindow* self;
            std::shared_ptr<bool> alive;
            std::uint64_t chain;
        };
        auto* arg = new Arg{this, alive_, chain_};
        // (The wait runs once; its handle goes when the next wait is made, as UnregisterWait inside the callback
        // is not allowed.)
        if (wait_)
            UnregisterWait(wait_);
        wait_ = nullptr;
        if (!RegisterWaitForSingleObject(
                &wait_, waitable_,
                [](void* p, BOOLEAN) {
                    std::unique_ptr<Arg> a(static_cast<Arg*>(p));
                    platform::defaultPlatform().runLoop().post([self = a->self, alive = a->alive, chain = a->chain] {
                        if (!*alive || chain != self->chain_)
                            return;
                        self->waiting_ = false;
                        self->signaled_ = true;
                        self->frame(false);
                    });
                },
                arg, INFINITE, WT_EXECUTEONLYONCE)) {
            delete arg;
            wait_ = nullptr;
            return true;
        }
        waiting_ = true;
        return false;
    }

public:
    /// Draws the display list into the swap chain. `now`: in WM_PAINT (the system shows the window now).
    void frame(bool now)
    {
        if (!page || !hwnd)
            return;
        // A view that does not show (a tab behind another one, a minimized window) keeps no pictures. The system paints
        // it when it shows again; the damage until then stays with the view.
        if (!IsWindowVisible(hwnd) || IsIconic(GetAncestor(hwnd, GA_ROOT))) {
            dropSwapChain();
            return;
        }
        RECT client;
        GetClientRect(hwnd, &client);
        const UINT w = UINT(std::max<LONG>(1, client.right - client.left)), h = UINT(std::max<LONG>(1, client.bottom - client.top));
        if (!ensureSwapChain(w, h))
            return;
        // The swap chain takes one frame at a time: a frame waits until the last one is on the screen (in WM_PAINT
        // the system shows the window now, so it waits here). signaled_: this frame took the signal and has not
        // presented yet.
        if (!signaled_) {
            if (now)
                signaled_ = !waitable_ || WaitForSingleObject(waitable_, 100) == WAIT_OBJECT_0;
            else if (ready())
                signaled_ = true;
            else
                return;
        }
        if (!ensureSurfaces()) {
            dropSwapChain();
            return;
        }
        if (!view) {
            frameOfPage(now);
            return;
        }
        const double start = milliseconds();
        const DisplayList& list = view->displayList();
        Damage damage = view->takeDamage();
        const float pixelsPerPx = scale() * view->pageZoom();
        if (pixelsPerPx != pixelsPerPx_) {
            pixelsPerPx_ = pixelsPerPx;
            front_ = -1;
        }
        const RECT whole{0, 0, LONG(w), LONG(h)};
        bool all = damage.all || front_ < 0;
        const LONG moveX = std::lround(damage.scrollX * pixelsPerPx), moveY = std::lround(damage.scrollY * pixelsPerPx);
        std::vector<RECT> rects;
        if (!all) {
            for (const DamageRect& r : damage.rects) {
                RECT device{LONG(std::floor(r.x * pixelsPerPx)), LONG(std::floor(r.y * pixelsPerPx)), LONG(std::ceil((r.x + r.w) * pixelsPerPx)),
                            LONG(std::ceil((r.y + r.h) * pixelsPerPx))};
                RECT inside;
                if (IntersectRect(&inside, &device, &whole))
                    rects.push_back(inside);
            }
        }
        const bool moved = !all && (moveX != 0 || moveY != 0);
        // (Nothing changed: the signal stays for the next frame.)
        if (!all && !moved && rects.empty() && !now)
            return;
        if (all || moved || !rects.empty()) {
            // The picture of this frame: the last one (moved by the scroll into the other picture), with the damage drawn again.
            int to = front_ < 0 ? 0 : front_;
            if (moved) {
                to = 1 - front_;
                const LONG x0 = std::max(0L, moveX), y0 = std::max(0L, moveY), x1 = std::min(LONG(w), LONG(w) + moveX),
                           y1 = std::min(LONG(h), LONG(h) + moveY);
                if (x0 < x1 && y0 < y1) {
                    const D2D1_POINT_2U at{UINT32(x0), UINT32(y0)};
                    const D2D1_RECT_U from{UINT32(x0 - moveX), UINT32(y0 - moveY), UINT32(x1 - moveX), UINT32(y1 - moveY)};
                    pictures_[to]->CopyFromBitmap(&at, pictures_[front_].Get(), &from);
                }
            }
            context_->SetTarget(pictures_[to].Get());
            context_->BeginDraw();
            context_->SetTransform(D2D1::Matrix3x2F::Scale(pixelsPerPx, pixelsPerPx));
            DrawOptions options;
            options.clearType = true;
            if (all) {
                const double t0 = milliseconds();
                drawDisplayList(context_.Get(), list, options);
                fullDrawMs_ = milliseconds() - t0;
                ++fullFrames_;
            } else {
                for (const RECT& r : rects) {
                    const D2D1_RECT_F px = D2D1::RectF(float(r.left) / pixelsPerPx, float(r.top) / pixelsPerPx, float(r.right) / pixelsPerPx,
                                                       float(r.bottom) / pixelsPerPx);
                    // (The clip is in whole device pixels: the edge of the part is not soft.)
                    context_->PushAxisAlignedClip(px, D2D1_ANTIALIAS_MODE_ALIASED);
                    displayItemsIn(list, DamageRect{px.left, px.top, px.right - px.left, px.bottom - px.top}, items_);
                    options.clip = D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom));
                    drawDisplayItems(context_.Get(), list, items_, options);
                    context_->PopAxisAlignedClip();
                }
                ++partFrames_;
            }
            context_->SetTransform(D2D1::Matrix3x2F::Identity());
            HRESULT hr = context_->EndDraw();
            context_->SetTarget(nullptr);
            if (hr == D2DERR_RECREATE_TARGET) {
                lost();
                return;
            }
            front_ = to;
            if (checkDamage_ && !all)
                check(list);
        }
        // The swap chain shows the picture; the rectangles that changed tell the compositor what to look at.
        backBuffer_->CopyFromBitmap(nullptr, pictures_[front_].Get(), nullptr);
        if (!present(all || moved ? std::vector<RECT>() : rects))
            return;
        drawMs_ += milliseconds() - start;
        if (logDamage_ && (all || moved || !rects.empty()) && (fullFrames_ + partFrames_) % 100 == 0) {
            std::fprintf(stderr, "webkit view: %llu frames drawn in full, %llu in part, %llu wrong; %.2f ms a frame (full drawing %.2f ms)\n",
                         fullFrames_, partFrames_, badFrames_, drawMs_ / 100, fullDrawMs_);
            drawMs_ = 0;
        }
    }

private:
    /// The frame of a page that another process draws: the parts of its picture that changed go to the GPU.
    void frameOfPage(bool now)
    {
        std::vector<platform::PixelRect> changed;
        const bool all = !page->frameDamage(changed) || front_ < 0;
        if (!all && changed.empty() && !now)
            return;
        ID2D1Bitmap1* picture = pictures_[0].Get();
        std::vector<RECT> rects;
        page->frame([&](const std::uint8_t* pixels, std::size_t stride, std::size_t width, std::size_t height) {
            const int w = int(std::min<std::size_t>(width, width_)), h = int(std::min<std::size_t>(height, height_));
            if (all) {
                if (front_ < 0 && (UINT(w) < width_ || UINT(h) < height_))
                    clearPicture();
                changed.assign(1, platform::PixelRect{0, 0, w, h});
            }
            for (const platform::PixelRect& r : changed) {
                const int left = std::max(0, r.x), top = std::max(0, r.y), right = std::min(w, r.x + r.w), bottom = std::min(h, r.y + r.h);
                if (left >= right || top >= bottom)
                    continue;
                const D2D1_RECT_U to = D2D1::RectU(UINT32(left), UINT32(top), UINT32(right), UINT32(bottom));
                picture->CopyFromMemory(&to, pixels + std::size_t(top) * stride + std::size_t(left) * 4, UINT32(stride));
                rects.push_back(RECT{left, top, right, bottom});
            }
            front_ = 0;
        });
        if (front_ < 0) {
            clearPicture();  // (no frame yet)
            front_ = 0;
        }
        backBuffer_->CopyFromBitmap(nullptr, picture, nullptr);
        present(all ? std::vector<RECT>() : rects);
    }

    void clearPicture()
    {
        context_->SetTarget(pictures_[0].Get());
        context_->BeginDraw();
        context_->Clear(D2D1::ColorF(1, 1, 1));
        context_->EndDraw();
        context_->SetTarget(nullptr);
    }

    /// Shows the back buffer; `rects`: what changed (none: all of it). False when the GPU was lost.
    bool present(std::vector<RECT> rects)
    {
        DXGI_PRESENT_PARAMETERS parameters{};
        if (!rects.empty()) {
            parameters.DirtyRectsCount = UINT(rects.size());
            parameters.pDirtyRects = rects.data();
        }
        const HRESULT presented = swapChain_->Present1(1, 0, &parameters);
        signaled_ = false;
        accessibility->changed();
        if (presented != DXGI_ERROR_DEVICE_REMOVED && presented != DXGI_ERROR_DEVICE_RESET)
            return true;
        lost();
        return false;
    }

    void lost()
    {
        graphics().recover();
        dropSwapChain();
        scheduleFrame();
    }

    /// (A self-check, WEBKIT_DAMAGE_CHECK=1.) The picture that was drawn in part must be the picture of the whole list.
    void check(const DisplayList& list)
    {
        const D2D1_SIZE_U size = pictures_[front_]->GetPixelSize();
        const D2D1_BITMAP_PROPERTIES1 properties{{DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE}, 96, 96, D2D1_BITMAP_OPTIONS_TARGET, nullptr};
        ComPtr<ID2D1Bitmap1> full;
        if (FAILED(context_->CreateBitmap(size, nullptr, 0, properties, full.GetAddressOf())))
            return;
        context_->SetTarget(full.Get());
        context_->BeginDraw();
        context_->SetTransform(D2D1::Matrix3x2F::Scale(pixelsPerPx_, pixelsPerPx_));
        DrawOptions options;
        options.clearType = true;
        drawDisplayList(context_.Get(), list, options);
        context_->SetTransform(D2D1::Matrix3x2F::Identity());
        context_->EndDraw();
        context_->SetTarget(nullptr);
        std::vector<std::uint8_t> a(std::size_t(size.width) * size.height * 4), b(a.size());
        if (!readPixels(context_.Get(), pictures_[front_].Get(), 0, 0, size.width, size.height, a.data()) ||
            !readPixels(context_.Get(), full.Get(), 0, 0, size.width, size.height, b.data()))
            return;
        long wrong = 0, x0 = long(size.width), y0 = long(size.height), x1 = -1, y1 = -1;
        for (std::size_t y = 0; y < size.height; ++y)
            for (std::size_t x = 0; x < size.width; ++x) {
                const std::uint8_t* p = &a[(y * size.width + x) * 4];
                const std::uint8_t* q = &b[(y * size.width + x) * 4];
                // (A few pixels differ by one or two steps: a box at another scroll offset has other rounding.)
                if (std::abs(p[0] - q[0]) > 2 || std::abs(p[1] - q[1]) > 2 || std::abs(p[2] - q[2]) > 2) {
                    ++wrong;
                    x0 = std::min(x0, long(x)), y0 = std::min(y0, long(y)), x1 = std::max(x1, long(x)), y1 = std::max(y1, long(y));
                }
            }
        if (wrong) {
            ++badFrames_;
            std::fprintf(stderr, "webkit view: a frame drawn in part has %ld wrong pixels, in %g,%g..%g,%g px\n", wrong, x0 / pixelsPerPx_,
                         y0 / pixelsPerPx_, x1 / pixelsPerPx_, y1 / pixelsPerPx_);
        }
    }

    void mouse(UINT message, WPARAM w, LPARAM l)
    {
        if (!page || platform::win::runLoopBusy())
            return;
        const float s = scale();
        const float x = float(GET_X_LPARAM(l)) / s, y = float(GET_Y_LPARAM(l)) / s;
        switch (message) {
        case WM_MOUSEMOVE:
            if (!tracking_) {
                TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&track);
                tracking_ = true;
            }
            page->mouseMove(x, y, modifiers());
            return;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            const MouseButton button = message == WM_LBUTTONDOWN ? MouseButton::Left : message == WM_RBUTTONDOWN ? MouseButton::Right : MouseButton::Middle;
            // The count of the clicks: the same button, near and soon after the last one.
            const LONG time = GetMessageTime();
            const int cx = GetSystemMetrics(SM_CXDOUBLECLK) / 2, cy = GetSystemMetrics(SM_CYDOUBLECLK) / 2;
            if (button == lastButton_ && DWORD(time - lastClickTime_) <= GetDoubleClickTime() && std::abs(GET_X_LPARAM(l) - lastClickX_) <= cx &&
                std::abs(GET_Y_LPARAM(l) - lastClickY_) <= cy)
                ++clicks_;
            else
                clicks_ = 1;
            lastButton_ = button;
            lastClickTime_ = time;
            lastClickX_ = GET_X_LPARAM(l), lastClickY_ = GET_Y_LPARAM(l);
            if (GetFocus() != hwnd)
                SetFocus(hwnd);
            SetCapture(hwnd);
            page->mouseDown(x, y, button, clicks_, modifiers());
            return;
        }
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_MBUTTONUP: {
            const MouseButton button = message == WM_LBUTTONUP ? MouseButton::Left : message == WM_RBUTTONUP ? MouseButton::Right : MouseButton::Middle;
            if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)))
                ReleaseCapture();
            page->mouseUp(x, y, button, button == lastButton_ ? clicks_ : 1, modifiers());
            return;
        }
        }
    }

    void wheel(UINT message, WPARAM w, LPARAM l)
    {
        if (!page || platform::win::runLoopBusy())
            return;
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(hwnd, &p);
        const float s = scale();
        const float notches = float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA;
        UINT lines = 3;
        SystemParametersInfoW(message == WM_MOUSEWHEEL ? SPI_GETWHEELSCROLLLINES : SPI_GETWHEELSCROLLCHARS, 0, &lines, 0);
        // As Chrome: 100 px for each notch at 3 lines; a page for each notch when the system says so.
        RECT client;
        GetClientRect(hwnd, &client);
        float px = lines == WHEEL_PAGESCROLL ? float(client.bottom) / s * 0.875f : float(lines) * 100.f / 3.f;
        float dx = 0, dy = 0;
        if (message == WM_MOUSEWHEEL)
            dy = -notches * px;
        else
            dx = notches * px;
        const int mods = modifiers();
        if ((mods & ModifierShift) && dx == 0)
            std::swap(dx, dy);
        // The view moves its old picture only for a scroll of whole device pixels: the rest of a small step (a touchpad)
        // waits for the next one.
        const auto whole = [s](float delta, float& rest) {
            const float device = delta * s + rest;
            const float pixels = std::round(device);
            rest = device - pixels;
            return pixels / s;
        };
        dx = whole(dx, restX_);
        dy = whole(dy, restY_);
        page->scrollWheel(float(p.x) / s, float(p.y) / s, dx, dy, mods);
    }

    /// WM_KEYDOWN and WM_SYSKEYDOWN: true when the view took the key.
    bool keyDown(UINT message, WPARAM w, LPARAM l)
    {
        if (!page || platform::win::runLoopBusy() || w == VK_PROCESSKEY)
            return false;
        if (w == VK_SHIFT || w == VK_CONTROL || w == VK_MENU || w == VK_LWIN || w == VK_RWIN || w == VK_CAPITAL)
            return false;
        // The text of the key: its WM_CHAR messages, which TranslateMessage put in the queue after this message.
        std::wstring typed;
        MSG next;
        const UINT charMessage = message == WM_SYSKEYDOWN ? WM_SYSCHAR : WM_CHAR;
        while (PeekMessageW(&next, hwnd, charMessage, charMessage, PM_NOREMOVE) && ((next.lParam >> 16) & 0xFF) == ((l >> 16) & 0xFF)) {
            PeekMessageW(&next, hwnd, charMessage, charMessage, PM_REMOVE);
            typed.push_back(wchar_t(next.wParam));
        }
        KeyEventInfo info = keyInfo(w, l, true, typed);
        if (view) {
            if (view->keyDown(info))
                return true;
        } else {
            page->keyDown(info);  // (the page of another process: the commands of the keys run there)
            return message == WM_KEYDOWN;
        }
        // What the page did not take: the commands of the keys.
        const bool control = (info.modifiers & ModifierControl) && !(info.modifiers & (ModifierAlt | ModifierMeta));
        if (control && (info.key == "c" || info.key == "C"))
            page->copy();
        else if (control && (info.key == "x" || info.key == "X"))
            page->cut();
        else if (control && (info.key == "v" || info.key == "V"))
            page->paste();
        else if (control && (info.key == "a" || info.key == "A"))
            page->selectAll();
        else
            return message == WM_KEYDOWN;
        return true;
    }

    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    ComPtr<DropTarget> dropTarget_;
    HWND tooltip_ = nullptr;
    bool frameScheduled_ = false, waiting_ = false, signaled_ = false, tracking_ = false;
    wchar_t highSurrogate_ = 0;
    float restX_ = 0, restY_ = 0;  ///< the parts of wheel steps that were less than a device pixel
    HANDLE wait_ = nullptr;
    std::uint64_t chain_ = 0;  ///< + 1 for each swap chain (a wait of an old one does nothing)
    ComPtr<IDXGISwapChain2> swapChain_;
    HANDLE waitable_ = nullptr;
    ComPtr<ID2D1DeviceContext> context_;
    ComPtr<ID2D1Bitmap1> backBuffer_;
    ComPtr<ID2D1Bitmap1> pictures_[2];
    int front_ = -1;  ///< the picture of the last frame (-1: none)
    UINT width_ = 0, height_ = 0;
    float pixelsPerPx_ = 0;
    std::uint64_t generation_ = 0;
    std::vector<DisplayItem> items_;
    MouseButton lastButton_ = MouseButton::Left;
    LONG lastClickTime_ = 0;
    int lastClickX_ = 0, lastClickY_ = 0, clicks_ = 0;
    bool checkDamage_ = std::getenv("WEBKIT_DAMAGE_CHECK") != nullptr, logDamage_ = std::getenv("WEBKIT_DAMAGE_LOG") != nullptr;
    std::uint64_t fullFrames_ = 0, partFrames_ = 0, badFrames_ = 0;
    double drawMs_ = 0, fullDrawMs_ = 0;

public:
    void created()
    {
        // (It fails in an application that did not call OleInitialize: its views take no files.)
        dropTarget_.Attach(new DropTarget(this));
        RegisterDragDrop(hwnd, dropTarget_.Get());
        tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT, CW_USEDEFAULT,
                                   CW_USEDEFAULT, CW_USEDEFAULT, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (tooltip_) {
            TOOLINFOW info{};
            info.cbSize = sizeof info;
            info.uFlags = TTF_SUBCLASS;
            info.hwnd = hwnd;
            info.uId = 1;
            info.lpszText = const_cast<wchar_t*>(L"");
            GetClientRect(hwnd, &info.rect);
            SendMessageW(tooltip_, TTM_ADDTOOLW, 0, LPARAM(&info));
            SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, 600);
            SendMessageW(tooltip_, TTM_ACTIVATE, FALSE, 0);
        }
        accessibility = std::make_unique<WindowAccessibility>(
            hwnd, true,
            WindowAccessibility::Source{[this] { return page ? page->accessibilityTree() : AccessibilityNode{}; },
                                        [this](std::uint64_t id) { return page && page->accessibilityPress(id); },
                                        [this](std::uint64_t id) { return page && page->accessibilityFocus(id); }});
        themeChanged();
        sizeChanged();
    }

    void destroyed()
    {
        if (dropTarget_)
            dropTarget_->window = nullptr;
        accessibility.reset();
        *alive_ = false;
        dropSwapChain();
        detach();
    }
};

/// The paths of the files in `data` (not of the folders).
std::vector<std::string> pathsOf(IDataObject* data, std::vector<std::string>* types)
{
    std::vector<std::string> paths;
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (!data || FAILED(data->GetData(&format, &medium)))
        return paths;
    const HDROP drop = HDROP(medium.hGlobal);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
        path.resize(DragQueryFileW(drop, i, path.data(), UINT(path.size())));
        WebFile file;
        if (!describeFile(narrow(path), file))
            continue;
        paths.push_back(narrow(path));
        if (types)
            types->push_back(file.type);
    }
    ReleaseStgMedium(&medium);
    return paths;
}

HRESULT DropTarget::DragEnter(IDataObject* data, DWORD keys, POINTL at, DWORD* effect)
{
    types_.clear();
    pathsOf(data, &types_);
    return DragOver(keys, at, effect);
}

HRESULT DropTarget::DragOver(DWORD, POINTL at, DWORD* effect)
{
    bool taken = false;
    if (window && window->page && !types_.empty() && !platform::win::runLoopBusy()) {
        POINT p{at.x, at.y};
        ScreenToClient(window->hwnd, &p);
        const float s = window->scale();
        taken = window->page->dragMove(float(p.x) / s, float(p.y) / s, modifiers(), types_);
    }
    *effect = !taken ? DWORD(DROPEFFECT_NONE) : *effect & DROPEFFECT_COPY ? DWORD(DROPEFFECT_COPY) : *effect & DROPEFFECT_LINK;
    return S_OK;
}

HRESULT DropTarget::DragLeave()
{
    if (window && window->page && !types_.empty() && !platform::win::runLoopBusy())
        window->page->dragExit();
    types_.clear();
    return S_OK;
}

HRESULT DropTarget::Drop(IDataObject* data, DWORD, POINTL at, DWORD* effect)
{
    const std::vector<std::string> paths = pathsOf(data, nullptr);
    types_.clear();
    if (!window || !window->page || paths.empty() || platform::win::runLoopBusy()) {
        *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    // (Copy: the program that has the files must not delete them, as after a move.)
    *effect &= DROPEFFECT_COPY;
    POINT p{at.x, at.y};
    ScreenToClient(window->hwnd, &p);
    const float s = window->scale();
    window->page->dropFiles(float(p.x) / s, float(p.y) / s, modifiers(), paths);
    return S_OK;
}

LRESULT ViewWindow::handle(UINT message, WPARAM w, LPARAM l)
{
    switch (message) {
    case WM_DESTROY:
        RevokeDragDrop(hwnd);
        break;
    case WM_SIZE:
        sizeChanged();
        return 0;
    case WM_SHOWWINDOW:
        scheduleFrame();  // (hidden: the frame drops the pictures)
        break;
    case WM_DPICHANGED_AFTERPARENT:
        sizeChanged();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_GETOBJECT:
        if (std::intptr_t result = 0; accessibility && accessibility->answer(w, l, result))
            return result;
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        BeginPaint(hwnd, &paint);
        EndPaint(hwnd, &paint);
        // (Inside a task, as in the dialog of alert(): the frame comes after it.)
        if (platform::win::runLoopBusy())
            scheduleFrame();
        else
            frame(true);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (l && std::wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet") == 0)
            themeChanged();
        break;
    case WM_SETFOCUS:
        if (page)
            page->setFocused(true);
        return 0;
    case WM_KILLFOCUS:
        if (page)
            page->setFocused(false);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS | DLGC_WANTTAB;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            SetCursor(cursorHidden ? nullptr : cursor);
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
        if (cursorHidden) {
            cursorHidden = false;
            SetCursor(cursor);
        }
        mouse(message, w, l);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
        mouse(message, w, l);
        return 0;
    case WM_RBUTTONUP:
        mouse(message, w, l);
        break;  // (DefWindowProc sends WM_CONTEXTMENU, which goes to the parent: the application's menu)
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (page && !platform::win::runLoopBusy())
            page->mouseExit();
        return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        wheel(message, w, l);
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (keyDown(message, w, l))
            return 0;
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (page && !platform::win::runLoopBusy() && w != VK_PROCESSKEY)
            page->keyUp(keyInfo(w, l, false, std::wstring()));
        break;
    case WM_CHAR:
    case WM_SYSCHAR:
        // (The characters of a key go with its WM_KEYDOWN; these are from elsewhere: a paste of the system, an input
        // method without a composition.)
        if (message == WM_CHAR && page && !platform::win::runLoopBusy() && w >= 0x20 && w != 0x7F) {
            if (IS_HIGH_SURROGATE(wchar_t(w))) {
                highSurrogate_ = wchar_t(w);
                return 0;
            }
            std::wstring text;
            if (highSurrogate_ && IS_LOW_SURROGATE(wchar_t(w)))
                text.push_back(highSurrogate_);
            highSurrogate_ = 0;
            text.push_back(wchar_t(w));
            page->insertText(narrow(text));
            return 0;
        }
        if (message == WM_CHAR)
            return 0;
        break;
    case WM_IME_COMPOSITION:
        if ((l & GCS_RESULTSTR) && page) {
            if (HIMC imc = ImmGetContext(hwnd)) {
                const LONG bytes = ImmGetCompositionStringW(imc, GCS_RESULTSTR, nullptr, 0);
                std::wstring text(std::size_t(std::max(0L, bytes)) / sizeof(wchar_t), L'\0');
                if (bytes > 0)
                    ImmGetCompositionStringW(imc, GCS_RESULTSTR, text.data(), DWORD(bytes));
                ImmReleaseContext(hwnd, imc);
                if (!text.empty())
                    page->insertText(narrow(text));
            }
            if (!(l & (GCS_COMPSTR | GCS_CURSORPOS)))
                return 0;
        }
        break;
    }
    return DefWindowProcW(hwnd, message, w, l);
}

LRESULT CALLBACK viewProc(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    ViewWindow* self = ViewWindow::of(hwnd);
    if (message == WM_NCCREATE) {
        self = static_cast<ViewWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        self->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(self));
    }
    if (!self)
        return DefWindowProcW(hwnd, message, w, l);
    if (message == WM_NCDESTROY) {
        self->destroyed();
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete self;
        return DefWindowProcW(hwnd, message, w, l);
    }
    return self->handle(message, w, l);
}

/// The parent of views that are not in a window yet: a window that does not show.
HWND parkingWindow()
{
    static HWND parking = [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WebKitParking";
        RegisterClassExW(&wc);
        return CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    }();
    return parking;
}

/// The window of `view`, or (null) of a page that another process draws.
HWND createView(WebView* view, ViewPage* page, float width, float height)
{
    static const bool registered = [] {
        INITCOMMONCONTROLSEX controls{sizeof controls, ICC_WIN95_CLASSES};
        InitCommonControlsEx(&controls);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.style = 0;  // (no CS_DBLCLKS: the view counts the clicks itself, a third one too)
        wc.lpfnWndProc = viewProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = nullptr;
        wc.lpszClassName = L"WebKitView";
        return RegisterClassExW(&wc) != 0;
    }();
    (void)registered;
    auto* self = new ViewWindow();
    self->page = page;
    self->host.window = self;
    if (view) {
        self->view = view;
        self->own = std::make_unique<WebViewPage>(*view);
        self->page = self->own.get();
        self->host.next = view->host;
        view->host = &self->host;
    }
    const int w = std::max(1, int(std::lround(width))), h = std::max(1, int(std::lround(height)));
    HWND hwnd = CreateWindowExW(0, L"WebKitView", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, w, h, parkingWindow(), nullptr,
                                GetModuleHandleW(nullptr), self);
    if (!hwnd) {
        self->detach();
        delete self;
        return nullptr;
    }
    self->created();
    return hwnd;
}

void ViewHost::setNeedsDisplay(WebView& v)
{
    if (window)
        window->scheduleFrame();
    if (next)
        next->setNeedsDisplay(v);
}

void showCursor(ViewWindow* window, CursorType type)
{
    LPCTSTR id = IDC_ARROW;
    switch (type) {
    case CursorType::Pointer: id = IDC_HAND; break;
    case CursorType::IBeam: id = IDC_IBEAM; break;
    case CursorType::Move: id = IDC_SIZEALL; break;
    case CursorType::NotAllowed: id = IDC_NO; break;
    case CursorType::Wait: id = IDC_WAIT; break;
    case CursorType::Crosshair: id = IDC_CROSS; break;
    case CursorType::Help: id = IDC_HELP; break;
    case CursorType::Grab: id = IDC_HAND; break;
    case CursorType::Grabbing: id = IDC_SIZEALL; break;
    case CursorType::ResizeEW: id = IDC_SIZEWE; break;
    case CursorType::ResizeNS: id = IDC_SIZENS; break;
    default: break;
    }
    window->cursor = LoadCursor(nullptr, id);
    window->cursorHidden = type == CursorType::None;
    // (The pointer is over the view: it changes now.)
    POINT p;
    RECT r;
    if (GetCursorPos(&p) && WindowFromPoint(p) == window->hwnd && GetClientRect(window->hwnd, &r))
        SetCursor(window->cursorHidden ? nullptr : window->cursor);
}

void ViewHost::setCursor(WebView& v, CursorType type)
{
    if (window)
        showCursor(window, type);
    if (next)
        next->setCursor(v, type);
}

void ViewHost::setToolTip(WebView& v, const std::string& text)
{
    if (window)
        window->setToolTip(text);
    if (next)
        next->setToolTip(v, text);
}

void ViewHost::writeClipboard(const std::string& text)
{
    if (!OpenClipboard(window ? window->hwnd : nullptr))
        return;
    EmptyClipboard();
    // (Line ends of Windows.)
    std::wstring wide;
    for (wchar_t c : widen(text)) {
        if (c == L'\n' && (wide.empty() || wide.back() != L'\r'))
            wide.push_back(L'\r');
        wide.push_back(c);
    }
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t))) {
        if (void* p = GlobalLock(memory)) {
            std::memcpy(p, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(memory);
            if (!SetClipboardData(CF_UNICODETEXT, memory))
                GlobalFree(memory);
        } else {
            GlobalFree(memory);
        }
    }
    CloseClipboard();
}

std::string ViewHost::readClipboard()
{
    std::string out;
    if (!OpenClipboard(window ? window->hwnd : nullptr))
        return out;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT))
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(data))) {
            std::wstring wide;
            for (; *p; ++p)
                if (*p != L'\r')
                    wide.push_back(*p);
            out = narrow(wide);
            GlobalUnlock(data);
        }
    CloseClipboard();
    return out;
}

/// `bitmap` as a PNG file; empty when it cannot be made.
std::string pngOf(HBITMAP bitmap)
{
    IWICImagingFactory* wic = graphics().wic.Get();
    ComPtr<IWICBitmap> source;
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapIgnoreAlpha, &source)) ||
        FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(&frame, nullptr)) ||
        FAILED(frame->Initialize(nullptr)) || FAILED(frame->WriteSource(source.Get(), nullptr)) || FAILED(frame->Commit()) ||
        FAILED(encoder->Commit()))
        return {};
    HGLOBAL memory = nullptr;
    STATSTG stat{};
    if (FAILED(GetHGlobalFromStream(stream.Get(), &memory)) || FAILED(stream->Stat(&stat, STATFLAG_NONAME)))
        return {};
    std::string out;
    if (const auto* p = static_cast<const char*>(GlobalLock(memory))) {
        out.assign(p, std::size_t(stat.cbSize.QuadPart));
        GlobalUnlock(memory);
    }
    return out;
}

std::vector<WebFile> ViewHost::readClipboardFiles()
{
    std::vector<WebFile> files;
    if (!OpenClipboard(window ? window->hwnd : nullptr))
        return files;
    if (const HANDLE data = GetClipboardData(CF_HDROP)) {
        const HDROP drop = HDROP(data);
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
            path.resize(DragQueryFileW(drop, i, path.data(), UINT(path.size())));
            if (WebFile file; readFile(narrow(path), file))
                files.push_back(std::move(file));
        }
    } else if (const auto bitmap = HBITMAP(GetClipboardData(CF_BITMAP))) {
        // (a screenshot, or an image that a program copied)
        if (std::string png = pngOf(bitmap); !png.empty()) {
            WebFile file;
            file.name = "image.png";
            file.type = "image/png";
            file.lastModified =
                double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
            file.data = std::make_shared<const std::string>(std::move(png));
            files.push_back(std::move(file));
        }
    }
    CloseClipboard();
    return files;
}

}  // namespace

namespace webkit {

void* WebView::nativeView()
{
    if (!nativeView_)
        nativeView_ = createView(this, nullptr, width(), height());
    return nativeView_;
}

void* makeNativeView(ViewPage& page, float width, float height) { return createView(nullptr, &page, width, height); }

void releaseNativeView(void* view)
{
    if (!view)
        return;
    HWND hwnd = static_cast<HWND>(view);
    if (ViewWindow* self = ViewWindow::of(hwnd))
        self->detach();
    DestroyWindow(hwnd);
}

void viewNeedsDisplay(void* view)
{
    if (ViewWindow* self = ViewWindow::of(static_cast<HWND>(view)))
        self->scheduleFrame();
}

void viewAccessibilityChanged(void* view)
{
    if (ViewWindow* self = ViewWindow::of(static_cast<HWND>(view)); self && self->accessibility)
        self->accessibility->changed();
}

void setViewCursor(void* view, CursorType cursor)
{
    if (ViewWindow* self = ViewWindow::of(static_cast<HWND>(view)))
        showCursor(self, cursor);
}

void setViewToolTip(void* view, const std::string& text)
{
    if (ViewWindow* self = ViewWindow::of(static_cast<HWND>(view)))
        self->setToolTip(text);
}

void WebView::releaseNativeView()
{
    webkit::releaseNativeView(std::exchange(nativeView_, nullptr));
}

}  // namespace webkit
