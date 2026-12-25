// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "css/parser.hpp"
#include "dom/document.hpp"
#include "dom/selector_query.hpp"
#include "html/parser.hpp"
#include "style/resolver.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

struct Page
{
    Ref<Document> doc{new Document()};
    std::vector<std::shared_ptr<css::StyleSheet>> sheets;
    mem::Arena arena;

    explicit Page(const std::string& html, const std::string& css = std::string(), float width = 800)
    {
        registerStyleValidator();
        HtmlParser parser(*doc, false);
        parser.append(html);
        parser.finish();
        while (!parser.done())
            parser.run();
        if (!css.empty())
            sheets.push_back(css::parseStyleSheet(css, Url::parse("http://h/"), doc->atoms()));
        StyleEnvironment env;
        env.media.width = width;
        StyleResolver(*doc, env, arena, sheets).resolveDocument();
    }

    std::string value(const char* selector, const char* property)
    {
        Element* e = nullptr;
        querySelector(*doc, selector, e);
        if (!e || !e->style)
            return "(no style)";
        return computedValue(*e->style, property);
    }
};

}  // namespace

int main()
{
    {
        // A function or a block that does not close at the end of the sheet: the parser reads no token after the last
        // one (found by fuzz_css; AddressSanitizer sees it, tests/data/regress/css).
        for (const char* css : {"p{color:rgb(1", "p{color:red;margin:f([", "@import f(", "@media (x{p{a:b(", "p{a{b:c(", "@import url(a) f(x",
                                "@keyframes k{from{a:f(", "@property --x{syntax:f(", "@font-face{src:url(x) f("}) {
            Page p("<p>x</p>", css);
            CHECK_EQ(p.value("p", "display"), "block");
        }
        // Deep nesting (found by fuzz_css: a stack overflow): selectors in :is() and rules in rules have a depth limit, and
        // a nested selector that "&" makes too long is dropped.
        std::string deepSelector, deepRules, wideNesting = "b{";
        for (int i = 0; i < 3000; ++i) {
            deepSelector += ":is(";
            deepRules += "a{";
        }
        deepSelector += "p";
        for (int i = 0; i < 3000; ++i)
            deepSelector += ")";
        for (int i = 0; i < 8; ++i)
            wideNesting += "&&&&&&&&&&&&&&&&&&&&{";
        for (const std::string& css : {deepSelector + "{color:red}", deepRules + "p{color:red}", wideNesting + "p{color:red}"}) {
            Page p("<p>x</p>", css);
            CHECK_EQ(p.value("p", "color"), "rgb(0, 0, 0)");
        }
        Page shallow("<p>x</p>", ":is(:is(:is(p))){color:red}");
        CHECK_EQ(shallow.value("p", "color"), "rgb(255, 0, 0)");
    }
    {
        Page p("<h1>T</h1><p>x</p><a href=/>l</a><b>b</b><div hidden>h</div><pre>p</pre>");
        CHECK_EQ(p.value("h1", "font-size"), "32px");
        CHECK_EQ(p.value("h1", "font-weight"), "700");
        CHECK_EQ(p.value("h1", "display"), "block");
        CHECK_EQ(p.value("p", "margin-top"), "16px");
        CHECK_EQ(p.value("body", "margin-left"), "8px");
        CHECK_EQ(p.value("a", "color"), "rgb(0, 0, 238)");
        CHECK_EQ(p.value("a", "text-decoration-line"), "underline");
        CHECK_EQ(p.value("b", "font-weight"), "700");
        CHECK_EQ(p.value("div", "display"), "none");
        CHECK_EQ(p.value("pre", "white-space"), "pre");
        CHECK_EQ(p.value("pre", "font-family"), "monospace");
    }
    {
        // Custom properties through a chain of elements: overrides, "initial", var() of inherited values, and a
        // chain deeper than 16 tables, which is merged.
        std::string html = "<div id=r>";
        for (int i = 0; i < 20; ++i)
            html += "<div class=n" + std::to_string(i) + ">";
        html += "<p id=leaf></p>";
        for (int i = 0; i < 20; ++i)
            html += "</div>";
        html += "<p id=near></p></div>";
        std::string css = "#r { --a: 1px; --b: 2px; --c: 3px } .n0 { --b: 20px; --d: var(--a) } .n1 { --c: initial } "
                          "#near { width: var(--b) }";
        for (int i = 2; i < 20; ++i)
            css += " .n" + std::to_string(i) + " { --x" + std::to_string(i) + ": " + std::to_string(i) + "px }";
        css += " #leaf { width: var(--b); height: var(--c, 7px); margin-left: var(--d); margin-right: var(--x5) }";
        Page p(html, css);
        CHECK_EQ(p.value("#leaf", "width"), "20px");
        CHECK_EQ(p.value("#leaf", "height"), "7px");
        CHECK_EQ(p.value("#leaf", "margin-left"), "1px");
        CHECK_EQ(p.value("#leaf", "margin-right"), "5px");
        CHECK_EQ(p.value("#leaf", "--a"), "1px");
        CHECK_EQ(p.value("#leaf", "--c"), "");
        CHECK_EQ(p.value("#leaf", "--x19"), "19px");
        CHECK_EQ(p.value("#near", "width"), "2px");
        CHECK_EQ(p.value("#near", "--c"), "3px");
    }
    {
        // Selectors with ancestors (the style pass filters rules by the ids, classes and tags of the ancestors): child
        // and sibling combinators, and rules that must not match.
        Page p("<div class=Foo id=X><section><p class=b id=p1></p></section></div><div class=s></div>"
               "<div class=t><p class=u id=p2></p></div><div class=a><p class=c id=p3></p></div><p class=c id=p4></p>",
               ".Foo .b { width: 1px } #X section > .b { height: 2px } .s + .t .u { width: 3px } .a > .c { width: 4px } "
               ".zz .c { height: 5px } div > .c { margin-left: 6px } .t > .c { margin-right: 7px }");
        CHECK_EQ(p.value("#p1", "width"), "1px");
        CHECK_EQ(p.value("#p1", "height"), "2px");
        CHECK_EQ(p.value("#p2", "width"), "3px");
        CHECK_EQ(p.value("#p3", "width"), "4px");
        CHECK_EQ(p.value("#p3", "height"), "auto");
        CHECK_EQ(p.value("#p3", "margin-left"), "6px");
        CHECK_EQ(p.value("#p3", "margin-right"), "0px");
        CHECK_EQ(p.value("#p4", "width"), "auto");
        CHECK_EQ(p.value("#p4", "margin-left"), "0px");
    }
    {
        // Custom properties of one element that refer to each other, in any order; a cycle has no value.
        Page p("<div id=a></div>", "#a { --x: var(--y); --y: var(--z); --z: 5px; width: var(--x); --p: var(--q); "
                                    "--q: var(--p); height: var(--p, 9px) }");
        CHECK_EQ(p.value("#a", "--x"), "5px");
        CHECK_EQ(p.value("#a", "width"), "5px");
        CHECK_EQ(p.value("#a", "height"), "9px");
    }
    {
        // A generic family name in quotes is the name of a font: it keeps its quotes.
        Page p("<div id=a style=\"font-family: 'sans-serif', 'My Font', serif\"></div>");
        CHECK_EQ(p.value("#a", "font-family"), "\"sans-serif\", My Font, serif");
    }
    {
        // Each property of a cycle has no value, also when its own reference has a fallback; a property that refers to
        // one of them from outside the cycle uses its fallback.
        Page p("<div id=a><div id=b></div></div>",
               "body { --m: 2px } #a { --m: var(--m, 8px); --x: var(--y, 3px); --y: var(--x, 4px); --o: var(--x, 6px); "
               "width: var(--x, 50px); height: var(--o) } #b { width: var(--m, 90px) }");
        CHECK_EQ(p.value("#a", "--m"), "");
        CHECK_EQ(p.value("#a", "width"), "50px");
        CHECK_EQ(p.value("#a", "height"), "6px");
        CHECK_EQ(p.value("#b", "width"), "90px");
    }
    {
        // list-style: "none" is both the type and the image.
        Page p("<ul id=a><li id=b></ul><ul id=c><li></ul><ul id=d></ul>",
               "ul { list-style-image: url(b.png) } #a { list-style: none } #c { list-style: square inside } "
               "#d { list-style: circle url(x.png) }");
        CHECK_EQ(p.value("#b", "list-style-type"), "none");
        CHECK_EQ(p.value("#b", "list-style-image"), "none");
        CHECK_EQ(p.value("#c", "list-style-type"), "square");
        CHECK_EQ(p.value("#c", "list-style-position"), "inside");
        CHECK_EQ(p.value("#d", "list-style-type"), "circle");
        CHECK(p.value("#d", "list-style-image").find("x.png") != std::string::npos);
    }
    {
        // mask-image, and the shorthands that stand for it; it is not inherited.
        Page p("<div id=a><i id=b></i></div><p id=c></p><p id=d></p><p id=e></p><p id=f></p><p id=g></p><p id=h></p>",
               "#a { -webkit-mask-image: url(x.svg) } #c { mask: url(y.svg) no-repeat center / contain } "
               "#d { mask-image: none } #e { -webkit-mask: linear-gradient(red, blue); background-image: linear-gradient(red, blue) } "
               "#f { -webkit-mask: linear-gradient(#000 0 0) content-box, linear-gradient(#000 0 0); -webkit-mask-composite: xor } "
               "#g { mask: url(y.svg) padding-box border-box subtract } "
               "#h { mask-image: url(x.svg), url(y.svg); mask-clip: no-clip; mask-composite: intersect, add }");
        CHECK(p.value("#a", "mask-image").find("x.svg") != std::string::npos);
        CHECK_EQ(p.value("#b", "mask-image"), "none");
        CHECK(p.value("#c", "mask-image").find("y.svg") != std::string::npos);
        CHECK_EQ(p.value("#d", "mask-image"), "none");
        CHECK_EQ(p.value("#e", "mask-image"), p.value("#e", "background-image"));
        // The box of each layer and how it goes onto the layers under it (-webkit-mask-composite: xor is exclude).
        CHECK_EQ(p.value("#f", "mask-clip"), "content-box, border-box");
        CHECK_EQ(p.value("#f", "mask-origin"), "content-box, border-box");
        CHECK_EQ(p.value("#f", "mask-composite"), "exclude, exclude");
        CHECK_EQ(p.value("#g", "mask-origin"), "padding-box");
        CHECK_EQ(p.value("#g", "mask-clip"), "border-box");
        CHECK_EQ(p.value("#g", "mask-composite"), "subtract");
        CHECK_EQ(p.value("#h", "mask-clip"), "no-clip, no-clip");
        CHECK_EQ(p.value("#h", "mask-composite"), "intersect, add");
        CHECK_EQ(p.value("#b", "mask-composite"), "add");
    }
    {
        // Cell borders: only of a table whose border is not zero, and not of the tables in its cells.
        Page p("<!doctype html><table border=1><tr><td id=a><table border=0><tr><td id=b></table></table>"
               "<table border=0><tr><td id=c></table>");
        CHECK_EQ(p.value("#a", "border-top-style"), "inset");
        CHECK_EQ(p.value("#b", "border-top-style"), "none");
        CHECK_EQ(p.value("#c", "border-top-style"), "none");
    }
    {
        // In quirks mode a table does not inherit text-align and the font size; in standards mode it does.
        Page q("<center style='font-size:20px'><table><tr><td id=t>x</table></center>");
        CHECK(q.doc->quirksMode);
        CHECK_EQ(q.value("#t", "text-align"), "start");
        CHECK_EQ(q.value("#t", "font-size"), "16px");
        Page s("<!doctype html><center style='font-size:20px'><table><tr><td id=t>x</table></center>");
        CHECK(!s.doc->quirksMode);
        CHECK(s.value("#t", "text-align") != "start");
        CHECK_EQ(s.value("#t", "font-size"), "20px");
        // In quirks mode ids and classes match in any case, also those of ancestors; in standards mode they do not.
        const char* css = ".foo { width: 1px } #BAR { height: 2px } .OUT .in { margin-left: 3px }";
        Page qc("<div class=Foo id=bar><p class=in id=p></p></div><div class=out><p class=in id=p2></p></div>", css);
        CHECK_EQ(qc.value("#bar", "width"), "1px");
        CHECK_EQ(qc.value("#bar", "height"), "2px");
        CHECK_EQ(qc.value("#p2", "margin-left"), "3px");
        Page sc("<!doctype html><div class=Foo id=bar></div><div class=out><p class=in id=p2></p></div>", css);
        CHECK_EQ(sc.value("#bar", "width"), "auto");
        CHECK_EQ(sc.value("#bar", "height"), "auto");
        CHECK_EQ(sc.value("#p2", "margin-left"), "0px");
    }
    {
        Page p("<div id=a class=c><span>s</span><em style='color: green !important'>e</em></div>",
               "div { color: red; padding: 1px 2px 3px; border: 2px solid } "
               "#a { color: blue } .c { color: yellow !important } "
               "span { font-size: 2em; line-height: 1.5; margin: 0 auto } "
               "em { color: red !important; }");
        CHECK_EQ(p.value("div", "color"), "rgb(255, 255, 0)");
        CHECK_EQ(p.value("div", "padding-left"), "2px");
        CHECK_EQ(p.value("div", "padding-bottom"), "3px");
        CHECK_EQ(p.value("div", "border-top-width"), "2px");
        CHECK_EQ(p.value("div", "border-left-color"), "rgb(255, 255, 0)");
        CHECK_EQ(p.value("span", "color"), "rgb(255, 255, 0)");
        CHECK_EQ(p.value("span", "font-size"), "32px");
        CHECK_EQ(p.value("span", "line-height"), "48px");
        CHECK_EQ(p.value("span", "margin-left"), "auto");
        CHECK_EQ(p.value("em", "color"), "rgb(0, 128, 0)");
    }
    {
        // text-box: an edge with no trim trims both sides; the edge is inherited, the trim is not.
        Page p("<div><span>s</span></div><p>t</p>", "div { text-box: cap alphabetic } p { text-box: trim-start ex; text-box-edge: text }");
        CHECK_EQ(p.value("div", "text-box-trim"), "trim-both");
        CHECK_EQ(p.value("div", "text-box-edge"), "cap alphabetic");
        CHECK_EQ(p.value("span", "text-box-trim"), "none");
        CHECK_EQ(p.value("span", "text-box-edge"), "cap alphabetic");
        CHECK_EQ(p.value("p", "text-box-trim"), "trim-start");
        CHECK_EQ(p.value("p", "text-box-edge"), "text");
    }
    {
        // font-variant-numeric and font-variation-settings are inherited; with font-feature-settings they give the
        // features of the font (the later entries win).
        Page p("<div><span>s</span></div>",
               "div { font-variant-numeric: tabular-nums slashed-zero; font-variation-settings: 'wght' 450, 'opsz' 20; font-feature-settings: 'ss01' }");
        CHECK_EQ(p.value("span", "font-variant-numeric"), "tabular-nums slashed-zero");
        CHECK_EQ(p.value("span", "font-variation-settings"), "\"wght\" 450, \"opsz\" 20");
        Element* span = nullptr;
        querySelector(*p.doc, "span", span);
        CHECK_EQ(span->style->fontFeatureText(), "tnum=1,zero=1,ss01=1,@wght=450,@opsz=20");
    }
    {
        // font-variant-alternates: the names are those of the @font-feature-values rule of the font family; they give
        // OpenType features. It is inherited; an element with another family takes the names of that family.
        // font-optical-sizing: none is inherited too; the font shorthand sets both back.
        Page p("<div><span>s</span><i>i</i><b>b</b><u>u</u></div>",
               "@font-feature-values Inter, \"Other Font\" { @styleset { disambiguation: 2; open: 1 3 } @character-variant { tail: 5 2 }"
               " @swash { fancy: 2 } }"
               "div { font-family: 'Inter', serif; font-variant-alternates: styleset(disambiguation, open) character-variant(tail)"
               " swash(fancy) historical-forms styleset(none); font-optical-sizing: none }"
               " i { font-family: Other Font } b { font-family: serif } u { font: 20px Inter }");
        CHECK_EQ(p.value("span", "font-variant-alternates"),
                 "styleset(disambiguation, open) character-variant(tail) swash(fancy) historical-forms styleset(none)");
        CHECK_EQ(p.value("span", "font-optical-sizing"), "none");
        Element* e = nullptr;
        querySelector(*p.doc, "span", e);
        CHECK_EQ(e->style->fontFeatureText(), "ss02=1,ss01=1,ss03=1,cv05=2,swsh=2,hist=1,!opsz");
        querySelector(*p.doc, "i", e);
        CHECK_EQ(e->style->fontFeatureText(), "ss02=1,ss01=1,ss03=1,cv05=2,swsh=2,hist=1,!opsz");
        querySelector(*p.doc, "b", e);
        CHECK_EQ(e->style->fontFeatureText(), "hist=1,!opsz");
        querySelector(*p.doc, "u", e);
        CHECK_EQ(e->style->fontFeatureText(), "");
        CHECK_EQ(p.value("u", "font-variant-alternates"), "normal");
        CHECK_EQ(p.value("u", "font-optical-sizing"), "auto");
    }
    {
        // font-kerning: none is inherited and turns the kern feature of the font off.
        Page p("<div><span>s</span></div><p>p</p>", "div { font-kerning: none } p { font-kerning: normal }");
        CHECK_EQ(p.value("span", "font-kerning"), "none");
        CHECK_EQ(p.value("p", "font-kerning"), "auto");
        // The font shorthand puts the font properties that it cannot name back to their initial values.
        Page f("<div><span>s</span><b>b</b></div>",
               "div { font-feature-settings: 'tnum'; font-kerning: none; font-variant-numeric: tabular-nums }"
               " span { font: 20px serif } b { --f: 20px serif; font: var(--f) }");
        CHECK_EQ(f.value("div", "font-feature-settings"), "\"tnum\"");
        CHECK_EQ(f.value("span", "font-feature-settings"), "normal");
        CHECK_EQ(f.value("span", "font-kerning"), "auto");
        CHECK_EQ(f.value("span", "font-variant-numeric"), "normal");
        CHECK_EQ(f.value("b", "font-feature-settings"), "normal");
        // font-size-adjust is inherited, and the font shorthand sets it back to none.
        Page a("<div><span>s</span><b>b</b></div>", "div { font-size-adjust: 0.7 } b { font: 20px serif }");
        CHECK_EQ(a.value("span", "font-size-adjust"), "0.7");
        CHECK_EQ(a.value("b", "font-size-adjust"), "none");
        // text-rendering is inherited; optimizeSpeed turns kerning and ligatures off.
        Page r("<div><span>s</span></div><p>p</p>", "div { text-rendering: optimizeSpeed }");
        CHECK_EQ(r.value("span", "text-rendering"), "optimizespeed");
        CHECK_EQ(r.value("p", "text-rendering"), "auto");
        // A text field that the page styles has 1px of padding (a text area: 2px); the page's own padding stays.
        Page t("<input id=a><input id=b style='border-radius: 3px'><input id=c style='border: 1px solid; padding-left: 7px'>"
               "<textarea id=d style='background: white'></textarea>", "");
        CHECK_EQ(t.value("#a", "padding-left"), "5px");
        CHECK_EQ(t.value("#b", "padding-left"), "1px");
        CHECK_EQ(t.value("#b", "padding-top"), "1px");
        CHECK_EQ(t.value("#c", "padding-left"), "7px");
        CHECK_EQ(t.value("#c", "padding-right"), "1px");
        CHECK_EQ(t.value("#d", "padding-left"), "2px");
        // The native look of a number field has its arrows in half of the padding on the right; that of a search
        // field has a magnifying glass before the text.
        Page n("<input id=a type=number><input id=b type=search><input id=c type=search style='border: 1px solid'>", "");
        CHECK_EQ(n.value("#a", "padding-right"), "2px");
        CHECK_EQ(n.value("#b", "padding-left"), "20px");
        CHECK_EQ(n.value("#c", "padding-left"), "1px");
        // The parts of a search field and a number field: the glass is of the native look only; the clear button and
        // the arrows stay in a field with the look of the page, until a rule for the part hides it.
        Page parts("<input id=a type=search><input id=b type=search class=box><input id=c type=search class=nc>"
                   "<input id=d type=search class=nd><input id=e type=number class=box><input id=f type=number class=ns>"
                   "<input id=g type=search class=tf><input id=h type=text><input id=i type=search size=8>",
                   ".box { border: 1px solid } .nc::-webkit-search-cancel-button { display: none }"
                   " .nd::-webkit-search-decoration { -webkit-appearance: none } .ns::-webkit-inner-spin-button { appearance: none }"
                   " .tf { appearance: textfield }");
        const auto partsOf = [&](const char* selector) {
            Element* e = nullptr;
            querySelector(*parts.doc, selector, e);
            return e && e->style ? int(e->style->fieldParts) : -1;
        };
        CHECK(partsOf("#a") == int(FieldGlass | FieldClear));
        CHECK(partsOf("#b") == int(FieldClear));
        CHECK(partsOf("#c") == int(FieldGlass));
        CHECK(partsOf("#d") == int(FieldClear));
        CHECK_EQ(parts.value("#d", "padding-left"), "5px");
        CHECK(partsOf("#e") == int(FieldArrows));
        CHECK(partsOf("#f") == 0);
        CHECK(partsOf("#g") == 0);
        CHECK(partsOf("#h") == 0);
        CHECK_EQ(parts.value("#g", "appearance"), "textfield");
        // (A search field with a size has the room of its two parts more: each as wide as the font is high.)
        Element* sized = nullptr;
        querySelector(*parts.doc, "#i", sized);
        CHECK(sized && sized->style->fieldWidthAdjust == 2 * sized->style->fontSize - searchIconRoom(sized->style->fontSize));
        Element* span = nullptr;
        querySelector(*p.doc, "span", span);
        CHECK_EQ(span->style->fontFeatureText(), "kern=0");
    }
    {
        // The number 0 is a line height of zero, not "normal"; a child inherits it.
        Page p("<div><span>s</span></div>", "div { line-height: 0 }");
        CHECK_EQ(p.value("div", "line-height"), "0px");
        CHECK_EQ(p.value("span", "line-height"), "0px");
    }
    {
        Page p("<div class=v><p>x</p></div>",
               ":root { --gap: 12px; --c: rgb(1, 2, 3) } "
               ".v { --pad: calc(var(--gap) * 2); padding: var(--pad) var(--gap); color: var(--c) } "
               "p { margin: var(--missing, 5px); width: calc(50% - 10px); background: var(--c) url(a.png) no-repeat }");
        CHECK_EQ(p.value(".v", "padding-top"), "24px");
        CHECK_EQ(p.value(".v", "padding-left"), "12px");
        CHECK_EQ(p.value(".v", "color"), "rgb(1, 2, 3)");
        CHECK_EQ(p.value("p", "margin-right"), "5px");
        CHECK_EQ(p.value("p", "width"), "calc(50% - 10px)");
        CHECK_EQ(p.value("p", "background-color"), "rgb(1, 2, 3)");
        CHECK_EQ(p.value("p", "background-image"), "url(\"http://h/a.png\")");
        CHECK_EQ(p.value("p", "--gap"), "12px");
    }
    {
        // A clear gradient over an image (the old SVG fallback): two image layers; a clear gradient alone stays.
        Page p("<i id=a></i><i id=b></i>",
               "#a { background-image: linear-gradient(transparent, transparent), url(s.svg) } "
               "#b { background-image: linear-gradient(transparent, transparent) }");
        CHECK_EQ(p.value("#a", "background-image"), "linear-gradient(rgba(0, 0, 0, 0), rgba(0, 0, 0, 0)), url(\"http://h/s.svg\")");
        CHECK_EQ(p.value("#b", "background-image"), "linear-gradient(rgba(0, 0, 0, 0), rgba(0, 0, 0, 0))");
    }
    {
        // A computed gradient gives its angle, colors and percent stops.
        Page p("<i id=a></i><i id=b></i><i id=c></i><i id=d></i><i id=e></i>",
               "#a { background-image: linear-gradient(to right, red, blue 40%) } "
               "#b { background-image: radial-gradient(circle at center, #fff, #000) } "
               "#c { background: repeating-linear-gradient(45deg, red 0%, lime 10%) } "
               "#d { background: linear-gradient(#0e0e0e00 48%, #0e0e0eab 100%) } "
               "#e { background: radial-gradient(red 10%, blue) }");
        CHECK_EQ(p.value("#a", "background-image"), "linear-gradient(90deg, rgb(255, 0, 0), rgb(0, 0, 255) 40%)");
        CHECK_EQ(p.value("#b", "background-image"), "radial-gradient(circle, rgb(255, 255, 255), rgb(0, 0, 0))");
        CHECK_EQ(p.value("#c", "background-image"), "repeating-linear-gradient(45deg, rgb(255, 0, 0) 0%, rgb(0, 255, 0) 10%)");
        // A first stop with a position.
        CHECK_EQ(p.value("#d", "background-image"), "linear-gradient(rgba(14, 14, 14, 0) 48%, rgba(14, 14, 14, 0.67) 100%)");
        CHECK_EQ(p.value("#e", "background-image"), "radial-gradient(rgb(255, 0, 0) 10%, rgb(0, 0, 255))");
    }
    {
        // The computed position, repeat and size of a background.
        Page p("<i id=a></i><i id=b></i><i id=c></i>",
               "#a { background: url(a.png) no-repeat right 5px / cover } "
               "#b { background-position: 10% 20px; background-repeat: repeat-x; background-size: 30px } "
               "#c { background-size: 1px 50% }");
        CHECK_EQ(p.value("#a", "background-position"), "100% 5px");
        CHECK_EQ(p.value("#a", "background-repeat"), "no-repeat");
        CHECK_EQ(p.value("#a", "background-size"), "cover");
        CHECK_EQ(p.value("#b", "background-position"), "10% 20px");
        CHECK_EQ(p.value("#b", "background-position-x"), "10%");
        CHECK_EQ(p.value("#b", "background-position-y"), "20px");
        CHECK_EQ(p.value("#b", "background-repeat"), "repeat-x");
        CHECK_EQ(p.value("#b", "background-size"), "30px");
        CHECK_EQ(p.value("#c", "background-size"), "1px 50%");
        CHECK_EQ(p.value("#c", "background-position"), "0% 0%");
        Page q("<i id=a></i>", "#a { background-position: right 10px bottom 4px }");
        CHECK_EQ(q.value("#a", "background-position"), "calc(100% - 10px) calc(100% - 4px)");
        Page r("<i id=a></i><i id=b></i>", "#a { background-position: bottom 4px right } #b { background-position: center top 25% }");
        CHECK_EQ(r.value("#a", "background-position"), "100% calc(100% - 4px)");
        CHECK_EQ(r.value("#b", "background-position"), "50% 25%");
    }
    {
        const char* css = "p { color: red } @media (max-width: 600px) { p { color: blue } } "
                          "@media print { p { color: green } } @supports (display: grid) { p { display: flex } } "
                          "@supports (display: nonsense) { p { display: grid } } "
                          "p { width: 10px; width: bogus } .n { & span { color: lime } }";
        Page wide("<p>x</p><div class=n><span>s</span></div>", css, 800);
        Page narrow("<p>x</p>", css, 500);
        CHECK_EQ(wide.value("p", "color"), "rgb(255, 0, 0)");
        CHECK_EQ(narrow.value("p", "color"), "rgb(0, 0, 255)");
        CHECK_EQ(wide.value("p", "display"), "flex");
        CHECK_EQ(wide.value("p", "width"), "10px");
        CHECK_EQ(wide.value("span", "color"), "rgb(0, 255, 0)");
    }
    {
        // Elements with the same custom declarations take their values from their own parents.
        Page p("<div id=p1 style='--a:1px'><i id=a></i><i id=b></i></div><div style='--a:2px'><i id=c></i>"
               "<i id=d style='--a:4px'></i><i id=e></i></div>",
               "* { --z: 0 } i { --b: var(--a); width: var(--b) }");
        CHECK_EQ(p.value("#a", "width") + " " + p.value("#b", "width") + " " + p.value("#c", "width"), "1px 1px 2px");
        CHECK_EQ(p.value("#d", "width") + " " + p.value("#e", "width"), "4px 2px");
    }
    {
        // The rules of @scope apply to a root and what it holds, not to a limit below it or what the limit holds, and
        // not outside; an @scope without a root applies everywhere.
        Page p("<h1 id=out></h1><div class=nds id=root><h1 id=in></h1><div class=lim><h1 id=past></h1></div></div>",
               "h1 { font-size: 30px } @scope (.nds) to (.lim) { h1 { font-size: 10px } }"
               " @scope (.nds) { .lim { width: 5px } } @scope { #out { width: 7px } } @scope (.nds) (.x) { h1 { width: 9px } }");
        CHECK_EQ(p.value("#out", "font-size") + " " + p.value("#in", "font-size") + " " + p.value("#past", "font-size"),
                 "30px 10px 30px");
        CHECK_EQ(p.value(".lim", "width") + " " + p.value("#out", "width") + " " + p.value("#in", "width"), "5px 7px auto");
    }
    {
        // lab(), lch() (CIE, D50) and color() go through XYZ; the lab values are from CSS Color 4 (#7D2329).
        Page p("<i id=a></i><i id=b></i><i id=c></i><i id=d></i><i id=e></i><i id=f></i>",
               "#a { color: lab(29.2345% 39.3825 20.0664) } #b { color: lch(29.2345% 44.2 27) }"
               " #c { color: color(srgb 0.5 0 1 / 50%) } #d { color: color(display-p3 1 0 0) }"
               " #e { color: color(xyz-d65 0.4124 0.2126 0.0193) } #f { color: oklch(62.8% 0.2577 29.23) }");
        CHECK_EQ(p.value("#a", "color") + " " + p.value("#b", "color"), "rgb(125, 35, 41) rgb(125, 35, 41)");
        CHECK_EQ(p.value("#c", "color") + " " + p.value("#d", "color"), "rgba(128, 0, 255, 0.5) rgb(255, 0, 0)");
        CHECK_EQ(p.value("#e", "color") + " " + p.value("#f", "color"), "rgb(255, 0, 0) rgb(255, 0, 0)");
    }
    {
        // Animations do not run: one that keeps its end state (forwards or both, finite) shows its end keyframe,
        // above the normal declarations and below the important ones.
        Page p("<p id=a>x</p><p id=b>x</p><p id=c>x</p><p id=d>x</p><p id=e>x</p>",
               "@keyframes show { from { opacity: 0 } 50% { opacity: .5 } to { opacity: 1; color: red } }"
               " p { opacity: 0 } #a { animation: show 1s ease-out forwards } #b { animation: show 1s }"
               " #c { animation: show 1s infinite both } @keyframes s2 { 100% { opacity: .25 } }"
               " #d { animation-name: x, show; animation-fill-mode: both; opacity: .5 !important }"
               " #e { animation: .2s cubic-bezier(.5, 0, 1, 1) s2 both, 1s none }");
        CHECK_EQ(p.value("#a", "opacity") + " " + p.value("#a", "color"), "1 rgb(255, 0, 0)");
        CHECK_EQ(p.value("#b", "opacity") + " " + p.value("#c", "opacity"), "0 0");
        CHECK_EQ(p.value("#d", "opacity") + " " + p.value("#d", "color"), "0.5 rgb(255, 0, 0)");
        CHECK_EQ(p.value("#e", "opacity") + " " + p.value("#e", "animation-name") + "|" + p.value("#e", "animation-fill-mode"),
                 "0.25 s2, none|both, none");
    }
    {
        // Escaped class names keep their escapes when a rule is read again (nested rules, Tailwind variants).
        Page p("<p class='sm:hidden'>x</p><i class='w-[10px] a/b'></i><b class='-1'></b>",
               ".sm\\:hidden { @media (width >= 40rem) { display: none } } .w-\\[10px\\] { width: 10px }"
               " .a\\/b { & { height: 3px } } .\\-1 { color: red }", 800);
        CHECK_EQ(p.value("p", "display"), "none");
        CHECK_EQ(p.value("i", "width") + " " + p.value("i", "height"), "10px 3px");
        CHECK_EQ(p.value("b", "color"), "rgb(255, 0, 0)");
    }
    {
        // @property: a registered property without a value has its initial value; one that does not inherit stays
        // on its element.
        Page p("<div id=o><p id=i>x</p></div>",
               "@property --c { syntax: '*'; inherits: false; initial-value: rgb(0, 0, 255) }"
               " @property --w { syntax: '<length>'; inherits: true; initial-value: 7px }"
               " #o { --c: red; color: var(--c); width: var(--w) } #i { color: var(--c); height: var(--w) }");
        CHECK_EQ(p.value("#o", "color") + " " + p.value("#o", "width"), "rgb(255, 0, 0) 7px");
        CHECK_EQ(p.value("#i", "color") + " " + p.value("#i", "height"), "rgb(0, 0, 255) 7px");
    }
    {
        // An id after a class or a tag is in the same compound selector.
        Page d("<i id=e class=c></i><i id=f></i>", ".c#e { width: 1px } i#f { width: 2px }");
        CHECK_EQ(d.value("#e", "width"), "1px");
        CHECK_EQ(d.value("#f", "width"), "2px");
    }
    {
        // Cascade layers: the order of "@layer a, b" counts, not specificity or source order; sublayers lose to the
        // rules of their layer, the rules of no layer win; !important turns the order around.
        Page p("<p id=p class=c>x</p><i id=i class=c></i><b id=b class=c></b>",
               "@layer base, theme; p { color: blue } i { width: 9px !important }"
               "@layer theme { #p.c { color: red } i.c { width: 1px !important } b { width: 5px } }"
               "@layer base { #p.c#p { color: green } i#i.c { width: 2px !important } b { width: 6px; height: 1px }"
               " @layer inner { b.c#b { width: 7px; height: 2px } } }"
               "@layer { #p { background-color: red } } #p { background-color: lime }");
        CHECK_EQ(p.value("#p", "color"), "rgb(0, 0, 255)");
        CHECK_EQ(p.value("#i", "width"), "2px");
        CHECK_EQ(p.value("#b", "width"), "5px");
        CHECK_EQ(p.value("#b", "height"), "1px");
        CHECK_EQ(p.value("#p", "background-color"), "rgb(0, 255, 0)");
    }
    {
        Page p("<div style='display:flex'><span>a</span></div><span style='float:left'>f</span>"
               "<table width=50% bgcolor=#ff0000><tr><td align=center>1</td></tr></table><font size=5 color=red>f</font>");
        CHECK_EQ(p.value("div > span", "display"), "block");
        CHECK_EQ(p.value("body > span", "display"), "block");
        CHECK_EQ(p.value("table", "width"), "50%");
        CHECK_EQ(p.value("table", "background-color"), "rgb(255, 0, 0)");
        CHECK_EQ(p.value("td", "text-align"), "center");
        CHECK_EQ(p.value("td", "display"), "table-cell");
        CHECK_EQ(p.value("font", "font-size"), "24px");
        CHECK_EQ(p.value("font", "color"), "rgb(255, 0, 0)");
    }
    {
        Page p("<p>x</p>", "p::before { content: 'A' attr(class) } p::after { content: none }");
        Element* e = nullptr;
        querySelector(*p.doc, "p", e);
        CHECK(e && e->beforeStyle && std::string(e->beforeStyle->content) == "A");
        CHECK(e && !e->afterStyle);
    }
    {
        // The computed translate, rotate and scale.
        Page p("<i id=a style='translate:10px 2em;rotate:z 45deg;scale:2'></i><i id=b style='translate:50%;scale:2 300%;rotate:x 10deg'></i><i id=c></i>");
        CHECK_EQ(p.value("#a", "translate") + "|" + p.value("#a", "rotate") + "|" + p.value("#a", "scale"), "10px 32px|45deg|2");
#if WEBKIT_WITH_TRANSFORMS_3D
        const char* const turned = "50%|x 10deg|2 3";
#else
        const char* const turned = "50%|none|2 3";
#endif
        CHECK_EQ(p.value("#b", "translate") + "|" + p.value("#b", "rotate") + "|" + p.value("#b", "scale"), turned);
        CHECK_EQ(p.value("#c", "translate") + "|" + p.value("#c", "rotate") + "|" + p.value("#c", "scale"), "none|none|none");
    }
    {
        // The unicode-range of a font face: ranges, single characters and "?" digits.
        // Of two src declarations the last; no source in the formats the system does not read.
        Page p("<p>x</p>", "@font-face { font-family: F; src: url(f.eot); src: url('f.eot?#iefix') format('embedded-opentype'), "
                           "url(f.woff2) format('woff2'), url('f.ttf') format(\"truetype\"), url(f.svg#F) format('svg');"
                           " unicode-range: U+0000-00FF, u+131,U+4??; font-weight: 700 }");
        const std::vector<css::FontFaceRule>& faces = p.sheets[0]->fontFaces;
        CHECK(faces.size() == 1 && faces[0].weight == 700 && faces[0].ranges.size() == 3);
        CHECK(faces.size() == 1 && faces[0].sources.size() == 2);
        if (faces.size() == 1 && faces[0].sources.size() == 2)
            CHECK_EQ(faces[0].sources[0].href() + " " + faces[0].sources[1].href(), "http://h/f.woff2 http://h/f.ttf");
        if (faces.size() == 1 && faces[0].ranges.size() == 3) {
            CHECK(faces[0].ranges[0] == std::make_pair(char32_t(0), char32_t(0xFF)));
            CHECK(faces[0].ranges[1] == std::make_pair(char32_t(0x131), char32_t(0x131)));
            CHECK(faces[0].ranges[2] == std::make_pair(char32_t(0x400), char32_t(0x4FF)));
        }
    }
    {
        // Gradients: stops at lengths and with two positions, corners, and the shape and the place of a radial one.
        Page p("<p id=a>x</p><p id=b>x</p><p id=c>x</p>",
               "#a { background-image: linear-gradient(to bottom, red 0 calc(100% - 20px), blue 100%) }"
               "#b { background-image: linear-gradient(to top right, red 10px, blue) }"
               "#c { background-image: radial-gradient(circle closest-side at 10px 20%, red, blue) }");
        CHECK_EQ(p.value("#a", "background-image"), "linear-gradient(rgb(255, 0, 0) 0%, rgb(255, 0, 0) calc(100% - 20px), rgb(0, 0, 255) 100%)");
        CHECK_EQ(p.value("#b", "background-image"), "linear-gradient(to top right, rgb(255, 0, 0) 10px, rgb(0, 0, 255))");
        CHECK_EQ(p.value("#c", "background-image"), "radial-gradient(circle closest-side at 10px 20%, rgb(255, 0, 0), rgb(0, 0, 255))");
    }
    {
        // A conic gradient: its start angle, its center, and stops that are angles or parts of the turn.
        Page p("<p id=a>x</p><p id=b>x</p>",
               "#a { background-image: conic-gradient(from 45deg at 25% 30%, red 90deg, blue) }"
               "#b { background-image: repeating-conic-gradient(red 0 10%, blue 10% 20%) }");
        CHECK_EQ(p.value("#a", "background-image"), "conic-gradient(from 45deg at 25% 30%, rgb(255, 0, 0) 25%, rgb(0, 0, 255))");
        CHECK_EQ(p.value("#b", "background-image"),
                 "repeating-conic-gradient(rgb(255, 0, 0) 0%, rgb(255, 0, 0) 10%, rgb(0, 0, 255) 10%, rgb(0, 0, 255) 20%)");
    }
    {
        // The cellpadding of a table is the padding of its cells, of a cell without attributes too.
        Page p("<table cellpadding=3><tr><td id=a>x</td><td>y</td></tr></table>", "");
        CHECK_EQ(p.value("#a", "padding-left") + " " + p.value("td + td", "padding-left"), "3px 3px");
    }
    {
        // A font face with a range of weights (a variable font).
        Page p("<p>x</p>", "@font-face { font-family: V; src: url(v.woff2); font-weight: 200 900 }");
        const std::vector<css::FontFaceRule>& faces = p.sheets[0]->fontFaces;
        CHECK(faces.size() == 1 && faces[0].weight == 200 && faces[0].weightMax == 900 && faces[0].sizeAdjust == 1);
        // size-adjust scales the font.
        Page q("<p>x</p>", "@font-face { font-family: V; src: url(v.woff2); size-adjust: 95% }");
        CHECK(q.sheets[0]->fontFaces.size() == 1 && q.sheets[0]->fontFaces[0].sizeAdjust == 0.95f);
    }
    return check::finish("style");
}
