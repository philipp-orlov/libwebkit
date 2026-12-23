// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The keys of an editing host (WEBKIT_WITH_EDITING): the caret moves here; js/editing.js changes the content.

#include "base/string.hpp"
#include "page/page.hpp"

namespace webkit {

bool Page::editHostKey(const KeyEventInfo& key)
{
    const bool shift = key.modifiers & ModifierShift, meta = key.modifiers & ModifierMeta;
    const bool alt = key.modifiers & ModifierAlt, control = key.modifiers & ModifierControl;
#ifdef _WIN32
    // (Control with Alt is AltGr, which types.)
    const bool command = control && !alt, wordKey = command, lineKey = false, textKey = command;
#else
    const bool command = meta || control, wordKey = alt, lineKey = meta, textKey = meta;
#endif
    const std::string& k = key.key;
    const auto move = [&](CaretUnit unit, bool forward) {
        const SelectionPoint anchor = selectionAnchor_;
        SelectionPoint start, end, to;
        // (An arrow key with a selection goes to its side.)
        if (!shift && unit == CaretUnit::Character && selectionRange(start, end))
            to = forward ? end : start;
        else
            to = moveCaret(selectionFocus_, unit, forward);
        extendSelection(shift ? anchor : to, to, unit == CaretUnit::Line);
        revealCaret();
        return true;
    };
    if (k == "ArrowLeft" || k == "ArrowRight")
        return move(lineKey ? CaretUnit::LineEdge : wordKey ? CaretUnit::Word : CaretUnit::Character, k == "ArrowRight");
    if (k == "ArrowUp" || k == "ArrowDown")
        return move(lineKey ? CaretUnit::All : CaretUnit::Line, k == "ArrowDown");
    if (k == "Home" || k == "End")
        return move(textKey ? CaretUnit::All : CaretUnit::LineEdge, k == "End");
    if (k == "Backspace" || k == "Delete") {
        const bool forward = k == "Delete";
        bindings_->edit(lineKey   ? (forward ? "deleteSoftLineForward" : "deleteSoftLineBackward")
                        : wordKey ? (forward ? "deleteWordForward" : "deleteWordBackward")
                                  : (forward ? "deleteContentForward" : "deleteContentBackward"));
        return true;
    }
    if (k == "Enter") {
        bindings_->edit(shift ? "insertLineBreak" : "insertParagraph");
        return true;
    }
    if (command) {
        const std::string l = asciiLower(k);
        const char* name = l == "b" ? "bold" : l == "i" ? "italic" : l == "u" ? "underline" : l == "z" ? (shift ? "redo" : "undo") : l == "y" ? "redo" : nullptr;
        if (!name)
            return false;  // (copy, cut, paste and select all are commands of the view)
        bindings_->edit(name);
        return true;
    }
    if (!key.text.empty() && std::uint8_t(key.text[0]) >= 0x20 && key.text[0] != 0x7F) {
        bindings_->edit("insertText", key.text);
        return true;
    }
    return false;
}

}  // namespace webkit
