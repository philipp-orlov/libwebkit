// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WindowAccessibility: the content of a window for screen readers (Narrator, NVDA) with UI Automation. The window has a
// tree of one level: the items of the page, or the buttons that an application draws itself.

#include "platform/windows/win.hpp"
#include "webkit/webkit.hpp"

#include <uiautomation.h>

#include <algorithm>
#include <atomic>
#include <cstring>

namespace webkit {

namespace {

using Microsoft::WRL::ComPtr;
using Role = AccessibilityNode::Role;

bool sameNode(const AccessibilityNode& a, const AccessibilityNode& b)
{
    return a.role == b.role && a.id == b.id && a.name == b.name && a.value == b.value && a.level == b.level && a.focused == b.focused &&
           a.checked == b.checked && a.disabled == b.disabled && a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

void setText(VARIANT* out, const std::string& text)
{
    out->vt = VT_BSTR;
    out->bstrVal = SysAllocString(platform::win::widen(text).c_str());
}
void setNumber(VARIANT* out, long value)
{
    out->vt = VT_I4;
    out->lVal = value;
}
void setFlag(VARIANT* out, bool value)
{
    out->vt = VT_BOOL;
    out->boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
}

class Item;

/// The window. UI Automation can keep it after the window closed: hwnd is null then, and it has no items.
class Root final : public IRawElementProviderSimple, public IRawElementProviderFragment, public IRawElementProviderFragmentRoot
{
public:
    Root(HWND window, bool page, WindowAccessibility::Source source) : hwnd(window), page_(page), source_(std::move(source)) {}

    HWND hwnd;
    AccessibilityNode tree;  ///< the last tree
    WindowAccessibility::Source source_;

    float scale() const { return float(GetDpiForWindow(hwnd)) / 96; }
    void close()
    {
        UiaReturnRawElementProvider(hwnd, 0, 0, nullptr);
        hwnd = nullptr;
        tree = {};
        source_ = {};
    }
    /// Reads the tree when the last one is older than 0.3 s (the page changes under it).
    void update()
    {
        if (hwnd && (!time_ || GetTickCount64() - time_ >= 300))
            read();
    }
    /// Reads the tree; true when it changed.
    bool read()
    {
        // (In a dialog that a script opened, the page is at work: the last tree stays.)
        if (!hwnd || !source_.tree || platform::win::runLoopBusy())
            return false;
        time_ = GetTickCount64();
        AccessibilityNode now = source_.tree();
        const bool same = now.name == tree.name && now.children.size() == tree.children.size() &&
                          std::equal(now.children.begin(), now.children.end(), tree.children.begin(), sameNode);
        if (!same)
            tree = std::move(now);
        return !same;
    }
    /// The place of an item in the tree; the size of the tree: it is gone.
    std::size_t find(std::uint64_t id, std::size_t index)
    {
        const std::vector<AccessibilityNode>& all = tree.children;
        if (!id)
            return index < all.size() && !all[index].id ? index : all.size();
        if (index < all.size() && all[index].id == id)
            return index;
        return std::size_t(std::find_if(all.begin(), all.end(), [&](const AccessibilityNode& n) { return n.id == id; }) - all.begin());
    }
    ComPtr<Item> item(std::size_t index);
    ComPtr<Item> focused();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple))
            *out = static_cast<IRawElementProviderSimple*>(this);
        else if (id == __uuidof(IRawElementProviderFragment))
            *out = static_cast<IRawElementProviderFragment*>(this);
        else if (id == __uuidof(IRawElementProviderFragmentRoot))
            *out = static_cast<IRawElementProviderFragmentRoot*>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --references_;
        if (!left)
            delete this;
        return left;
    }

    // IRawElementProviderSimple
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* out) override
    {
        // (The calls come on the thread of the window.)
        *out = ProviderOptions(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown** out) override
    {
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* out) override
    {
        out->vt = VT_EMPTY;
        if (!page_)
            return S_OK;  // (an application window: what Windows says of it)
        update();
        if (id == UIA_ControlTypePropertyId)
            setNumber(out, UIA_DocumentControlTypeId);
        else if (id == UIA_NamePropertyId)
            setText(out, tree.name);
        else if (id == UIA_IsKeyboardFocusablePropertyId)
            setFlag(out, true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** out) override
    {
        *out = nullptr;
        return hwnd ? UiaHostProviderFromHwnd(hwnd, out) : UIA_E_ELEMENTNOTAVAILABLE;
    }

    // IRawElementProviderFragment
    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection direction, IRawElementProviderFragment** out) override;
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** out) override
    {
        *out = nullptr;  // (the window has one)
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* out) override
    {
        *out = {};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** out) override
    {
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFocus() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** out) override
    {
        *out = this;
        AddRef();
        return S_OK;
    }

    // IRawElementProviderFragmentRoot
    HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** out) override;
    HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** out) override;

private:
    ~Root() = default;
    std::atomic<ULONG> references_{1};
    bool page_;
    ULONGLONG time_ = 0;
};

/// An item of the tree.
class Item final : public IRawElementProviderSimple,
                   public IRawElementProviderFragment,
                   public IInvokeProvider,
                   public IToggleProvider,
                   public ISelectionItemProvider,
                   public IValueProvider
{
public:
    Item(Root* root, std::uint64_t id, std::size_t index) : root_(root), id_(id), index_(index) {}

    /// The item in the tree of now, or null.
    const AccessibilityNode* node()
    {
        root_->update();
        const std::size_t at = root_->find(id_, index_);
        if (at >= root_->tree.children.size())
            return nullptr;
        index_ = at;
        return &root_->tree.children[at];
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple))
            *out = static_cast<IRawElementProviderSimple*>(this);
        else if (id == __uuidof(IRawElementProviderFragment))
            *out = static_cast<IRawElementProviderFragment*>(this);
        else if (id == __uuidof(IInvokeProvider))
            *out = static_cast<IInvokeProvider*>(this);
        else if (id == __uuidof(IToggleProvider))
            *out = static_cast<IToggleProvider*>(this);
        else if (id == __uuidof(ISelectionItemProvider))
            *out = static_cast<ISelectionItemProvider*>(this);
        else if (id == __uuidof(IValueProvider))
            *out = static_cast<IValueProvider*>(this);
        else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --references_;
        if (!left)
            delete this;
        return left;
    }

    // IRawElementProviderSimple
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* out) override { return root_->get_ProviderOptions(out); }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID pattern, IUnknown** out) override
    {
        *out = nullptr;
        const AccessibilityNode* n = node();
        if (!n)
            return UIA_E_ELEMENTNOTAVAILABLE;
        IUnknown* found = nullptr;
        if (pattern == UIA_InvokePatternId && (n->role == Role::Link || n->role == Role::Button || n->role == Role::PopUpButton))
            found = static_cast<IInvokeProvider*>(this);
        else if (pattern == UIA_TogglePatternId && n->role == Role::CheckBox)
            found = static_cast<IToggleProvider*>(this);
        else if (pattern == UIA_SelectionItemPatternId && n->role == Role::RadioButton)
            found = static_cast<ISelectionItemProvider*>(this);
        else if (pattern == UIA_ValuePatternId && (n->role == Role::TextField || n->role == Role::PopUpButton))
            found = static_cast<IValueProvider*>(this);
        if (found) {
            found->AddRef();
            *out = found;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* out) override
    {
        out->vt = VT_EMPTY;
        const AccessibilityNode* n = node();
        if (!n)
            return UIA_E_ELEMENTNOTAVAILABLE;
        switch (id) {
        case UIA_ControlTypePropertyId: setNumber(out, controlType(n->role)); break;
        case UIA_NamePropertyId: setText(out, n->name); break;
        case UIA_HeadingLevelPropertyId:
            if (n->role == Role::Heading)
                setNumber(out, HeadingLevel_None + std::clamp(n->level, 1, 6));
            break;
        case UIA_IsEnabledPropertyId: setFlag(out, !n->disabled); break;
        case UIA_IsKeyboardFocusablePropertyId: setFlag(out, n->id != 0 && !n->disabled && n->role != Role::Heading && n->role != Role::Image); break;
        case UIA_HasKeyboardFocusPropertyId: setFlag(out, n->focused && ::GetFocus() == root_->hwnd); break;
        case UIA_IsControlElementPropertyId:
        case UIA_IsContentElementPropertyId: setFlag(out, true); break;
        case UIA_IsOffscreenPropertyId: {
            RECT client{};
            GetClientRect(root_->hwnd, &client);
            const float s = root_->scale();
            setFlag(out, (n->x + n->w) * s <= 0 || (n->y + n->h) * s <= 0 || n->x * s >= float(client.right) || n->y * s >= float(client.bottom));
            break;
        }
        default: break;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** out) override
    {
        *out = nullptr;
        return S_OK;
    }

    // IRawElementProviderFragment
    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection direction, IRawElementProviderFragment** out) override
    {
        *out = nullptr;
        if (direction == NavigateDirection_Parent) {
            *out = root_.Get();
            root_->AddRef();
            return S_OK;
        }
        if (!node())
            return UIA_E_ELEMENTNOTAVAILABLE;
        ComPtr<Item> next;
        if (direction == NavigateDirection_NextSibling)
            next = root_->item(index_ + 1);
        else if (direction == NavigateDirection_PreviousSibling && index_ > 0)
            next = root_->item(index_ - 1);
        *out = next.Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** out) override
    {
        // (Text has no id of the page: its place in the tree.)
        const std::uint64_t id = id_ ? id_ : index_;
        const int parts[] = {UiaAppendRuntimeId, id_ ? 1 : 0, int(id >> 32), int(id & 0xFFFFFFFF)};
        *out = SafeArrayCreateVector(VT_I4, 0, 4);
        if (!*out)
            return E_OUTOFMEMORY;
        for (LONG i = 0; i < 4; ++i)
            SafeArrayPutElement(*out, &i, const_cast<int*>(&parts[i]));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* out) override
    {
        *out = {};
        const AccessibilityNode* n = node();
        if (!n)
            return UIA_E_ELEMENTNOTAVAILABLE;
        const float s = root_->scale();
        POINT origin{0, 0};
        ClientToScreen(root_->hwnd, &origin);
        *out = {double(origin.x) + n->x * s, double(origin.y) + n->y * s, double(n->w * s), double(n->h * s)};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** out) override
    {
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFocus() override
    {
        const AccessibilityNode* n = node();
        if (!n)
            return UIA_E_ELEMENTNOTAVAILABLE;
        if (n->id && root_->source_.focus && root_->source_.focus(n->id))
            ::SetFocus(root_->hwnd);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** out) override { return root_->get_FragmentRoot(out); }

    // The patterns.
    HRESULT STDMETHODCALLTYPE Invoke() override { return press(); }
    HRESULT STDMETHODCALLTYPE Toggle() override { return press(); }
    HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState* out) override
    {
        const AccessibilityNode* n = node();
        *out = n && n->checked ? ToggleState_On : ToggleState_Off;
        return n ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE Select() override { return press(); }
    HRESULT STDMETHODCALLTYPE AddToSelection() override { return press(); }
    HRESULT STDMETHODCALLTYPE RemoveFromSelection() override { return UIA_E_INVALIDOPERATION; }
    HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* out) override
    {
        const AccessibilityNode* n = node();
        *out = n && n->checked;
        return n ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple** out) override
    {
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR) override { return UIA_E_INVALIDOPERATION; }  // (the user types)
    HRESULT STDMETHODCALLTYPE get_Value(BSTR* out) override
    {
        const AccessibilityNode* n = node();
        *out = n ? SysAllocString(platform::win::widen(n->value).c_str()) : nullptr;
        return n ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* out) override
    {
        const AccessibilityNode* n = node();
        *out = n && n->role == Role::PopUpButton;
        return n ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
    }

private:
    ~Item() = default;

    static long controlType(Role role)
    {
        switch (role) {
        case Role::Link: return UIA_HyperlinkControlTypeId;
        case Role::Button: return UIA_ButtonControlTypeId;
        case Role::TextField: return UIA_EditControlTypeId;
        case Role::CheckBox: return UIA_CheckBoxControlTypeId;
        case Role::RadioButton: return UIA_RadioButtonControlTypeId;
        case Role::PopUpButton: return UIA_ComboBoxControlTypeId;
        case Role::Image: return UIA_ImageControlTypeId;
        default: return UIA_TextControlTypeId;
        }
    }

    HRESULT press()
    {
        const AccessibilityNode* n = node();
        if (!n)
            return UIA_E_ELEMENTNOTAVAILABLE;
        if (n->disabled)
            return UIA_E_ELEMENTNOTENABLED;
        // (The call returns first: the click can open a dialog.)
        platform::defaultPlatform().runLoop().post([root = root_, id = n->id] {
            if (root->hwnd && root->source_.press)
                root->source_.press(id);
        });
        return S_OK;
    }

    std::atomic<ULONG> references_{1};
    ComPtr<Root> root_;
    std::uint64_t id_;
    std::size_t index_;
};

ComPtr<Item> Root::item(std::size_t index)
{
    ComPtr<Item> out;
    if (index < tree.children.size())
        out.Attach(new Item(this, tree.children[index].id, index));
    return out;
}

ComPtr<Item> Root::focused()
{
    for (std::size_t i = 0; i < tree.children.size(); ++i)
        if (tree.children[i].focused)
            return item(i);
    return nullptr;
}

HRESULT Root::Navigate(NavigateDirection direction, IRawElementProviderFragment** out)
{
    *out = nullptr;
    update();
    if (direction == NavigateDirection_FirstChild)
        *out = item(0).Detach();
    else if (direction == NavigateDirection_LastChild && !tree.children.empty())
        *out = item(tree.children.size() - 1).Detach();
    return S_OK;
}

HRESULT Root::ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** out)
{
    *out = nullptr;
    update();
    if (!hwnd)
        return UIA_E_ELEMENTNOTAVAILABLE;
    POINT origin{0, 0};
    ClientToScreen(hwnd, &origin);
    const double s = scale(), px = (x - origin.x) / s, py = (y - origin.y) / s;
    for (std::size_t i = tree.children.size(); i-- > 0;) {
        const AccessibilityNode& n = tree.children[i];
        if (px >= n.x && py >= n.y && px < n.x + n.w && py < n.y + n.h) {
            *out = item(i).Detach();
            return S_OK;
        }
    }
    *out = this;
    AddRef();
    return S_OK;
}

HRESULT Root::GetFocus(IRawElementProviderFragment** out)
{
    update();
    *out = focused().Detach();
    return S_OK;
}

}  // namespace

struct WindowAccessibility::State
{
    HWND hwnd = nullptr;
    bool page = false;
    bool waiting = false;  ///< a check for changes is on its way
    Source source;
    ComPtr<Root> root;  ///< made when a screen reader asks
};

WindowAccessibility::WindowAccessibility(void* hwnd, bool page, Source source) : state_(std::make_shared<State>())
{
    state_->hwnd = static_cast<HWND>(hwnd);
    state_->page = page;
    state_->source = std::move(source);
}

WindowAccessibility::~WindowAccessibility()
{
    if (state_->root) {
        UiaDisconnectProvider(state_->root.Get());
        state_->root->close();
    }
}

bool WindowAccessibility::answer(std::uintptr_t w, std::intptr_t l, std::intptr_t& result)
{
    if (long(l) != UiaRootObjectId)
        return false;
    if (!state_->root)
        state_->root.Attach(new Root(state_->hwnd, state_->page, state_->source));
    result = UiaReturnRawElementProvider(state_->hwnd, WPARAM(w), LPARAM(l), state_->root.Get());
    return true;
}

void WindowAccessibility::changed()
{
    // (Nobody asked: no work.)
    if (!state_->root || state_->waiting || !UiaClientsAreListening())
        return;
    state_->waiting = true;
    platform::defaultPlatform().runLoop().addTimer(300, [weak = std::weak_ptr<State>(state_)] {
        const std::shared_ptr<State> state = weak.lock();
        if (!state)
            return;
        state->waiting = false;
        Root& root = *state->root.Get();
        const ComPtr<Item> before = root.focused();
        const AccessibilityNode* node = before ? before->node() : nullptr;
        const std::uint64_t focus = node ? node->id : 0;
        if (!root.read())
            return;
        UiaRaiseStructureChangedEvent(&root, StructureChangeType_ChildrenInvalidated, nullptr, 0);
        if (const ComPtr<Item> now = root.focused(); now && ::GetFocus() == root.hwnd)
            if (const AccessibilityNode* n = now->node(); n && n->id != focus)
                UiaRaiseAutomationEvent(now.Get(), UIA_AutomationFocusChangedEventId);
    });
}

}  // namespace webkit
