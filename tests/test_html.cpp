// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "dom/document.hpp"
#include "dom/selector_query.hpp"
#include "html/parser.hpp"
#include "html/serializer.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

std::string parse(const std::string& html)
{
    Ref<Document> doc(new Document());
    HtmlParser parser(*doc, false);
    parser.append(html);
    parser.finish();
    while (!parser.done())
        parser.run();
    return outerHtml(*doc->documentElement());
}

}  // namespace

int main()
{
    CHECK_EQ(parse("<p>Hello"), "<html><head></head><body><p>Hello</p></body></html>");
    CHECK_EQ(parse("<title>T &amp; t</title><p>a<b>b<i>c</b>d</i>e"),
             "<html><head><title>T &amp; t</title></head><body><p>a<b>b<i>c</i></b><i>d</i>e</p></body></html>");
    CHECK_EQ(parse("<table><tr><td>1<td>2</table>"),
             "<html><head></head><body><table><tbody><tr><td>1</td><td>2</td></tr></tbody></table></body></html>");
    CHECK_EQ(parse("<table>x<tr><td>1</table>"),
             "<html><head></head><body>x<table><tbody><tr><td>1</td></tr></tbody></table></body></html>");
    CHECK_EQ(parse("<ul><li>a<li>b</ul>"), "<html><head></head><body><ul><li>a</li><li>b</li></ul></body></html>");
    CHECK_EQ(parse("<p>&lt;&copy;&#x41;&#65;&notin;&notit;"),
             "<html><head></head><body><p>&lt;\xC2\xA9" "AA\xE2\x88\x89\xC2\xACit;</p></body></html>");
    CHECK_EQ(parse("<p>q=1&c=on & &zz;"), "<html><head></head><body><p>q=1&amp;c=on &amp; &amp;zz;</p></body></html>");
    CHECK_EQ(parse("<script>if (a < b) document.write('</p>')</script>"),
             "<html><head><script>if (a < b) document.write('</p>')</script></head><body></body></html>");
    CHECK_EQ(parse("<svg viewbox='0 0 1 1'><foreignObject><p>x</p></foreignObject></svg>"),
             "<html><head></head><body><svg viewBox=\"0 0 1 1\"><foreignObject><p>x</p></foreignObject></svg></body></html>");
    CHECK_EQ(parse("<template><td>x</td></template>"),
             "<html><head><template><td>x</td></template></head><body></body></html>");
    CHECK_EQ(parse("<a href=x>1<a href=y>2"),
             "<html><head></head><body><a href=\"x\">1</a><a href=\"y\">2</a></body></html>");
    CHECK_EQ(parse("<br/><img src=a.png><input disabled>"),
             "<html><head></head><body><br><img src=\"a.png\"><input disabled=\"\"></body></html>");

    // Queries.
    Ref<Document> doc(new Document());
    HtmlParser parser(*doc, false);
    parser.append("<div id=a class='x y'><p class=x>1</p><p>2</p><span name=n>3</span></div>");
    parser.finish();
    while (!parser.done())
        parser.run();
    std::vector<Element*> list;
    CHECK(querySelectorAll(*doc, "div > p", list) && list.size() == 2);
    CHECK(querySelectorAll(*doc, ".x", list) && list.size() == 2);
    CHECK(querySelectorAll(*doc, "#a p:nth-child(2)", list) && list.size() == 1);
    CHECK(querySelectorAll(*doc, "div:has(> span)", list) && list.size() == 1);
    CHECK(querySelectorAll(*doc, "p:not(.x)", list) && list.size() == 1 && list[0]->textContent() == "2");
    CHECK(!querySelectorAll(*doc, "p[", list));
    elementsByClassName(*doc, "y x", list);
    CHECK(list.size() == 1);
    elementsByName(*doc, "n", list);
    CHECK(list.size() == 1);
    Element* found = nullptr;
    CHECK(closest(*list[0], "div", found) && found && found->id().view() == "a");
    return check::finish("html");
}
