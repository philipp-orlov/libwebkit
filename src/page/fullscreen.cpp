// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Fullscreen API: an element covers the viewport (in the top layer) after a click of the user. In a frame with
// allowfullscreen, the element of the frame in each page above is full screen too. The UI delegate puts the window in
// full screen; Escape and WebView::exitFullscreen() end it.

#include "page/page.hpp"

namespace webkit {

Page& Page::topPage()
{
    Page* p = this;
    while (p->parent_)
        p = p->parent_;
    return *p;
}

bool Page::fullscreenEnabled()
{
    for (Page* p = this; p->parent_; p = p->parent_)
        if (!p->owner_ || !p->owner_->hasAttribute(names::allowfullscreen))
            return false;
    return true;
}

bool Page::requestFullscreen(Element& element)
{
    if (!doc_ || !userGesture_ || !element.isConnected() || &element.document() != doc_.get() || !fullscreenEnabled())
        return false;
    // One chain of full screen elements: this element, and the element of each frame above.
    Page& top = topPage();
    std::vector<std::pair<Page*, Element*>> chain;
    Element* e = &element;
    for (Page* p = this; p; e = p->owner_, p = p->parent_)
        chain.emplace_back(p, e);
    std::function<void(Page&)> clearOthers = [&](Page& p) {
        bool inChain = false;
        for (const auto& [cp, ce] : chain)
            inChain = inChain || cp == &p;
        if (!inChain)
            p.setFullscreen(nullptr);
        for (Frame& f : p.frames_)
            if (f.page)
                clearOthers(*f.page);
    };
    clearOthers(top);
    for (const auto& [p, el] : chain)
        p->setFullscreen(el);
    top.updateFullscreenShown();
    return true;
}

void Page::exitFullscreen()
{
    Page& top = topPage();
    top.clearFullscreen();
    top.updateFullscreenShown();
}

void Page::clearFullscreen()
{
    setFullscreen(nullptr);
    for (Frame& f : frames_)
        if (f.page)
            f.page->clearFullscreen();
}

void Page::setFullscreen(Element* element)
{
    if (fullscreen_.get() == element)
        return;
    // The change event goes to the element that ends, then to the one that begins (to the document when the element
    // left it); it bubbles to the document.
    std::vector<Ref<Element>> targets;
    if (fullscreen_) {
        fullscreen_->setState(StateFullscreen, false);
        targets.push_back(fullscreen_);
    }
    fullscreen_ = element;
    if (element) {
        element->setState(StateFullscreen, true);
        targets.push_back(Ref<Element>(element));
    }
    auto alive = alive_;
    const std::uint64_t gen = generation_;
    platform_.runLoop().post([this, alive, gen, targets] {
        if (!*alive || gen != generation_ || !bindings_ || !doc_)
            return;
        for (const Ref<Element>& t : targets) {
            EventTarget& target = t->isConnected() && &t->document() == doc_.get() ? static_cast<EventTarget&>(*t) : *doc_;
            fireSimpleEvent(target, "fullscreenchange", true);
            fireSimpleEvent(target, "webkitfullscreenchange", true);
        }
    });
}

void Page::updateFullscreenShown()
{
    const bool shown = fullscreen_.get() != nullptr;
    if (shown == fullscreenShown_)
        return;
    fullscreenShown_ = shown;
    if (view_.uiDelegate)
        view_.uiDelegate->fullscreenChanged(view_, shown);
}

}  // namespace webkit
