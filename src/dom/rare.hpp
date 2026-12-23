// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The side data of elements that need it. Most elements have none, so it is not in Element itself.
#pragma once

#include <memory>
#include <vector>

#include "dom/node.hpp"

namespace webkit {

namespace css {
struct StyleSheet;
}
namespace platform {
class Image;
}
struct ImageResource;
struct WebFile;

struct ElementRare
{
    // Scrolling of an element with overflow other than visible.
    float scrollLeft = 0;
    float scrollTop = 0;
    /// overflow: auto with scroll bars that take room: the bars the last layout found necessary (1: the vertical bar,
    /// 2: the horizontal bar). The next layout gives them room from the start.
    std::uint8_t barRoom = 0;

    // Form controls: the value a user typed (input, textarea), the checked state, the selection, the caret.
    DomString value;
    bool valueDirty = false;    ///< the value is no longer the default (the attribute or the text)
    bool checked = false;
    bool checkedDirty = false;
    int selectedIndex = -1;     ///< select
    std::uint32_t caret = 0;    ///< in bytes of `value`
    std::uint32_t selectionStart = 0;
    std::uint32_t selectionEnd = 0;
    const ComputedStyle* placeholderStyle = nullptr;  ///< the ::placeholder style, when a rule matches
    const ComputedStyle* thumbStyle = nullptr;        ///< the ::-webkit-slider-thumb style, when a rule matches
    const ComputedStyle* trackStyle = nullptr;        ///< the ::-webkit-slider-runnable-track style, when a rule matches
    /// The styles of ::-webkit-scrollbar, its -thumb, its -track and its -corner, when a rule matches.
    const ComputedStyle* barStyle = nullptr;
    const ComputedStyle* barThumbStyle = nullptr;
    const ComputedStyle* barTrackStyle = nullptr;
    const ComputedStyle* barCornerStyle = nullptr;

    /// <input type=file>: the files that the user chose, or a script set; null: none.
    std::shared_ptr<const std::vector<WebFile>> files;

    // <video>: the frame to draw (null: its poster), and the size of the video when it is known.
    std::shared_ptr<platform::Image> videoFrame;
    int videoWidth = 0;
    int videoHeight = 0;

    // <template>: the contents, not in the tree.
    Ref<DocumentFragment> templateContent;

    // A shadow host: its shadow root.
    Ref<DocumentFragment> shadowRoot;

    // <slot>: the nodes it showed at its last slotchange check (only compared, never followed).
    std::vector<const Node*> slotted;

    // <style> and <link rel=stylesheet>: the sheet. <img>: the picture. Owned by the page's loaders as well.
    std::shared_ptr<css::StyleSheet> sheet;
    /// <style>: its rules as a script changed them (insertRule, deleteRule), out of the DOM, and the text they come
    /// from: the style pass reads them while the element's text is still that one.
    bool sheetEdited = false;
    std::string editedSheet, editedFrom;
    std::shared_ptr<ImageResource> image;
    float imageDensity = 1;  ///< image pixels per CSS px (the x descriptor of the srcset candidate)
    std::uint64_t accessibilityId = 0;  ///< its item in the accessibility tree (0: none yet)

    // <script>
    bool scriptStarted = false;
    bool parserInserted = false;
};

/// An <option> of a select with `multiple` is selected: as the user or a script last set it (`checked` holds it),
/// else by its attribute. (A select for one option keeps the index of its option, ElementRare::selectedIndex.)
inline bool optionSelected(const Element& option)
{
    const ElementRare* r = option.rareIfExists();
    return r && r->checkedDirty ? r->checked : option.hasAttribute(names::selected);
}

inline void setOptionSelected(Element& option, bool on)
{
    ElementRare& r = option.rare();
    r.checked = on;
    r.checkedDirty = true;
}

}  // namespace webkit
