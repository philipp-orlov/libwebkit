// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Atoms: interned names (tags, attributes, classes, ids, event types). Two atoms of the same text are the same
// pointer, so a compare is one instruction. The names the engine knows are in the static table, which lives for the
// process. A document has its own table on top of it for the names of the page: the table and every atom in it go
// when the document goes, so a long session does not collect the class names of every site it saw.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mem/arena.hpp"

namespace webkit {

struct AtomData
{
    std::uint32_t hash;
    std::uint32_t length;
    const char* chars;
};

class Atom
{
public:
    Atom() = default;
    explicit Atom(const AtomData* d) : d_(d) {}
    std::string_view view() const noexcept { return d_ ? std::string_view(d_->chars, d_->length) : std::string_view(); }
    std::string str() const { return std::string(view()); }
    bool empty() const noexcept { return !d_ || d_->length == 0; }
    explicit operator bool() const noexcept { return d_ != nullptr; }
    std::uint32_t hash() const noexcept { return d_ ? d_->hash : 0; }
    const AtomData* data() const noexcept { return d_; }
    friend bool operator==(Atom a, Atom b) noexcept { return a.d_ == b.d_; }
    friend bool operator!=(Atom a, Atom b) noexcept { return a.d_ != b.d_; }

private:
    const AtomData* d_ = nullptr;
};

std::uint32_t hashString(std::string_view s) noexcept;

class AtomTable
{
public:
    explicit AtomTable(const AtomTable* parent = nullptr);
    AtomTable(const AtomTable&) = delete;
    AtomTable& operator=(const AtomTable&) = delete;

    /// The atom of `text`, made when it does not exist yet (in the parent when the parent has it).
    Atom intern(std::string_view text);
    /// The atom of `text` lower-cased (ASCII).
    Atom internLower(std::string_view text);
    /// The atom of `text`, or a null atom when no table has it.
    Atom find(std::string_view text) const;
    std::size_t size() const noexcept { return count_; }

private:
    Atom findHere(std::string_view text, std::uint32_t hash) const;
    void insert(const AtomData* d);

    const AtomTable* parent_;
    mem::Arena arena_;
    std::vector<const AtomData*> slots_;
    std::size_t count_ = 0;
};

/// The table of the names the engine knows. Main thread.
AtomTable& staticAtoms();

// The names the engine knows: X(identifier, "text").
#define WEBKIT_NAMES(X)                                                                                                 \
    X(a, "a") X(abbr, "abbr") X(address, "address") X(applet, "applet") X(area, "area") X(article, "article")           \
    X(aside, "aside") X(audio, "audio") X(b, "b") X(base, "base") X(basefont, "basefont") X(bdi, "bdi")                \
    X(bdo, "bdo") X(bgsound, "bgsound") X(big, "big") X(blockquote, "blockquote") X(body, "body") X(br, "br")          \
    X(button, "button") X(canvas, "canvas") X(caption, "caption") X(center, "center") X(cite, "cite")                  \
    X(code, "code") X(col, "col") X(colgroup, "colgroup") X(data, "data") X(datalist, "datalist") X(dd, "dd")          \
    X(del, "del") X(details, "details") X(dfn, "dfn") X(dialog, "dialog") X(dir, "dir") X(div, "div") X(dl, "dl")      \
    X(dt, "dt") X(em, "em") X(embed, "embed") X(fieldset, "fieldset") X(figcaption, "figcaption")                       \
    X(figure, "figure") X(font, "font") X(footer, "footer") X(form, "form") X(frame, "frame")                          \
    X(frameset, "frameset") X(h1, "h1") X(h2, "h2") X(h3, "h3") X(h4, "h4") X(h5, "h5") X(h6, "h6")                    \
    X(head, "head") X(header, "header") X(hgroup, "hgroup") X(hr, "hr") X(html, "html") X(i, "i")                      \
    X(iframe, "iframe") X(img, "img") X(input, "input") X(ins, "ins") X(kbd, "kbd") X(keygen, "keygen")                \
    X(label, "label") X(legend, "legend") X(li, "li") X(link, "link") X(listing, "listing") X(main, "main")            \
    X(map, "map") X(mark, "mark") X(marquee, "marquee") X(math, "math") X(menu, "menu") X(meta, "meta")                \
    X(meter, "meter") X(nav, "nav") X(nobr, "nobr") X(noembed, "noembed") X(noframes, "noframes")                     \
    X(noscript, "noscript") X(object, "object") X(ol, "ol") X(optgroup, "optgroup") X(option, "option")                \
    X(output, "output") X(p, "p") X(param, "param") X(picture, "picture") X(plaintext, "plaintext") X(pre, "pre")      \
    X(progress, "progress") X(q, "q") X(rp, "rp") X(rt, "rt") X(ruby, "ruby") X(s, "s") X(samp, "samp")                \
    X(script, "script") X(search, "search") X(section, "section") X(select, "select") X(slot, "slot")                  \
    X(small, "small") X(source, "source") X(span, "span") X(strike, "strike") X(strong, "strong")                     \
    X(style, "style") X(sub, "sub") X(summary, "summary") X(sup, "sup") X(svg, "svg") X(table, "table")                \
    X(tbody, "tbody") X(td, "td") X(template_, "template") X(textarea, "textarea") X(tfoot, "tfoot") X(th, "th")       \
    X(thead, "thead") X(time, "time") X(title, "title") X(tr, "tr") X(track, "track") X(tt, "tt") X(u, "u")            \
    X(ul, "ul") X(var, "var") X(video, "video") X(wbr, "wbr") X(xmp, "xmp")                                           \
    /* attributes */                                                                                                   \
    X(id, "id") X(class_, "class") X(style_attr, "style") X(href, "href") X(src, "src") X(alt, "alt")                  \
    X(type, "type") X(name, "name") X(value, "value") X(rel, "rel") X(media, "media") X(charset, "charset")            \
    X(as, "as") X(poster, "poster") X(srcdoc, "srcdoc")                                                                \
    X(muted, "muted") X(autoplay, "autoplay") X(loop, "loop") X(controls, "controls") X(preload, "preload")            \
    X(content, "content") X(http_equiv, "http-equiv") X(width, "width") X(height, "height") X(align, "align")          \
    X(valign, "valign") X(bgcolor, "bgcolor") X(color, "color") X(face, "face") X(size, "size") X(border, "border")    \
    X(cellpadding, "cellpadding") X(cellspacing, "cellspacing") X(colspan, "colspan") X(rowspan, "rowspan")             \
    X(target, "target") X(action, "action") X(method, "method") X(enctype, "enctype") X(checked, "checked")            \
    X(disabled, "disabled") X(selected, "selected") X(multiple, "multiple") X(readonly, "readonly")                    \
    X(placeholder, "placeholder") X(hidden, "hidden") X(async, "async") X(defer, "defer") X(nomodule, "nomodule")      \
    X(srcset, "srcset") X(sizes, "sizes") X(lang, "lang") X(dir_attr, "dir") X(tabindex, "tabindex")                   \
    X(for_, "for") X(start, "start") X(reversed, "reversed") X(open, "open") X(maxlength, "maxlength")                 \
    X(nowrap, "nowrap") X(clear_attr, "clear") X(part_attr, "part") X(exportparts, "exportparts") X(text, "text") X(link_attr, "link") X(vlink, "vlink") X(background, "background")             \
    X(contenteditable, "contenteditable") X(loading, "loading") X(crossorigin, "crossorigin")                         \
    X(integrity, "integrity") X(cols, "cols") X(rows, "rows") X(label_attr, "label") X(autofocus, "autofocus") X(popover, "popover") X(allowfullscreen, "allowfullscreen") \
    X(download, "download") X(max_attr, "max") X(min_attr, "min") X(step_attr, "step")      \
    X(pattern, "pattern") X(required, "required") X(autocomplete, "autocomplete") X(xmlns, "xmlns") X(viewBox, "viewBox") X(fill, "fill") X(d, "d")                          \
    /* event types */                                                                                                  \
    X(click, "click") X(dblclick, "dblclick") X(mousedown, "mousedown") X(mouseup, "mouseup")                         \
    X(mousemove, "mousemove") X(mouseover, "mouseover") X(mouseout, "mouseout") X(mouseenter, "mouseenter")           \
    X(mouseleave, "mouseleave") X(pointerdown, "pointerdown") X(pointerup, "pointerup")                                \
    X(pointermove, "pointermove") X(wheel, "wheel") X(keydown, "keydown") X(keyup, "keyup")                           \
    X(keypress, "keypress") X(input_event, "input") X(change, "change") X(submit, "submit") X(focus, "focus")          \
    X(blur, "blur") X(focusin, "focusin") X(focusout, "focusout") X(load, "load") X(error, "error")                    \
    X(DOMContentLoaded, "DOMContentLoaded") X(readystatechange, "readystatechange") X(resize, "resize")               \
    X(scroll, "scroll") X(hashchange, "hashchange") X(popstate, "popstate") X(beforeunload, "beforeunload")            \
    X(unload, "unload") X(pagehide, "pagehide") X(pageshow, "pageshow") X(message, "message")                         \
    X(contextmenu, "contextmenu") X(toggle, "toggle") X(abort, "abort") X(visibilitychange, "visibilitychange")      \
    X(touchstart, "touchstart") X(touchend, "touchend") X(storage, "storage") X(selectionchange, "selectionchange")    \
    X(transitionend, "transitionend") X(animationend, "animationend") X(reset, "reset") X(select_event, "select")

namespace names {
#define WEBKIT_DECLARE_NAME(id, text) extern Atom id;
WEBKIT_NAMES(WEBKIT_DECLARE_NAME)
#undef WEBKIT_DECLARE_NAME
}  // namespace names

}  // namespace webkit
