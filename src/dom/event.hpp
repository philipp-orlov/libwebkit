// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Events and their dispatch (capture, target, bubble) as the DOM standard defines them. Listeners are script
// functions; the page gives dispatch an invoker that calls them.
#pragma once

#include <cstdint>

#include "dom/node.hpp"

namespace webkit {

enum class EventInterface : std::uint8_t
{
    Event,
    UIEvent,
    MouseEvent,
    PointerEvent,
    WheelEvent,
    KeyboardEvent,
    FocusEvent,
    InputEvent,
    CustomEvent,
    ErrorEvent,
    MessageEvent,
    HashChangeEvent,
    PopStateEvent,
    ProgressEvent,
    PageTransitionEvent,
    SubmitEvent,
    StorageEvent,
    PromiseRejectionEvent,
    TransitionEvent,
    AnimationEvent,
    ToggleEvent,
    CompositionEvent,
    DragEvent,
    ClipboardEvent,
};

enum EventPhase : std::uint8_t
{
    PhaseNone = 0,
    PhaseCapturing = 1,
    PhaseAtTarget = 2,
    PhaseBubbling = 3,
};

struct Event
{
    static void* operator new(std::size_t bytes) { return domAllocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) { domFree(p, bytes); }

    Event(Atom type, EventInterface iface = EventInterface::Event) : type(type), iface(iface) {}
    void ref() { ++refs; }
    void deref()
    {
        if (--refs == 0)
            delete this;
    }

    Atom type;
    EventInterface iface;
    bool bubbles = false;
    bool cancelable = false;
    bool composed = false;
    bool isTrusted = false;
    bool defaultPrevented = false;
    bool stopped = false;
    bool stoppedImmediately = false;
    bool dispatching = false;
    bool inPassiveListener = false;
    EventPhase phase = PhaseNone;
    double timeStamp = 0;
    Ref<EventTarget> target;  ///< during dispatch, as the listeners of the step see it (a host for its shadow tree)
    Ref<EventTarget> currentTarget;
    Ref<EventTarget> pathTarget;  ///< during dispatch: where the path starts
    Ref<EventTarget> relatedTarget;

    // UIEvent, MouseEvent, WheelEvent.
    int detail = 0;
    double clientX = 0, clientY = 0, screenX = 0, screenY = 0, pageX = 0, pageY = 0, offsetX = 0, offsetY = 0;
    double movementX = 0, movementY = 0;
    int button = 0;
    int buttons = 0;
    bool ctrlKey = false, shiftKey = false, altKey = false, metaKey = false;
    double deltaX = 0, deltaY = 0, deltaZ = 0;
    int deltaMode = 0;
    int pointerId = 1;
    // KeyboardEvent.
    DomString key;
    DomString code;
    int keyCode = 0;
    int charCode = 0;
    int location = 0;
    bool repeat = false;
    bool isComposing = false;
    // InputEvent, MessageEvent.origin, ErrorEvent.message, HashChangeEvent URLs, StorageEvent key.
    DomString data;
    DomString inputType;
    DomString message;
    DomString filename;
    DomString oldURL;
    DomString newURL;
    int lineno = 0;
    int colno = 0;
    bool persisted = false;
    bool lengthComputable = false;
    double loaded = 0, total = 0;

    // A script value carried by the event (CustomEvent.detail, PopStateEvent.state, MessageEvent.data,
    // ErrorEvent.error, PromiseRejectionEvent.reason, DragEvent.dataTransfer, ClipboardEvent.clipboardData), held by the event's wrapper.
    const void* payload = nullptr;
    std::uint8_t payloadType = 0;
    std::uint32_t payloadPlace = 0;
    bool hasPayload = false;

    const void* wrapper = nullptr;
    std::uint32_t refs = 0;
};

/// Calls one listener. The page implements it with its script context.
class ListenerInvoker
{
public:
    virtual ~ListenerInvoker() = default;
    virtual void invoke(EventTarget& currentTarget, Event& event, Listener& listener) = 0;
    /// Release the script value of a listener that is gone (its hold on the target's wrapper).
    virtual void releaseListener(EventTarget& target, Listener& listener) = 0;
};

/// Dispatch `event` to `target`. Returns false when a listener called preventDefault.
bool dispatchEvent(EventTarget& target, Event& event, ListenerInvoker* invoker);

/// True while some dispatch runs: removed listeners are only marked then, and compacted later.
bool dispatching();
void compactListeners(EventTarget& target);

double monotonicMilliseconds();

}  // namespace webkit
