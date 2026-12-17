// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "dom/event.hpp"

#include <chrono>
#include <vector>

#include "dom/document.hpp"

namespace webkit {

namespace {

int g_dispatchDepth = 0;

void invokeListeners(EventTarget& current, Event& event, ListenerInvoker* invoker, EventPhase phase)
{
    if (!current.hasListeners() || !invoker)
        return;
    event.currentTarget = &current;
    event.phase = phase;
    // Listeners added during this dispatch do not run in it.
    const std::uint32_t count = current.listeners().size();
    for (std::uint32_t k = 0; k < count && k < current.listeners().size(); ++k) {
        Listener& l = current.listeners()[k];
        if (l.removed || l.type != event.type)
            continue;
        if (phase == PhaseCapturing && !l.capture)
            continue;
        if (phase == PhaseBubbling && l.capture)
            continue;
        Listener copy = l;
        if (l.once)
            l.removed = true;  // before the call, so a nested dispatch does not call it again
        event.inPassiveListener = copy.passive;
        invoker->invoke(current, event, copy);
        event.inPassiveListener = false;
        if (copy.once)
            invoker->releaseListener(current, copy);
        if (event.stoppedImmediately)
            break;
    }
}

}  // namespace

bool dispatching() { return g_dispatchDepth > 0; }

void compactListeners(EventTarget& target)
{
    if (g_dispatchDepth > 0 || !target.hasListeners())
        return;
    HVec<Listener>& list = target.listeners();
    for (std::uint32_t k = list.size(); k-- > 0;)
        if (list[k].removed)
            list.erase(k);
}

double monotonicMilliseconds()
{
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

bool dispatchEvent(EventTarget& target, Event& event, ListenerInvoker* invoker)
{
    Ref<Event> keepEvent(&event);
    event.dispatching = true;
    event.target = &target;
    if (event.timeStamp == 0)
        event.timeStamp = monotonicMilliseconds();
    // The path, from the target up.
    std::vector<Ref<EventTarget>> path;
    path.emplace_back(&target);
    for (EventTarget* t = target.eventParent(event); t; t = t->eventParent(event)) {
        // Load events of elements stop at the document.
        if (event.type == names::load && !t->asNode() && target.asNode() && !target.asNode()->isDocument())
            break;
        path.emplace_back(t);
    }
    // The target each step sees: out of a shadow tree, its nodes hide behind the host.
    std::vector<EventTarget*> seen(path.size());
    EventTarget* visible = &target;
    for (std::size_t k = 0; k < path.size(); ++k) {
        Node* from = k ? path[k - 1]->asNode() : nullptr;
        if (from && from->isShadowRoot() && path[k].get() == static_cast<DocumentFragment*>(from)->host())
            if (Node* v = visible->asNode(); v && v->root() == from)
                visible = path[k].get();
        seen[k] = visible;
    }
    event.pathTarget = &target;
    ++g_dispatchDepth;
    for (std::size_t k = path.size(); k-- > 1 && !event.stopped;) {
        event.target = seen[k];
        invokeListeners(*path[k], event, invoker, PhaseCapturing);
    }
    event.target = seen[0];
    if (!event.stopped)
        invokeListeners(*path[0], event, invoker, PhaseAtTarget);
    if (event.bubbles)
        for (std::size_t k = 1; k < path.size() && !event.stopped; ++k) {
            event.target = seen[k];
            invokeListeners(*path[k], event, invoker, PhaseBubbling);
        }
    --g_dispatchDepth;
    event.target = &target;
    event.pathTarget.reset();
    if (g_dispatchDepth == 0)
        for (auto& t : path)
            compactListeners(*t);
    event.phase = PhaseNone;
    event.currentTarget.reset();
    event.dispatching = false;
    event.stopped = false;
    event.stoppedImmediately = false;
    return !event.defaultPrevented;
}

}  // namespace webkit
