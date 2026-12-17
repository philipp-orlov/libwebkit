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
        Page p("<div class=v><p>x</p></div>",
               ":root { --gap: 12px; --c: rgb(1, 2, 3) } "
               ".v { --pad: calc(var(--gap) * 2); padding: var(--pad) var(--gap); color: var(--c) } "
               "p { margin: var(--missing, 5px); width: calc(50% - 10px); background: var(--c) url(a.png) no-repeat }");
        CHECK_EQ(p.value(".v", "padding-top"), "24px");
        CHECK_EQ(p.value(".v", "padding-left"), "12px");
        CHECK_EQ(p.value(".v", "color"), "rgb(1, 2, 3)");
        CHECK_EQ(p.value("p", "margin-right"), "5px");
        CHECK_EQ(p.value("p", "width"), "calc(50% + -10px)");
        CHECK_EQ(p.value("p", "background-color"), "rgb(1, 2, 3)");
        CHECK_EQ(p.value("p", "background-image"), "url(\"http://h/a.png\")");
        CHECK_EQ(p.value("p", "--gap"), "12px");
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
    return check::finish("style");
}
