// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Input: mouse, wheel and keys become DOM events; what the page does when a script does not cancel them (links,
// form controls, focus, text fields, scrolling).

#include <algorithm>
#include <cctype>

#include "base/string.hpp"
#include "page/page.hpp"

namespace webkit {

namespace {

constexpr float kLineScroll = 40;

/// The key that makes a click open a new tab, or add to a selection.
#ifdef _WIN32
constexpr int kModifierCommand = ModifierControl;
#else
constexpr int kModifierCommand = ModifierMeta;
#endif

}  // namespace

bool isTextField(const Element& e)
{
    if (e.hasTag(names::textarea))
        return true;
    if (!e.hasTag(names::input))
        return false;
    const std::string type = asciiLower(e.attribute(names::type));
    return type.empty() || type == "text" || type == "password" || type == "email" || type == "url" || type == "tel" ||
           type == "search" || type == "number";
}

std::string fieldValue(const Element& e)
{
    if (const ElementRare* r = e.rareIfExists(); r && r->valueDirty)
        return r->value.str();
    if (e.hasTag(names::textarea))
        return e.textContent();
    return std::string(e.attribute(names::value));
}

bool isDisabled(const Element& e)
{
    if (!e.hasAttribute(names::disabled))
        return false;
    return e.hasTag(names::input) || e.hasTag(names::button) || e.hasTag(names::select) || e.hasTag(names::textarea) ||
           e.hasTag(names::option) || e.hasTag(names::fieldset);
}

namespace {

bool isRange(const Element& e)
{
    return e.hasTag(names::input) && equalsIgnoringCase(e.attribute(names::type), "range") && !isDisabled(e);
}

constexpr float kRangeThumb = 24;  // the width of the thumb that the painter draws

}  // namespace

bool isFocusable(const Element& e)
{
    if (!e.isHtml() || isDisabled(e) || !e.style || e.style->display == Display::None)
        return false;
    if (e.hasAttribute(names::tabindex))
        return true;
    if ((e.hasTag(names::a) || e.hasTag(names::area)) && e.hasAttribute(names::href))
        return true;
    if (e.hasTag(names::input))
        return asciiLower(e.attribute(names::type)) != "hidden";
    if (e.hasTag(names::button) || e.hasTag(names::select) || e.hasTag(names::textarea) || e.hasTag(names::summary) ||
        e.hasTag(names::iframe))
        return true;
    return e.hasAttribute(names::contenteditable) && !equalsIgnoringCase(e.attribute(names::contenteditable), "false");
}

namespace {

int tabIndexOf(const Element& e)
{
    if (!e.hasAttribute(names::tabindex))
        return 0;
    long v = 0;
    return parseHtmlInteger(e.attribute(names::tabindex), v) ? int(v) : 0;
}

/// The next code point boundary after `at` in UTF-8 text (or before it).
std::size_t nextBoundary(std::string_view s, std::size_t at)
{
    if (at >= s.size())
        return s.size();
    ++at;
    while (at < s.size() && (std::uint8_t(s[at]) & 0xC0) == 0x80)
        ++at;
    return at;
}

std::size_t previousBoundary(std::string_view s, std::size_t at)
{
    if (at == 0)
        return 0;
    --at;
    while (at > 0 && (std::uint8_t(s[at]) & 0xC0) == 0x80)
        --at;
    return at;
}

bool isWordByte(char c) { return std::uint8_t(c) >= 0x80 || std::isalnum(std::uint8_t(c)) || c == '_'; }

std::size_t nextWord(std::string_view s, std::size_t at)
{
    while (at < s.size() && !isWordByte(s[at]))
        ++at;
    while (at < s.size() && isWordByte(s[at]))
        ++at;
    return at;
}

std::size_t previousWord(std::string_view s, std::size_t at)
{
    while (at > 0 && !isWordByte(s[at - 1]))
        --at;
    while (at > 0 && isWordByte(s[at - 1]))
        --at;
    return at;
}

std::size_t lineStart(std::string_view s, std::size_t at)
{
    while (at > 0 && s[at - 1] != '\n')
        --at;
    return at;
}

std::size_t lineEnd(std::string_view s, std::size_t at)
{
    while (at < s.size() && s[at] != '\n')
        ++at;
    return at;
}

CursorType cursorFor(Cursor c)
{
    switch (c) {
    case Cursor::Pointer: return CursorType::Pointer;
    case Cursor::Text: return CursorType::IBeam;
    case Cursor::Move: return CursorType::Move;
    case Cursor::NotAllowed: return CursorType::NotAllowed;
    case Cursor::Wait: return CursorType::Wait;
    case Cursor::Crosshair: return CursorType::Crosshair;
    case Cursor::Help: return CursorType::Help;
    case Cursor::Grab: return CursorType::Grab;
    case Cursor::Grabbing: return CursorType::Grabbing;
    case Cursor::ResizeEW: return CursorType::ResizeEW;
    case Cursor::ResizeNS: return CursorType::ResizeNS;
    case Cursor::None: return CursorType::None;
    default: return CursorType::Arrow;
    }
}

Element* linkOf(Element* e)
{
    for (; e; e = e->parentElement())
        if ((e->hasTag(names::a) || e->hasTag(names::area)) && e->hasAttribute(names::href))
            return e;
    return nullptr;
}

Element* commonAncestor(Element* a, Element* b)
{
    for (Element* p = a; p; p = p->parentElement())
        if (p == b || p->contains(b))
            return p;
    return nullptr;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ helpers ---

Page* Page::frameAt(Element* element, float cx, float cy, float& fx, float& fy)
{
    Page* frame = element && !frames_.empty() ? frameOf(*element) : nullptr;
    return frame && framePoint(*frame, cx, cy, fx, fy) ? frame : nullptr;
}

bool Page::framePoint(const Page& frame, float cx, float cy, float& fx, float& fy)
{
    const LayoutBox* box = frame.owner_ ? frame.owner_->box : nullptr;
    Rect r;
    float px = cx + pageScrollX, py = cy + pageScrollY;
    if (!box || !elementRect(*frame.owner_, r) || !localPoint(box, px, py))
        return false;
    fx = px - r.x - box->contentX();
    fy = py - r.y - box->contentY();
    return true;
}

Element* Page::elementAt(float x, float y, HitResult* out)
{
    LayoutBox* root = updateLayout();
    if (!root)
        return nullptr;
    HitResult hit = hitTest(root, x + pageScrollX, y + pageScrollY, platform_);
    Element* e = hit.element;
    if (!e && hit.textNode)
        e = hit.textNode->parentElement();
    if (!e)
        e = doc_->body() ? doc_->body() : doc_->documentElement();
    if (out)
        *out = hit;
    return e;
}

Element* Page::editableField() const
{
    Element* e = focused_.get();
    return e && isTextField(*e) ? e : nullptr;
}

bool Page::editableFocus() const
{
#if WEBKIT_WITH_EDITING
    if (focused_ && const_cast<Page*>(this)->editingHostOf(focused_.get()))
        return true;
#endif
    return editableField() != nullptr;
}

bool Page::dispatchMouse(Element* target, const char* type, float x, float y, int button, int buttons, int detail,
                         int modifiers, Element* related, bool trusted)
{
    if (!target || !bindings_)
        return true;
    const Ref<Event> ev = mouseEvent(*target, type, x, y, button, buttons, detail, modifiers, related, trusted);
    const bool notCanceled = bindings_->dispatch(*target, *ev);
    if (bindings_)
        bindings_->runMicrotasks();
    return notCanceled;
}

Ref<Event> Page::mouseEvent(Element& target, const char* type, float x, float y, int button, int buttons, int detail, int modifiers,
                            Element* related, bool trusted)
{
    const std::string_view t(type);
    const bool pointer = t.rfind("pointer", 0) == 0;
    const bool wheelEvent = t == "wheel";
    const bool drag = t == "drop" || t.rfind("drag", 0) == 0;
    Ref<Event> ev(new Event(doc_->atoms().intern(type), pointer      ? EventInterface::PointerEvent
                                                         : wheelEvent ? EventInterface::WheelEvent
                                                         : drag       ? EventInterface::DragEvent
                                                                      : EventInterface::MouseEvent));
    const bool boundary = t == "mouseenter" || t == "mouseleave" || t == "pointerenter" || t == "pointerleave";
    ev->bubbles = !boundary;
    ev->cancelable = !boundary && t != "pointermove" && t != "dragleave";
    ev->composed = true;
    ev->isTrusted = trusted;
    ev->timeStamp = monotonicMilliseconds();
    ev->clientX = x;
    ev->clientY = y;
    ev->pageX = x + pageScrollX;
    ev->pageY = y + pageScrollY;
    ev->screenX = x;
    ev->screenY = y;
    ev->movementX = lastX_ < 0 ? 0 : x - lastX_;
    ev->movementY = lastY_ < 0 ? 0 : y - lastY_;
    Rect r;
    if (float px = x + pageScrollX, py = y + pageScrollY; elementRect(target, r) && localPoint(target.box, px, py)) {
        ev->offsetX = px - r.x;
        ev->offsetY = py - r.y;
    }
    ev->button = button;
    ev->buttons = buttons;
    ev->detail = detail;
    ev->shiftKey = modifiers & ModifierShift;
    ev->ctrlKey = modifiers & ModifierControl;
    ev->altKey = modifiers & ModifierAlt;
    ev->metaKey = modifiers & ModifierMeta;
    ev->relatedTarget = related;
    return ev;
}

void Page::setHover(Element* element)
{
    if (hover_.get() == element)
        return;
    Ref<Element> old = hover_;
    hover_ = element;
    std::vector<Element*> leaving, entering;
    for (Element* p = old.get(); p; p = p->parentElement())
        if (!element || (p != element && !p->contains(element)))
            leaving.push_back(p);
    for (Element* p = element; p; p = p->parentElement())
        if (!old || (p != old.get() && !p->contains(old.get())))
            entering.push_back(p);
    for (Element* p : leaving)
        p->setState(StateHover, false);
    for (Element* p : entering)
        p->setState(StateHover, true);
    // The controls of a video that plays show while the pointer is over it.
    for (const std::vector<Element*>* list : {&leaving, &entering})
        for (const Element* p : *list)
            if (p->isHtml() && p->hasTag(names::video) && p->hasAttribute(names::controls))
                invalidate();
    const std::uint64_t gen = generation_;
    // The pointer events go before the mouse events of the same change.
    if (old && old->isConnected()) {
        dispatchMouse(old.get(), "pointerout", lastX_, lastY_, -1, 0, 0, 0, element);
        for (Element* p : leaving)
            if (gen == generation_ && p->isConnected())
                dispatchMouse(p, "pointerleave", lastX_, lastY_, -1, 0, 0, 0, element);
        if (gen == generation_ && old->isConnected())
            dispatchMouse(old.get(), "mouseout", lastX_, lastY_, 0, 0, 0, 0, element);
        for (Element* p : leaving)
            if (gen == generation_ && p->isConnected())
                dispatchMouse(p, "mouseleave", lastX_, lastY_, 0, 0, 0, 0, element);
    }
    if (element && gen == generation_) {
        dispatchMouse(element, "pointerover", lastX_, lastY_, -1, 0, 0, 0, old.get());
        for (auto it = entering.rbegin(); it != entering.rend() && gen == generation_; ++it)
            dispatchMouse(*it, "pointerenter", lastX_, lastY_, -1, 0, 0, 0, old.get());
        if (gen == generation_)
            dispatchMouse(element, "mouseover", lastX_, lastY_, 0, 0, 0, 0, old.get());
        for (auto it = entering.rbegin(); it != entering.rend() && gen == generation_; ++it)
            dispatchMouse(*it, "mouseenter", lastX_, lastY_, 0, 0, 0, 0, old.get());
    }
}

void Page::setActive(Element* element, bool on)
{
    for (Element* p = element; p; p = p->parentElement())
        p->setState(StateActive, on);
}

void Page::setFocus(Element* element, bool fromUser, bool preventScroll)
{
    if (focused_.get() == element)
        return;
    const std::uint64_t gen = generation_;
    Ref<Element> old = focused_;
    if (old) {
        if (isTextField(*old) && fieldValue(*old) != focusedValueAtFocus_)
            fireChange(*old);
        if (gen != generation_)
            return;
        if (Page* frame = frameOf(*old))
            frame->setViewFocused(false);
        old->setState(StateFocus, false);
        old->setState(StateFocusVisible, false);
        for (Element* p = old.get(); p; p = p->parentElement())
            p->setState(StateFocusWithin, false);
        focused_.reset();
        Ref<Event> blur(new Event(names::blur, EventInterface::FocusEvent));
        blur->isTrusted = true;
        blur->relatedTarget = element;
        bindings_->dispatch(*old, *blur);
        Ref<Event> out(new Event(names::focusout, EventInterface::FocusEvent));
        out->isTrusted = true;
        out->bubbles = true;
        out->relatedTarget = element;
        bindings_->dispatch(*old, *out);
        bindings_->runMicrotasks();
        if (gen != generation_)
            return;
    }
    if (caretTimer_) {
        platform_.runLoop().cancelTimer(caretTimer_);
        caretTimer_ = 0;
    }
    if (element && element->isConnected()) {
        focused_ = element;
        element->setState(StateFocus, true);
        const bool keyboard = !fromUser || isTextField(*element);
        element->setState(StateFocusVisible, keyboard);
        for (Element* p = element; p; p = p->parentElement())
            p->setState(StateFocusWithin, true);
        if (isTextField(*element)) {
            focusedValueAtFocus_ = fieldValue(*element);
            ElementRare& r = element->rare();
            if (!r.valueDirty) {
                r.value = DomString(focusedValueAtFocus_);
                r.valueDirty = true;
            }
            r.caret = r.selectionStart = r.selectionEnd = std::uint32_t(r.value.view().size());
            caretOn_ = true;
            caretTimer_ = platform_.runLoop().addTimer(530, [this, alive = alive_] {
                if (*alive)
                    caretTick();
            });
        }
#if WEBKIT_WITH_SELECTION
        if (isTextField(*element)) {
            setSelection({}, {});  // (the selection is that of the field now)
        } else if (editingHostOf(element) == element) {
            if (!selectionFocus_.node || !element->contains(selectionFocus_.node.get())) {
                selectionAnchor_ = selectionFocus_ = moveCaret(SelectionPoint{element, 0}, CaretUnit::All, false);
                selectionChanged();
            }
            caretOn_ = true;
            caretTimer_ = platform_.runLoop().addTimer(530, [this, alive = alive_] {
                if (*alive)
                    caretTick();
            });
        }
#endif
        Ref<Event> focus(new Event(names::focus, EventInterface::FocusEvent));
        focus->isTrusted = true;
        focus->relatedTarget = old.get();
        bindings_->dispatch(*element, *focus);
        Ref<Event> in(new Event(names::focusin, EventInterface::FocusEvent));
        in->isTrusted = true;
        in->bubbles = true;
        in->relatedTarget = old.get();
        bindings_->dispatch(*element, *in);
        bindings_->runMicrotasks();
        if (gen != generation_)
            return;
        if (!fromUser && !preventScroll)
            scrollIntoView(*element, true);
    }
    invalidate();
}

void Page::focusElement(Element* element, bool preventScroll)
{
    if (element && !isFocusable(*element)) {
        updateLayout();
        if (!isFocusable(*element))
            return;
    }
    setFocus(element, false, preventScroll);
}

void Page::caretTick()
{
    caretTimer_ = 0;
    if (!editableFocus())
        return;
    caretOn_ = !caretOn_;
    needsPaint_ = true;
    scheduleFrame();
    caretTimer_ = platform_.runLoop().addTimer(530, [this, alive = alive_] {
        if (*alive)
            caretTick();
    });
}

void Page::scrollIntoView(Element& element, bool ifNeeded)
{
    updateLayout();
    // (A scroll of the page does not move a fixed box or what is in it.)
    for (Element* e = &element; e; e = e->parentElement())
        if (e->box && e->box->style && e->box->style->position == Position::Fixed)
            return;
    Rect r;
    if (!elementRect(element, r, true))
        return;
    float y = r.y;
    if (ifNeeded) {
        if (r.y >= pageScrollY && r.y + r.h <= pageScrollY + viewportHeight())
            return;
        y = r.y + r.h > pageScrollY + viewportHeight() && r.h < viewportHeight() ? r.y + r.h - viewportHeight() + 8 : r.y - 8;
    }
    scrollTo(pageScrollX, y);
}

bool Page::scrollBy(Element* from, float dx, float dy)
{
    // The nearest box that scrolls and has room in the direction, else the page.
    for (Element* e = from; e; e = e->parentElement()) {
        LayoutBox* b = e->box;
        if (!b || !b->scrolls() || e == doc_->documentElement() || e == doc_->body())
            continue;
        ElementRare& r = e->rare();
        const float maxX = std::max(0.f, b->scrollWidth - b->portWidth());
        const float maxY = std::max(0.f, b->scrollHeight - b->portHeight());
        const float x = std::clamp(r.scrollLeft + dx, 0.f, maxX);
        const float y = std::clamp(r.scrollTop + dy, 0.f, maxY);
        if (x == r.scrollLeft && y == r.scrollTop)
            continue;
        r.scrollLeft = x;
        r.scrollTop = y;
        fireSimpleEvent(*e, "scroll");
        elementScrolled(*e);
        return true;
    }
    const float oldX = pageScrollX, oldY = pageScrollY;
    scrollTo(pageScrollX + dx, pageScrollY + dy);
    return pageScrollX != oldX || pageScrollY != oldY;
}

void Page::focusNext(bool backwards)
{
    updateLayout();
    std::vector<Element*> order;
    for (Node* n = doc_->firstChild(); n; n = n->traverseNext())
        if (Element* e = toElement(n); e && isFocusable(*e) && tabIndexOf(*e) >= 0 && e->box)
            order.push_back(e);
    // Positive tab indexes first, in their order; then the rest in tree order.
    std::stable_sort(order.begin(), order.end(), [](Element* a, Element* b) {
        const int x = tabIndexOf(*a), y = tabIndexOf(*b);
        return (x > 0 ? x : 1 << 30) < (y > 0 ? y : 1 << 30);
    });
    if (order.empty())
        return;
    auto it = std::find(order.begin(), order.end(), focused_.get());
    std::size_t i;
    if (it == order.end())
        i = backwards ? order.size() - 1 : 0;
    else
        i = backwards ? (it == order.begin() ? order.size() - 1 : std::size_t(it - order.begin()) - 1)
                      : (std::size_t(it - order.begin()) + 1) % order.size();
    Element* next = order[i];
    setFocus(next, false);
    if (focused_.get() == next && isTextField(*next)) {
        ElementRare& r = next->rare();
        r.selectionStart = 0;
        r.selectionEnd = r.caret = std::uint32_t(r.value.view().size());
    }
}

// --------------------------------------------------------------------------------------------- the mouse ---

void Page::mouseMove(float x, float y, int modifiers)
{
    if (!doc_)
        return;
    const float cx = x / zoom, cy = y / zoom;
    float fx, fy;
    if (mouseFrame_) {
        // A drag that began in a frame stays in it.
        if (framePoint(*mouseFrame_, cx, cy, fx, fy))
            mouseFrame_->mouseMove(fx, fy, modifiers);
        return;
    }
    if (thumbPressed_) {
        dragThumb(cx, cy);
        return;
    }
    HitResult hit;
    Element* e = elementAt(cx, cy, &hit);
    Page* frame = frameAt(e, cx, cy, fx, fy);
    if (hoverFrame_ && hoverFrame_ != frame)
        hoverFrame_->mouseExit();
    hoverFrame_ = frame;
    const std::uint64_t gen = generation_;
    // (During a pointer capture the hover stays on the element that has it.)
    setHover(capture_ && capture_->isConnected() ? capture_.get() : e);
    if (gen != generation_)
        return;
    if (frame) {
        if (Page* still = frameOf(*e))
            still->mouseMove(fx, fy, modifiers);
        return;
    }
    const int buttons = pressed_ ? 1 : 0;
    // An element with the pointer capture gets the moves wherever the pointer is.
    Ref<Element> target(capture_ && capture_->isConnected() ? capture_.get() : e);
    dispatchMouse(target.get(), "pointermove", cx, cy, -1, buttons, 0, modifiers);
    if (gen != generation_)
        return;
    dispatchMouse(target.get(), "mousemove", cx, cy, 0, buttons, 0, modifiers);
    if (gen != generation_)
        return;
    lastX_ = cx;
    lastY_ = cy;

    // A drag on a range input moves its thumb.
    if (pressed_ && isRange(*pressed_)) {
        Ref<Element> range = pressed_;
        dragRange(*range, cx, cy);
        if (gen != generation_)
            return;
    }

    // A drag in a text field selects.
    if (Element* field = editableField(); field && pressed_.get() == field && field->box && field->style) {
        ElementRare& r = field->rare();
        const std::string value = r.value.str();
        Rect rect;
        float px = cx + pageScrollX, py = cy + pageScrollY;
        if (elementRect(*field, rect) && localPoint(field->box, px, py))
            if (platform::Font* font = fontFor(*field->style, platform_)) {
                const float local = px - rect.x - field->box->contentX();
                const std::uint32_t at = std::uint32_t(font->offsetForX(value, std::max(0.f, local)));
                const std::uint32_t anchor = r.caret == r.selectionStart ? r.selectionEnd : r.selectionStart;
                r.caret = at;
                r.selectionStart = std::min(anchor, at);
                r.selectionEnd = std::max(anchor, at);
                needsPaint_ = true;
                scheduleFrame();
            }
    }

#if WEBKIT_WITH_SELECTION
    if (pressed_)
        selectionMouseMove(cx, cy);
#endif

    // The cursor and the link under the pointer.
    if (!view_.host)
        return;
    Element* link = linkOf(e);
    CursorType cursor = CursorType::Arrow;
    if (e && e->style) {
        cursor = cursorFor(e->style->cursor);
        if (e->style->cursor == Cursor::Auto) {
            if (link)
                cursor = CursorType::Pointer;
            else if (isTextField(*e) || (hit.textNode && !hit.element))
                cursor = CursorType::IBeam;
        }
    }
    if (int(cursor) != cursor_) {
        cursor_ = int(cursor);
        view_.host->setCursor(view_, cursor);
    }
    const std::string url = link ? doc_->completeUrl(link->attribute(names::href)).href() : std::string();
    if (url != hoverLink_) {
        hoverLink_ = url;
        view_.host->hoverLink(view_, url);
    }
    // The tooltip: the title attribute of the nearest HTML element that has one, or the <title> of an SVG element.
    std::string tip;
    for (Element* p = e; p; p = p->parentElement()) {
        if (p->isHtml() && p->hasAttribute(names::title)) {
            tip = std::string(p->attribute(names::title));
            break;
        }
        const Element* title = nullptr;
        if (p->ns() == Namespace::Svg)
            for (Node* n = p->firstChild(); n && !title; n = n->nextSibling())
                if (const Element* c = toElement(n); c && c->ns() == Namespace::Svg && c->localName() == names::title)
                    title = c;
        if (title) {
            tip = std::string(trimSpace(title->textContent()));
            break;
        }
    }
    if (tip != toolTip_) {
        toolTip_ = tip;
        view_.host->setToolTip(view_, tip);
    }
}

void Page::mouseExit()
{
    if (!doc_)
        return;
    if (hoverFrame_) {
        hoverFrame_->mouseExit();
        hoverFrame_ = nullptr;
    }
    setHover(nullptr);
    lastX_ = lastY_ = -1;
    if (view_.host && !hoverLink_.empty()) {
        hoverLink_.clear();
        view_.host->hoverLink(view_, std::string());
    }
    if (view_.host && !toolTip_.empty()) {
        toolTip_.clear();
        view_.host->setToolTip(view_, std::string());
    }
}

void Page::mouseDown(float x, float y, MouseButton button, int clickCount, int modifiers)
{
    if (!doc_)
        return;
    const float cx = x / zoom, cy = y / zoom;
    HitResult hit;
    Ref<Element> e = elementAt(cx, cy, &hit);
    float fx, fy;
    if (frameAt(e.get(), cx, cy, fx, fy)) {
        // A press in a frame: the frame has the focus and gets the press, and the moves and the release after it.
        setFocus(e.get(), true);
        mouseFrame_ = frameOf(*e);
        if (mouseFrame_) {
            mouseFrame_->setViewFocused(viewFocused_);
            mouseFrame_->mouseDown(fx, fy, button, clickCount, modifiers);
        }
        return;
    }
    if (button == MouseButton::Left && pressThumb(cx, cy, e.get()))
        return;
    const std::uint64_t gen = generation_;
    userGesture_ = true;
    noteGesture();
    pressed_ = e;
    const int b = int(button);
    const bool go = dispatchMouse(e.get(), "pointerdown", cx, cy, b, 1 << b, 0, modifiers) &&
                    gen == generation_ && dispatchMouse(e.get(), "mousedown", cx, cy, b, 1 << b, clickCount, modifiers);
    if (gen != generation_ || !go || button != MouseButton::Left) {
        userGesture_ = false;
        return;
    }
    setActive(e.get(), true);
    if (Rect rect; e && e->isHtml() && (e->hasTag(names::video) || e->hasTag(names::audio)) && e->hasAttribute(names::controls) && e->box &&
                   elementRect(*e, rect)) {
        // The controls: a press on the track moves in time; a press on the play button, or on the picture of a video,
        // starts and stops the play.
        const LayoutBox* mb = e->box;
        const bool video = e->hasTag(names::video);
        const MediaControlsLayout c = mediaControlsLayout(rect.x + mb->contentX(), rect.y + mb->contentY(), mb->contentWidth(),
                                                          mb->contentHeight(), video);
        float px = cx + pageScrollX, py = cy + pageScrollY;
        localPoint(mb, px, py);
        auto in = [&](const Rect& r) { return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h; };
        const MediaInfo info = mediaInfo(*e);
        if (in(c.fullscreen)) {
            if (fullscreen_.get() == e.get())
                exitFullscreen();
            else
                requestFullscreen(*e);
        } else if (in(c.track) && info.readyState > 0 && std::isfinite(info.duration)) {
            mediaSeek(*e, info.duration * double((px - c.track.x) / c.track.w));
        } else if (video ? !in(c.bar) || in(c.button) : in(c.button)) {
            if (info.paused)
                mediaPlay(*e);
            else
                mediaPause(*e);
        }
        invalidate();
    }
    Element* focusTarget = nullptr;
    for (Element* p = e.get(); p; p = p->parentElement())
        if (isFocusable(*p)) {
            focusTarget = p;
            break;
        }
#if WEBKIT_WITH_SELECTION
    // (In an editing host, the host has the focus, not a link in it.)
    if (Element* host = editingHostOf(e.get()); host && !(focusTarget && (isTextField(*focusTarget) || focusTarget->hasTag(names::button) ||
                                                                          focusTarget->hasTag(names::select) || focusTarget->hasTag(names::input))))
        focusTarget = host;
#endif
    setFocus(focusTarget, true);
    if (gen != generation_) {
        userGesture_ = false;
        return;
    }
#if WEBKIT_WITH_SELECTION
    if (!editableField())
        selectionMouseDown(e.get(), cx, cy, clickCount, modifiers);
#endif
    if (Element* field = editableField(); field && field == focusTarget && field->box && field->style) {
        // The caret where the pointer is; two clicks select a word, three all.
        ElementRare& r = field->rare();
        const std::string value = r.value.str();
        Rect rect;
        float px = cx + pageScrollX, py = cy + pageScrollY;
        localPoint(field->box, px, py);
        std::uint32_t at = std::uint32_t(value.size());
        if (field->hasTag(names::input) && field->style->fieldParts && elementRect(*field, rect)) {
            // The parts: the clear button of a search field, the arrows of a number field.
            const LayoutBox* fb = field->box;
            const float fromRight = rect.x + rect.w - px - fb->border[1];
            const float fontSize = field->style->fontSize;
            const bool clear = (field->style->fieldParts & FieldClear) && !value.empty() && fromRight >= 0 &&
                               fromRight <= fb->padding[1] + searchIconSize(fontSize);
            const bool arrows = (field->style->fieldParts & FieldArrows) && fromRight >= 0 &&
                                fromRight <= fb->padding[1] + numberArrowsWidth(fontSize);
            if ((clear || arrows) && !field->hasAttribute(names::readonly)) {
                std::string next;
                if (arrows) {
                    // One step up for the upper half, down for the lower one, inside min and max.
                    double v = 0, step = 1, min = -HUGE_VAL, max = HUGE_VAL;
                    parseHtmlFloat(value, v);
                    if (!parseHtmlFloat(field->attribute(names::step_attr), step) || step <= 0)
                        step = 1;
                    parseHtmlFloat(field->attribute(names::min_attr), min);
                    parseHtmlFloat(field->attribute(names::max_attr), max);
                    v = std::min(std::max(v + (py < rect.y + rect.h / 2 ? step : -step), min), max);
                    next = formatNumber(v);
                    if (next == value) {
                        userGesture_ = false;
                        return;
                    }
                }
                Ref<Element> keep(field);
                r.selectionStart = 0;
                r.selectionEnd = r.caret = std::uint32_t(value.size());
                insertIntoField(*keep, next, clear ? "deleteContentBackward" : "insertReplacementText");
                if (gen == generation_ && arrows) {
                    focusedValueAtFocus_ = fieldValue(*keep);
                    fireChange(*keep);
                }
                userGesture_ = false;
                return;
            }
        }
        if (elementRect(*field, rect))
            if (platform::Font* font = fontFor(*field->style, platform_)) {
                const float local = px - rect.x - field->box->contentX();
                at = std::uint32_t(font->offsetForX(value, std::max(0.f, local)));
            }
        if (clickCount >= 3) {
            r.selectionStart = 0;
            r.selectionEnd = r.caret = std::uint32_t(value.size());
        } else if (clickCount == 2) {
            r.selectionStart = std::uint32_t(previousWord(value, at));
            r.selectionEnd = r.caret = std::uint32_t(nextWord(value, r.selectionStart));
        } else {
            r.caret = r.selectionStart = r.selectionEnd = at;
        }
        caretOn_ = true;
        needsPaint_ = true;
        scheduleFrame();
    }
    if (focusTarget && focusTarget->hasTag(names::select) && focusTarget->box && focusTarget->box->style->listRows) {
        // A list box: the option of the row at the pointer becomes the selected one.
        Rect rect;
        const LayoutBox* list = focusTarget->box;
        if (list->first && list->first->h > 0 && elementRect(*focusTarget, rect)) {
            const ElementRare* scrolled = focusTarget->rareIfExists();
            float px = cx + pageScrollX, py = cy + pageScrollY;
            localPoint(list, px, py);
            const int row = int(std::floor((py - rect.y - list->border[0] + (scrolled ? scrolled->scrollTop : 0)) / list->first->h));
            int at = 0, index = 0;
            for (Node* n = focusTarget->firstChild(); n; n = n->traverseNext(focusTarget)) {
                const Element* o = toElement(n);
                const bool option = o && o->hasTag(names::option);
                if (!option && !(o && o->hasTag(names::optgroup)))
                    continue;
                if (at++ == row && option && !o->hasAttribute(names::disabled)) {
                    // (With the command key: this option more or less. With the shift key: all from the last one to it.)
                    selectInList(*focusTarget, index, modifiers & kModifierCommand, modifiers & ModifierShift);
                    break;
                }
                index += option;
            }
        }
    } else if (focusTarget && focusTarget->hasTag(names::select) && !focusTarget->hasAttribute(names::multiple)) {
        chooseOption(*focusTarget);
    }
    if (e && isRange(*e)) {
        rangeAtPress_ = rangeState(*e).value;
        dragRange(*e, cx, cy);
    }
    userGesture_ = false;
}

void Page::mouseUp(float x, float y, MouseButton button, int clickCount, int modifiers)
{
    if (!doc_)
        return;
    const float cx = x / zoom, cy = y / zoom;
    if (Page* frame = mouseFrame_) {
        mouseFrame_ = nullptr;
        float fx, fy;
        if (framePoint(*frame, cx, cy, fx, fy))
            frame->mouseUp(fx, fy, button, clickCount, modifiers);
        return;
    }
    if (thumbPressed_) {
        thumbPressed_ = false;
        showScrollbars(barOwner_.get());
        return;
    }
    Ref<Element> e = elementAt(cx, cy);
    const std::uint64_t gen = generation_;
    userGesture_ = true;
    noteGesture();
    const int b = int(button);
    // The release goes to the element with the pointer capture, and ends the capture.
    Ref<Element> released(capture_ && capture_->isConnected() ? capture_.get() : e.get());
    capture_ = nullptr;
    dispatchMouse(released.get(), "pointerup", cx, cy, b, 0, 0, modifiers);
    if (gen == generation_)
        dispatchMouse(released.get(), "mouseup", cx, cy, b, 0, clickCount, modifiers);
    if (gen != generation_) {
        userGesture_ = false;
        return;
    }
    Ref<Element> pressed = pressed_;
    pressed_.reset();
#if WEBKIT_WITH_SELECTION
    selecting_ = false;
#endif
    if (pressed)
        setActive(pressed.get(), false);
    if (pressed && button == MouseButton::Left && isRange(*pressed) && rangeState(*pressed).value != rangeAtPress_) {
        fireChange(*pressed);
        if (gen != generation_) {
            userGesture_ = false;
            return;
        }
    }
    Ref<Element> target = pressed ? commonAncestor(pressed.get(), e.get()) : nullptr;
    if (target) {
        if (button == MouseButton::Left) {
            click(*target, cx, cy, clickCount, modifiers);
            if (gen == generation_ && clickCount == 2)
                dispatchMouse(target.get(), "dblclick", cx, cy, 0, 0, 2, modifiers);
        } else if (button == MouseButton::Middle) {
            const bool go = dispatchMouse(target.get(), "auxclick", cx, cy, 1, 0, clickCount, modifiers);
            if (gen == generation_ && go)
                if (Element* link = linkOf(target.get()))
                    openWindow(doc_->completeUrl(link->attribute(names::href)), "_blank");
        } else if (button == MouseButton::Right) {
            dispatchMouse(target.get(), "contextmenu", cx, cy, 2, 0, 1, modifiers);
        }
    }
    userGesture_ = false;
}

void Page::wheel(float x, float y, float dx, float dy, int modifiers)
{
    if (!doc_)
        return;
    const float cx = x / zoom, cy = y / zoom;
    Element* e = elementAt(cx, cy);
    if (!bindings_ || !e)
        return;
    float fx, fy;
    if (Page* frame = frameAt(e, cx, cy, fx, fy)) {
        frame->wheel(fx, fy, dx, dy, modifiers);
        return;
    }
    Ref<Event> ev(new Event(names::wheel, EventInterface::WheelEvent));
    ev->bubbles = ev->cancelable = ev->composed = ev->isTrusted = true;
    ev->clientX = cx;
    ev->clientY = cy;
    ev->pageX = cx + pageScrollX;
    ev->pageY = cy + pageScrollY;
    ev->deltaX = dx;
    ev->deltaY = dy;
    ev->shiftKey = modifiers & ModifierShift;
    ev->ctrlKey = modifiers & ModifierControl;
    ev->altKey = modifiers & ModifierAlt;
    ev->metaKey = modifiers & ModifierMeta;
    const std::uint64_t gen = generation_;
    const bool go = bindings_->dispatch(*e, *ev);
    if (bindings_)
        bindings_->runMicrotasks();
    if (gen != generation_ || !go)
        return;
    scrollBy(e, dx / zoom, dy / zoom);
}

// ---------------------------------------------------------------------------------------- activation ---

bool Page::click(Element& element)
{
    click(element, 0, 0, 1, 0, false);
    return true;
}

void Page::click(Element& target, float x, float y, int detail, int modifiers, bool trusted)
{
    const std::uint64_t gen = generation_;
    Ref<Element> keep(&target);
    // A checkbox or radio button changes before the click's listeners run (they read the new state), and goes back
    // when one of them cancels the click.
    const std::string type = target.hasTag(names::input) ? asciiLower(target.attribute(names::type)) : std::string();
    const bool box = (type == "checkbox" || type == "radio") && !isDisabled(target);
    auto checked = [](Element& e) {
        const ElementRare* r = e.rareIfExists();
        return r && r->checkedDirty ? r->checked : e.hasAttribute(names::checked);
    };
    auto setChecked = [](Element& e, bool on) {
        ElementRare& r = e.rare();
        r.checked = on;
        r.checkedDirty = true;
        e.setState(StateChecked, on);
    };
    const bool was = box && checked(target);
    std::vector<Ref<Element>> turnedOff;  // the radio buttons of the group that were on
    if (box && type == "radio" && !was) {
        const std::string_view name = target.attribute(names::name);
        Element* form = nullptr;
        for (Element* p = target.parentElement(); p && !form; p = p->parentElement())
            if (p->hasTag(names::form))
                form = p;
        Node* scope = form ? static_cast<Node*>(form) : doc_.get();
        for (Node* n = scope->firstChild(); n && !name.empty(); n = n->traverseNext(scope)) {
            Element* o = toElement(n);
            if (!o || o == &target || !o->hasTag(names::input) || !equalsIgnoringCase(o->attribute(names::type), "radio") ||
                o->attribute(names::name) != name || !checked(*o))
                continue;
            turnedOff.emplace_back(o);
            setChecked(*o, false);
        }
    }
    if (box)
        setChecked(target, type == "checkbox" ? !was : true);
    const bool go = dispatchMouse(&target, "click", x, y, 0, 0, detail, modifiers, nullptr, trusted);
    if (gen != generation_)
        return;
    if (box) {
        if (!go) {
            setChecked(target, was);
            for (const Ref<Element>& o : turnedOff)
                setChecked(*o, true);
        } else if (checked(target) != was) {
            fireInput(target, "", std::string());
            if (gen == generation_)
                fireChange(target);
        }
        return;
    }
    if (go)
        activate(target, modifiers);
}

void Page::activate(Element& element, int modifiers)
{
    const std::uint64_t gen = generation_;
    for (Element* e = &element; e; e = e->parentElement()) {
        if (!e->isHtml())
            continue;
        if ((e->hasTag(names::a) || e->hasTag(names::area)) && e->hasAttribute(names::href)) {
#if WEBKIT_WITH_EDITING
            if (editingHostOf(e))
                return;  // (a click in an editing host places the caret)
#endif
            const Url url = doc_->completeUrl(e->attribute(names::href));
            if (e->hasAttribute(names::download) && (url.origin() == doc_->url.origin() || url.scheme == "data" || url.scheme == "blob")) {
                // The download attribute: same origin only (for another origin the link navigates, as without it).
                downloadLink(url, std::string(e->attribute(names::download)), e);
                return;
            }
            const std::string target(e->attribute(names::target));
            if ((modifiers & kModifierCommand) || equalsIgnoringCase(target, "_blank")) {
                openWindow(url, "_blank");
                return;
            }
            URLRequest request(url.href());
            startNavigation(request, NavigationType::LinkActivated, false, -1, true, referrerPolicyOf(e));
            return;
        }
        if (isDisabled(*e))
            return;
        if (e->hasTag(names::input)) {
            const std::string type = asciiLower(e->attribute(names::type));
            if (type == "checkbox" || type == "radio")
                return;  // (click() changed it)
            if (type == "submit" || type == "image") {
                for (Element* p = e->parentElement(); p; p = p->parentElement())
                    if (p->hasTag(names::form)) {
                        Ref<Event> ev(new Event(names::submit, EventInterface::SubmitEvent));
                        ev->bubbles = ev->cancelable = ev->isTrusted = true;
                        ev->relatedTarget = e;
                        if (bindings_->dispatch(*p, *ev) && gen == generation_)
                            submitForm(*p, e);
                        return;
                    }
                return;
            }
            if (type == "reset") {
                for (Element* p = e->parentElement(); p; p = p->parentElement())
                    if (p->hasTag(names::form)) {
                        resetForm(*p);
                        return;
                    }
                return;
            }
            if (type == "file")
                chooseFiles(*e);
            return;
        }
        if (e->hasTag(names::button)) {
            const std::string type = e->hasAttribute(names::type) ? asciiLower(e->attribute(names::type)) : std::string("submit");
            Element* form = nullptr;
            for (Element* p = e->parentElement(); p && !form; p = p->parentElement())
                if (p->hasTag(names::form))
                    form = p;
            if (!form)
                return;
            if (type == "submit") {
                Ref<Event> ev(new Event(names::submit, EventInterface::SubmitEvent));
                ev->bubbles = ev->cancelable = ev->isTrusted = true;
                ev->relatedTarget = e;
                if (bindings_->dispatch(*form, *ev) && gen == generation_)
                    submitForm(*form, e);
            } else if (type == "reset") {
                resetForm(*form);
            }
            return;
        }
        if (e->hasTag(names::label)) {
            Element* control = nullptr;
            if (e->hasAttribute(names::for_)) {
                control = doc_->getElementById(e->attribute(names::for_));
            } else {
                for (Node* n = e->firstChild(); n && !control; n = n->traverseNext(e))
                    if (Element* c = toElement(n); c && (c->hasTag(names::input) || c->hasTag(names::select) ||
                                                         c->hasTag(names::textarea) || c->hasTag(names::button)))
                        control = c;
            }
            if (!control || control == &element || control->contains(&element))
                return;
            Ref<Element> keep(control);
            setFocus(control, true);
            if (gen == generation_)
                click(*control, lastX_, lastY_, 1, modifiers);
            return;
        }
        if (e->hasTag(names::summary)) {
            Element* details = e->parentElement();
            if (details && details->hasTag(names::details)) {
                if (details->hasAttribute(names::open))
                    details->removeAttribute(names::open);
                else
                    details->setAttribute(names::open, "");
                fireSimpleEvent(*details, "toggle");
            }
            return;
        }
    }
}

void Page::chooseOption(Element& select)
{
    std::vector<Element*> options = selectOptions(select);
    std::vector<std::string> texts;
    for (Element* o : options) {
        std::string t;
        for (char c : o->textContent())
            if (!isAsciiSpace(c) || (!t.empty() && t.back() != ' '))
                t += isAsciiSpace(c) ? ' ' : c;
        texts.push_back(t);
    }
    const int selected = selectedIndexOf(select);
    Rect r;
    float x = 0, y = 0;
    if (elementRect(select, r, true)) {
        x = (r.x - pageScrollX) * zoom;
        y = (r.y + r.h - pageScrollY) * zoom;
    }
    if (!view_.uiDelegate)
        return;
    Ref<Element> keep(&select);
    auto alive = alive_;
    const std::uint64_t gen = generation_;
    view_.uiDelegate->runSelectMenu(view_, texts, selected, x, y, [this, alive, gen, keep, selected](int index) {
        if (!*alive || gen != generation_ || index < 0 || index == selected)
            return;
        ElementRare& r = keep->rare();
        r.selectedIndex = index;
        r.valueDirty = true;
        keep->document().stateChanged(*keep);
        fireInput(*keep, "", std::string());
        if (gen == generation_)
            fireChange(*keep);
    });
}

void Page::chooseFiles(Element& input)
{
    // As in the other browsers: only soon after a click or a key of the user, and once for each.
    if (!view_.uiDelegate || monotonicMilliseconds() - gestureTime_ > 5000) {
        consoleMessage(ConsoleLevel::Warning, "A file field opens its panel only after a click or a key of the user.");
        return;
    }
    gestureTime_ = -1e9;
    Ref<Element> keep(&input);
    auto alive = alive_;
    const std::uint64_t gen = generation_;
    bindings_->keepElement(&input);
    view_.uiDelegate->runOpenPanel(view_, std::string(input.attribute(doc_->atoms().intern("accept"))), input.hasAttribute(names::multiple),
                                   [this, alive, gen, keep](std::vector<WebFile> files) {
                                       if (!*alive || gen != generation_)
                                           return;
                                       if (files.empty()) {
                                           Ref<Event> ev(new Event(doc_->atoms().intern("cancel")));
                                           ev->bubbles = ev->isTrusted = true;
                                           bindings_->dispatch(*keep, *ev);
                                       } else {
                                           setFiles(*keep, std::move(files));
                                       }
                                       if (gen == generation_)
                                           bindings_->keepElement(nullptr);
                                   });
}

void Page::setFiles(Element& input, std::vector<WebFile> files)
{
    if (files.size() > 1 && !input.hasAttribute(names::multiple))
        files.resize(1);
    input.rare().files = std::make_shared<const std::vector<WebFile>>(std::move(files));
    bindings_->filesChanged(input);
    input.document().stateChanged(input);
    const std::uint64_t gen = generation_;
    fireInput(input, "", std::string());
    if (gen == generation_)
        fireChange(input);
}

namespace {

/// A file field that takes a drop itself.
bool takesFiles(const Element& e)
{
    return e.isHtml() && e.hasTag(names::input) && equalsIgnoringCase(e.attribute(names::type), "file") && !isDisabled(e);
}

}  // namespace

bool Page::dispatchDrag(Element& target, const char* type, float x, float y, int modifiers, const std::vector<std::string>& types,
                        const std::vector<WebFile>* files, Element* related)
{
    if (!bindings_)
        return false;
    const Ref<Event> ev = mouseEvent(target, type, x, y, 0, files ? 0 : 1, 0, modifiers, related, true);
    const bool taken = bindings_->dispatchDrag(target, *ev, types, files);
    if (bindings_)
        bindings_->runMicrotasks();
    return taken;
}

bool Page::dragMove(float x, float y, int modifiers, const std::vector<std::string>& types)
{
    if (!doc_)
        return false;
    const float cx = x / zoom, cy = y / zoom;
    Ref<Element> e(elementAt(cx, cy));
    if (!e)
        e = doc_->body() ? doc_->body() : doc_->documentElement();
    if (!e)
        return false;
    float fx, fy;
    Page* frame = frameAt(e.get(), cx, cy, fx, fy);
    if (dragFrame_ && dragFrame_ != frame)
        dragFrame_->dragExit();
    dragFrame_ = frame;
    const std::uint64_t gen = generation_;
    if (dragOver_.get() != e.get()) {
        const Ref<Element> old = dragOver_;
        dragOver_ = e;
        dispatchDrag(*e, "dragenter", cx, cy, modifiers, types, nullptr, old.get());
        if (gen == generation_ && old && old->isConnected())
            dispatchDrag(*old, "dragleave", cx, cy, modifiers, types, nullptr, e.get());
        if (gen != generation_)
            return false;
    }
    if (frame) {
        Page* still = frameOf(*e);
        return still && still->dragMove(fx, fy, modifiers, types);
    }
    const bool taken = dispatchDrag(*e, "dragover", cx, cy, modifiers, types, nullptr, nullptr);
    return gen == generation_ && (taken || takesFiles(*e));
}

void Page::dragExit()
{
    if (Page* frame = std::exchange(dragFrame_, nullptr))
        frame->dragExit();
    const Ref<Element> old = dragOver_;
    dragOver_.reset();
    if (doc_ && old && old->isConnected())
        dispatchDrag(*old, "dragleave", lastX_, lastY_, 0, {}, nullptr, nullptr);
}

void Page::dropFiles(float x, float y, int modifiers, std::vector<WebFile> files)
{
    std::vector<std::string> types;
    for (const WebFile& f : files)
        types.push_back(f.type);
    if (files.empty() || !dragMove(x, y, modifiers, types)) {
        dragExit();
        return;
    }
    const float cx = x / zoom, cy = y / zoom;
    float fx, fy;
    const Ref<Element> target = dragOver_;
    dragOver_.reset();
    if (Page* frame = std::exchange(dragFrame_, nullptr)) {
        if (framePoint(*frame, cx, cy, fx, fy))
            frame->dropFiles(fx, fy, modifiers, std::move(files));
        return;
    }
    if (!target)
        return;
    const std::uint64_t gen = generation_;
    userGesture_ = true;
    noteGesture();
    const bool taken = dispatchDrag(*target, "drop", cx, cy, modifiers, types, &files, nullptr);
    if (gen == generation_ && !taken && takesFiles(*target))
        setFiles(*target, std::move(files));
    userGesture_ = false;
}

void Page::selectInList(Element& select, int index, bool toggle, bool extend)
{
    Ref<Element> keep(&select);
    std::vector<Element*> options = selectOptions(select);
    if (index < 0 || index >= int(options.size()))
        return;
    ElementRare& r = select.rare();
    bool changed = false;
    if (!select.hasAttribute(names::multiple)) {
        changed = index != selectedIndexOf(select);
        r.selectedIndex = index;
    } else {
        // (selectedIndex is the option that a range starts from.)
        const int anchor = extend && r.valueDirty && r.selectedIndex >= 0 ? r.selectedIndex : index;
        for (int i = 0; i < int(options.size()); ++i) {
            Element& o = *options[std::size_t(i)];
            const bool was = optionSelected(o);
            const bool now = toggle && !extend ? (i == index ? !was : was) : i >= std::min(anchor, index) && i <= std::max(anchor, index);
            if (now != was)
                changed = true;
            setOptionSelected(o, now);
        }
        r.selectedIndex = anchor;
    }
    r.valueDirty = true;
    // The row of the option shows.
    if (const LayoutBox* list = select.box; list && list->first && list->first->h > 0 && list->style->listRows) {
        int row = 0, at = 0;
        for (Node* n = select.firstChild(); n; n = n->traverseNext(&select)) {
            const Element* o = toElement(n);
            const bool option = o && o->hasTag(names::option);
            if (!option && !(o && o->hasTag(names::optgroup)))
                continue;
            if (option && at++ == index)
                break;
            ++row;
        }
        const float rowHeight = list->first->h, top = float(row) * rowHeight;
        const float port = list->portHeight() + 1;  // (the box ends 1 px before the end of its last row)
        const float to = std::max(std::min(r.scrollTop, top), top + rowHeight - port);
        if (to != r.scrollTop) {
            r.scrollTop = std::max(0.f, to);
            elementScrolled(select);
        }
    }
    select.document().stateChanged(select);
    if (!changed)
        return;
    const std::uint64_t gen = generation_;
    fireInput(select, "", std::string());
    if (gen == generation_)
        fireChange(select);
}

void Page::resetForm(Element& form)
{
    Ref<Event> ev(new Event(names::reset));
    ev->bubbles = ev->cancelable = ev->isTrusted = true;
    if (!bindings_->dispatch(form, *ev))
        return;
    for (Element* e : formControls(form)) {
        if (ElementRare* r = e->rareIfExists()) {
            r->valueDirty = false;
            r->checkedDirty = false;
            r->selectedIndex = -1;
            r->caret = r->selectionStart = r->selectionEnd = 0;
            if (r->files) {
                r->files.reset();
                bindings_->filesChanged(*e);
            }
            if (e->hasTag(names::select))
                for (Element* o : selectOptions(*e))
                    if (ElementRare* state = o->rareIfExists())
                        state->checkedDirty = false;
            e->setState(StateChecked, e->hasAttribute(names::checked));
            e->document().stateChanged(*e);
        }
    }
}

// ---------------------------------------------------------------------------------------------- the keys ---

void Page::fireInput(Element& field, const char* inputType, const std::string& data)
{
    Ref<Event> ev(new Event(names::input_event, EventInterface::InputEvent));
    ev->bubbles = ev->composed = ev->isTrusted = true;
    ev->inputType = DomString(inputType);
    ev->data = DomString(data);
    bindings_->dispatch(field, *ev);
    if (bindings_)
        bindings_->runMicrotasks();
}

void Page::fireChange(Element& field)
{
    focusedValueAtFocus_ = fieldValue(field);
    fireSimpleEvent(field, "change", true);
}

void Page::setRange(Element& input, double value)
{
    const RangeState s = rangeState(input);
    value = s.snap(value);
    if (value == s.value)
        return;
    ElementRare& r = input.rare();
    r.value = DomString(formatNumber(value));
    r.valueDirty = true;
    input.document().stateChanged(input);
    needsPaint_ = true;
    scheduleFrame();
    fireInput(input, "", std::string());
}

void Page::dragRange(Element& input, float cx, float cy)
{
    Rect rect;
    float px = cx + pageScrollX, py = cy + pageScrollY;
    if (!input.box || !elementRect(input, rect) || !localPoint(input.box, px, py))
        return;
    const RangeState s = rangeState(input);
    const float span = input.box->contentWidth() - kRangeThumb;
    const float at = px - rect.x - input.box->contentX() - kRangeThumb / 2;
    setRange(input, s.min + (s.max - s.min) * (span > 0 ? std::clamp(at / span, 0.f, 1.f) : 0));
}

void Page::insertIntoField(Element& field, const std::string& input, const char* inputType)
{
    if (field.hasAttribute(names::readonly))
        return;
    std::string text = input;
    if (!field.hasTag(names::textarea))
        text.erase(std::remove_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\r'; }), text.end());
    // beforeinput can cancel it.
    Ref<Event> before(new Event(doc_->atoms().intern("beforeinput"), EventInterface::InputEvent));
    before->bubbles = before->cancelable = before->composed = before->isTrusted = true;
    before->inputType = DomString(inputType);
    before->data = DomString(text);
    const std::uint64_t gen = generation_;
    if (!bindings_->dispatch(field, *before) || gen != generation_)
        return;
    ElementRare& r = field.rare();
    std::string value = r.valueDirty ? r.value.str() : fieldValue(field);
    std::uint32_t from = std::min<std::uint32_t>(r.selectionStart, std::uint32_t(value.size()));
    std::uint32_t to = std::min<std::uint32_t>(std::max(r.selectionEnd, from), std::uint32_t(value.size()));
    if (from == to)
        from = to = std::min<std::uint32_t>(r.caret, std::uint32_t(value.size()));
    long maxLength = -1;
    if (field.hasAttribute(names::maxlength))
        parseHtmlInteger(field.attribute(names::maxlength), maxLength);
    if (maxLength >= 0) {
        const std::size_t room = std::size_t(std::max<long>(0, maxLength - long(value.size() - (to - from))));
        if (text.size() > room) {
            std::size_t cut = room;
            while (cut > 0 && (std::uint8_t(text[cut]) & 0xC0) == 0x80)
                --cut;
            text.resize(cut);
        }
    }
    value.replace(from, to - from, text);
    r.value = DomString(value);
    r.valueDirty = true;
    r.caret = r.selectionStart = r.selectionEnd = from + std::uint32_t(text.size());
    caretOn_ = true;
    field.document().stateChanged(field);
    fireInput(field, inputType, text);
}

bool Page::editKey(Element& field, const KeyEventInfo& key)
{
    ElementRare& r = field.rare();
    if (!r.valueDirty) {
        r.value = DomString(fieldValue(field));
        r.valueDirty = true;
    }
    const std::string value = r.value.str();
    const bool shift = key.modifiers & ModifierShift;
    const bool meta = key.modifiers & ModifierMeta;
    const bool alt = key.modifiers & ModifierAlt;
    const bool control = key.modifiers & ModifierControl;
    const bool command = meta || (control && !meta);  // (Command on the Mac, Control elsewhere)
#ifdef _WIN32
    // Windows: Control moves and deletes by words, and with Home and End goes to the start and end of the text.
    const bool wordKey = control && !alt;
    const bool lineKey = false;
    const bool textKey = control && !alt;
#else
    // The Mac: Option moves and deletes by words, and Command goes to the start and end of the line or the text.
    const bool wordKey = alt;
    const bool lineKey = meta;
    const bool textKey = meta;
#endif
    const std::uint32_t size = std::uint32_t(value.size());
    std::uint32_t caret = std::min(r.caret, size);
    const std::uint32_t anchor = caret == r.selectionStart ? std::min(r.selectionEnd, size) : std::min(r.selectionStart, size);
    const bool hasSelection = r.selectionStart != r.selectionEnd;
    auto moveTo = [&](std::size_t at) {
        at = std::min<std::size_t>(at, size);
        r.caret = std::uint32_t(at);
        if (shift) {
            r.selectionStart = std::min(anchor, r.caret);
            r.selectionEnd = std::max(anchor, r.caret);
        } else {
            r.selectionStart = r.selectionEnd = r.caret;
        }
        caretOn_ = true;
        needsPaint_ = true;
        scheduleFrame();
        return true;
    };
    auto erase = [&](std::size_t from, std::size_t to, const char* inputType) {
        if (field.hasAttribute(names::readonly) || from >= to)
            return true;
        r.selectionStart = std::uint32_t(from);
        r.selectionEnd = std::uint32_t(to);
        r.caret = std::uint32_t(to);
        insertIntoField(field, std::string(), inputType);
        return true;
    };
    const std::string& k = key.key;
    if (command && (k == "a" || k == "A")) {
        r.selectionStart = 0;
        r.selectionEnd = r.caret = size;
        needsPaint_ = true;
        scheduleFrame();
        return true;
    }
    if (command && (k == "c" || k == "x" || k == "v")) {
        if (k == "c")
            copy();
        else if (k == "x")
            cut();
        else
            paste();
        return true;
    }
    if (k == "Backspace") {
        if (hasSelection)
            return erase(r.selectionStart, r.selectionEnd, "deleteContentBackward");
        const std::size_t from = lineKey ? lineStart(value, caret) : wordKey ? previousWord(value, caret) : previousBoundary(value, caret);
        return erase(from, caret, wordKey ? "deleteWordBackward" : "deleteContentBackward");
    }
    if (k == "Delete") {
        if (hasSelection)
            return erase(r.selectionStart, r.selectionEnd, "deleteContentForward");
        const std::size_t to = wordKey ? nextWord(value, caret) : nextBoundary(value, caret);
        return erase(caret, to, "deleteContentForward");
    }
    if (k == "ArrowLeft") {
        if (hasSelection && !shift)
            return moveTo(r.selectionStart);
        return moveTo(lineKey ? lineStart(value, caret) : wordKey ? previousWord(value, caret) : previousBoundary(value, caret));
    }
    if (k == "ArrowRight") {
        if (hasSelection && !shift)
            return moveTo(r.selectionEnd);
        return moveTo(lineKey ? lineEnd(value, caret) : wordKey ? nextWord(value, caret) : nextBoundary(value, caret));
    }
    if (k == "Home" || (k == "ArrowUp" && (lineKey || !field.hasTag(names::textarea))))
        return moveTo(textKey || lineKey || !field.hasTag(names::textarea) ? 0 : lineStart(value, caret));
    if (k == "End" || (k == "ArrowDown" && (lineKey || !field.hasTag(names::textarea))))
        return moveTo(textKey || lineKey || !field.hasTag(names::textarea) ? size : lineEnd(value, caret));
    if (k == "ArrowUp" || k == "ArrowDown") {
        // (a textarea: the same column of the line above or below)
        const std::size_t start = lineStart(value, caret);
        const std::size_t column = caret - start;
        if (k == "ArrowUp") {
            if (start == 0)
                return moveTo(0);
            const std::size_t prevStart = lineStart(value, start - 1);
            return moveTo(std::min(prevStart + column, start - 1));
        }
        const std::size_t end = lineEnd(value, caret);
        if (end >= size)
            return moveTo(size);
        return moveTo(std::min(end + 1 + column, lineEnd(value, end + 1)));
    }
    if (k == "Enter") {
        if (!field.hasTag(names::textarea))
            return false;  // (the form is sent: keyDown does it)
        insertIntoField(field, "\n", "insertLineBreak");
        return true;
    }
    if (!key.text.empty() && !command && std::uint8_t(key.text[0]) >= 0x20 && key.text[0] != 0x7F) {
        insertIntoField(field, key.text, "insertText");
        return true;
    }
    return false;
}

bool Page::keyDown(const KeyEventInfo& key)
{
    if (!doc_ || !bindings_)
        return false;
    if (!parent_ && fullscreen_ && key.key == "Escape") {
        exitFullscreen();  // (the page does not see this key)
        return true;
    }
    if (Page* frame = focusedFrame())
        return frame->keyDown(key);
    Element* target = focused_ ? focused_.get() : doc_->body() ? doc_->body() : doc_->documentElement();
    if (!target)
        return false;
    Ref<Element> keep(target);
    const std::uint64_t gen = generation_;
    userGesture_ = true;
    noteGesture();
    auto make = [&](Atom type) {
        Ref<Event> ev(new Event(type, EventInterface::KeyboardEvent));
        ev->bubbles = ev->cancelable = ev->composed = ev->isTrusted = true;
        ev->timeStamp = monotonicMilliseconds();
        ev->key = DomString(key.key);
        ev->code = DomString(key.code);
        ev->keyCode = key.keyCode;
        ev->repeat = key.repeat;
        ev->shiftKey = key.modifiers & ModifierShift;
        ev->ctrlKey = key.modifiers & ModifierControl;
        ev->altKey = key.modifiers & ModifierAlt;
        ev->metaKey = key.modifiers & ModifierMeta;
        return ev;
    };
    Ref<Event> down = make(names::keydown);
    bool go = bindings_->dispatch(*target, *down);
    bindings_->runMicrotasks();
    if (gen != generation_) {
        userGesture_ = false;
        return true;
    }
    const bool command = key.modifiers & (ModifierMeta | ModifierControl);
    if (go && !key.text.empty() && !command) {
        Ref<Event> press = make(names::keypress);
        press->charCode = std::uint8_t(key.text[0]);
        go = bindings_->dispatch(*target, *press);
        bindings_->runMicrotasks();
        if (gen != generation_) {
            userGesture_ = false;
            return true;
        }
    }
    bool handled = !go;
    if (go) {
        const std::string& k = key.key;
        Element* field = editableField();
        if (k == "Tab" && !command) {
            focusNext(key.modifiers & ModifierShift);
            handled = true;
        } else if (field && editKey(*field, key)) {
            handled = true;
#if WEBKIT_WITH_EDITING
        } else if (!field && focused_ && editingHostOf(focused_.get()) && editHostKey(key)) {
            handled = true;
#endif
        } else if (k == "Enter") {
            if (field) {
                // Implicit submission: the form's first submit button, else the form.
                for (Element* p = field->parentElement(); p; p = p->parentElement())
                    if (p->hasTag(names::form)) {
                        Element* submitter = nullptr;
                        for (Element* c : formControls(*p)) {
                            const std::string type = asciiLower(c->attribute(names::type));
                            if ((c->hasTag(names::button) && (type.empty() || type == "submit")) ||
                                (c->hasTag(names::input) && (type == "submit" || type == "image"))) {
                                submitter = c;
                                break;
                            }
                        }
                        if (submitter) {
                            click(*submitter, 0, 0, 1, 0);
                        } else {
                            Ref<Event> ev(new Event(names::submit, EventInterface::SubmitEvent));
                            ev->bubbles = ev->cancelable = ev->isTrusted = true;
                            if (bindings_->dispatch(*p, *ev) && gen == generation_)
                                submitForm(*p, nullptr);
                        }
                        break;
                    }
                handled = true;
            } else if (focused_ && (linkOf(focused_.get()) || focused_->hasTag(names::button) || focused_->hasTag(names::summary))) {
                Ref<Element> f = focused_;
                click(*f, 0, 0, 1, key.modifiers);
                handled = true;
            }
        } else if (k == " " && focused_ && (focused_->hasTag(names::button) || focused_->hasTag(names::input))) {
            Ref<Element> f = focused_;
            click(*f, 0, 0, 1, key.modifiers);
            handled = true;
        } else if (focused_ && isRange(*focused_) &&
                   (k == "ArrowLeft" || k == "ArrowRight" || k == "ArrowUp" || k == "ArrowDown" || k == "PageUp" ||
                    k == "PageDown" || k == "Home" || k == "End")) {
            Ref<Element> range = focused_;
            const RangeState s = rangeState(*range);
            const double step = s.step > 0 ? s.step : (s.max - s.min) / 100;
            const double page = std::max(step, (s.max - s.min) / 10);
            const double to = k == "Home" ? s.min : k == "End" ? s.max : k == "PageUp" ? s.value + page :
                              k == "PageDown" ? s.value - page :
                              k == "ArrowRight" || k == "ArrowUp" ? s.value + step : s.value - step;
            setRange(*range, to);
            if (gen == generation_ && rangeState(*range).value != s.value)
                fireChange(*range);
            handled = true;
        } else if (focused_ && focused_->hasTag(names::select) && (k == "ArrowUp" || k == "ArrowDown")) {
            Ref<Element> select(focused_);
            const int count = int(selectOptions(*select).size());
            // (A list for many options goes on from the option that was chosen last.)
            const bool multiple = select->hasAttribute(names::multiple);
            const ElementRare* r = select->rareIfExists();
            const int now = multiple && r && r->valueDirty ? r->selectedIndex : selectedIndexOf(*select);
            const int next = std::clamp(now + (k == "ArrowDown" ? 1 : -1), 0, std::max(0, count - 1));
            if (count && next != now)
                selectInList(*select, next, false, false);
            handled = true;
        } else if (!field) {
            // The page scrolls.
            const float page = viewportHeight() * 0.875f;
            float dx = 0, dy = 0;
            if (k == "ArrowDown")
                dy = command ? 1e9f : kLineScroll;
            else if (k == "ArrowUp")
                dy = command ? -1e9f : -kLineScroll;
            else if (k == "ArrowRight")
                dx = kLineScroll;
            else if (k == "ArrowLeft")
                dx = -kLineScroll;
            else if (k == "PageDown" || (k == " " && !(key.modifiers & ModifierShift)))
                dy = page;
            else if (k == "PageUp" || k == " ")
                dy = -page;
            else if (k == "Home")
                dy = -1e9f;
            else if (k == "End")
                dy = 1e9f;
            if (dx || dy) {
                scrollBy(focused_ ? focused_.get() : hover_.get(), dx, dy);
                handled = true;
            }
        }
    }
    userGesture_ = false;
    return handled;
}

void Page::keyUp(const KeyEventInfo& key)
{
    if (!doc_ || !bindings_)
        return;
    if (Page* frame = focusedFrame())
        return frame->keyUp(key);
    Element* target = focused_ ? focused_.get() : doc_->body() ? doc_->body() : doc_->documentElement();
    if (!target)
        return;
    Ref<Event> ev(new Event(names::keyup, EventInterface::KeyboardEvent));
    ev->bubbles = ev->cancelable = ev->composed = ev->isTrusted = true;
    ev->key = DomString(key.key);
    ev->code = DomString(key.code);
    ev->keyCode = key.keyCode;
    ev->shiftKey = key.modifiers & ModifierShift;
    ev->ctrlKey = key.modifiers & ModifierControl;
    ev->altKey = key.modifiers & ModifierAlt;
    ev->metaKey = key.modifiers & ModifierMeta;
    bindings_->dispatch(*target, *ev);
    if (bindings_)
        bindings_->runMicrotasks();
}

void Page::insertText(const std::string& text)
{
    if (Page* frame = focusedFrame())
        return frame->insertText(text);
    if (Element* field = editableField())
        insertIntoField(*field, text, "insertText");
#if WEBKIT_WITH_EDITING
    else if (focused_ && editingHostOf(focused_.get()) && bindings_)
        bindings_->edit("insertText", text);
#endif
}

void Page::setViewFocused(bool focusedNow)
{
    if (viewFocused_ == focusedNow)
        return;
    viewFocused_ = focusedNow;
    caretOn_ = true;
    if (Page* frame = focusedFrame())
        frame->setViewFocused(focusedNow);
    if (bindings_)
        fireSimpleEvent(bindings_->window(), focusedNow ? "focus" : "blur");
    invalidate();
}

// ------------------------------------------------------------------------------------------ edit commands ---

std::string Page::selectedText() const
{
    Element* field = editableField();
    if (!field || !field->rareIfExists())
        return std::string();
    const ElementRare& r = *field->rareIfExists();
    const std::string value = r.value.str();
    const std::size_t from = std::min<std::size_t>(r.selectionStart, value.size());
    const std::size_t to = std::min<std::size_t>(std::max(r.selectionEnd, r.selectionStart), value.size());
    return value.substr(from, to - from);
}

#if WEBKIT_WITH_CLIPBOARD
bool Page::writeClipboard(const std::string& text)
{
    if (!view_.host || monotonicMilliseconds() - gestureTime_ > 5000)
        return false;
    view_.host->writeClipboard(text);
    return true;
}

bool Page::copyCommand(bool cut)
{
    if (!view_.host || monotonicMilliseconds() - gestureTime_ > 5000)
        return false;
    Element* field = editableField();
#if WEBKIT_WITH_SELECTION
    return clipboardCommand(cut ? "cut" : "copy", field);
#else
    if (!field || selectedText().empty() || equalsIgnoringCase(field->attribute(names::type), "password"))
        return false;
    cut ? this->cut() : copy();
    return true;
#endif
}
#endif

void Page::copy()
{
#if WEBKIT_WITH_SELECTION
    if (Page* frame = focusedFrame())
        return frame->copy();
    clipboardCommand("copy", editableField());
    return;
#endif
    const std::string text = selectedText();
    if (Element* field = editableField(); field && equalsIgnoringCase(field->attribute(names::type), "password"))
        return;
    if (!text.empty() && view_.host)
        view_.host->writeClipboard(text);
}

void Page::cut()
{
#if WEBKIT_WITH_SELECTION
    if (Page* frame = focusedFrame())
        return frame->cut();
    clipboardCommand("cut", editableField());
    return;
#endif
    copy();
    if (Element* field = editableField(); field && !selectedText().empty())
        insertIntoField(*field, std::string(), "deleteByCut");
}

bool Page::pasteEvent(Element& to, const std::string& text)
{
    // The page gets the event first: it can take the files, or cancel the insert of the text.
    if (!bindings_)
        return true;
    const Ref<Element> target(&to);
    const Ref<Event> ev(new Event(doc_->atoms().intern("paste"), EventInterface::ClipboardEvent));
    ev->bubbles = ev->cancelable = ev->composed = ev->isTrusted = true;
    ev->timeStamp = monotonicMilliseconds();
    const std::vector<WebFile> files = view_.host->readClipboardFiles();
    const std::uint64_t gen = generation_;
    userGesture_ = true;
    gestureTime_ = monotonicMilliseconds();
    const bool insert = bindings_->dispatchPaste(*target, *ev, text, files);
    userGesture_ = false;
    if (bindings_)
        bindings_->runMicrotasks();
    return gen == generation_ && insert;
}

void Page::paste()
{
    if (Page* frame = focusedFrame())
        return frame->paste();
#if WEBKIT_WITH_SELECTION
    clipboardCommand("paste", editableField());
#else
    if (!doc_ || !view_.host)
        return;
    Element* field = editableField();
    Element* to = focused_.get();
    if (!to)
        to = doc_->body() ? doc_->body() : doc_->documentElement();
    if (!to)
        return;
    const std::string text = view_.host->readClipboard();
    if (!pasteEvent(*to, text))
        return;
    if (field && field == editableField() && !text.empty())
        insertIntoField(*field, text, "insertFromPaste");
#endif
}

void Page::selectAll()
{
#if WEBKIT_WITH_SELECTION
    if (Page* frame = focusedFrame())
        return frame->selectAll();
    if (doc_ && !editableField())
        return selectAllText();
#endif
    if (Element* field = editableField()) {
        ElementRare& r = field->rare();
        r.selectionStart = 0;
        r.selectionEnd = r.caret = std::uint32_t(r.value.view().size());
        invalidate();
    }
}

namespace {

/// Where `text` is in `hay` at `from` or after it, for find and countMatches.
bool findIn(std::string_view hay, const std::string& text, bool caseSensitive, std::size_t from, std::size_t& at)
{
    if (caseSensitive) {
        at = hay.find(text, from);
        return at != std::string_view::npos;
    }
    const std::string lowerHay = asciiLower(hay), lowerText = asciiLower(text);
    at = lowerHay.find(lowerText, from);
    return at != std::string::npos;
}

/// The text nodes that find and countMatches search, in tree order: those of an element with a box.
std::vector<Node*> searchedTexts(Document& doc)
{
    std::vector<Node*> texts;
    for (Node* n = doc.firstChild(); n; n = n->traverseNext())
        if (n->isText())
            if (const Element* parent = n->parentElement(); parent && parent->box)
                texts.push_back(n);
    return texts;
}

}  // namespace

int Page::countMatches(const std::string& text, bool caseSensitive)
{
    if (!doc_ || text.empty())
        return 0;
    updateLayout();  // (the search is in the text of the boxes)
    int count = 0;
    for (Node* n : searchedTexts(*doc_)) {
        const std::string_view data = static_cast<CharacterData*>(n)->data();
        for (std::size_t at = 0; findIn(data, text, caseSensitive, at, at); ++at)
            ++count;
    }
    return count;
}

bool Page::find(const std::string& text, bool backwards, bool caseSensitive)
{
    if (!doc_ || text.empty())
        return false;
    updateLayout();
    auto matches = [&](std::string_view hay, std::size_t from, std::size_t& at) { return findIn(hay, text, caseSensitive, from, at); };
    // The text nodes in tree order, from after the last match (or before it), around once.
    const std::vector<Node*> texts = searchedTexts(*doc_);
    if (texts.empty())
        return false;
    std::size_t start = 0;
    if (findFrom_) {
        auto it = std::find(texts.begin(), texts.end(), findFrom_.get());
        if (it != texts.end())
            start = std::size_t(it - texts.begin());
    }
    for (std::size_t k = 0; k <= texts.size(); ++k) {
        const std::size_t i = backwards ? (start + texts.size() * 2 - k) % texts.size() : (start + k) % texts.size();
        const std::string_view data = static_cast<CharacterData*>(texts[i])->data();
        std::size_t at = 0;
        const bool sameNode = findFrom_.get() == texts[i] && k == 0;
        if (backwards) {
            // The last match before the previous one in this node.
            std::size_t last = std::string::npos, from = 0;
            while (matches(data, from, at) && (!sameNode || at < findOffset_)) {
                last = at;
                from = at + 1;
            }
            if (last == std::string::npos)
                continue;
            at = last;
        } else if (!matches(data, sameNode ? findOffset_ + 1 : 0, at)) {
            continue;
        }
        findFrom_ = texts[i];
        findOffset_ = at;
        scrollIntoView(*texts[i]->parentElement(), true);
        return true;
    }
    return false;
}

}  // namespace webkit
