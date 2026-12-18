// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// CSS animations and transitions. The style resolver gives each new style to animate(), which starts and stops the
// effects of the element and changes the style to the values of the current time. The page calls tick() for each
// frame: it gives the elements whose style to compute again and the events to send.
#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "dom/document.hpp"
#include "style/resolver.hpp"

namespace webkit {

class Animations final : public StyleAnimator
{
public:
    struct Event
    {
        Ref<Element> target;
        const char* type;   ///< animationstart, transitionend, ...
        bool transition;    ///< a TransitionEvent (name: the property), else an AnimationEvent (name: the animation)
        std::string name;
        double elapsed;     ///< seconds
    };

    Animations();
    ~Animations() override;

    void animate(Element& element, ComputedStyle& style, mem::Arena& arena, const KeyframeSource& keyframes) override;

    /// The time of the style passes that follow (ms).
    void setNow(double now) { now_ = now; }
    /// Advance to `now`: the elements whose style changes, and the events of the effects that started or ended.
    void tick(double now, std::vector<Ref<Element>>& restyle, std::vector<Event>& events);
    /// True while an effect runs or an event waits: the page needs a frame.
    bool active() const { return active_ || !pending_.empty(); }
    void clear();

    struct State;

private:
    std::unordered_map<const Element*, std::unique_ptr<State>> states_;
    std::vector<Event> pending_;  ///< the events of effects that a style pass started
    double now_ = 0;
    bool active_ = false;
};

}  // namespace webkit
