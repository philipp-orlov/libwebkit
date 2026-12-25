// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Layout on the headless platform: a character is half an em wide and a line is one em high.

#include "css/parser.hpp"
#include "dom/document.hpp"
#include "dom/selector_query.hpp"
#include "html/parser.hpp"
#include "layout/layout.hpp"
#include "paint/painter.hpp"
#include "style/resolver.hpp"

#include "check.hpp"

using namespace webkit;

namespace {

struct Page
{
    Ref<Document> doc{new Document()};
    std::vector<std::shared_ptr<css::StyleSheet>> sheets;
    mem::Arena styleArena, layoutArena;
    LayoutResult result;

    explicit Page(const std::string& html, float width = 800, float height = 600)
    {
        HtmlParser parser(*doc, false);
        parser.append(html);
        parser.finish();
        while (!parser.done())
            parser.run();
        StyleEnvironment env;
        env.media.width = width;
        env.media.height = height;
        StyleResolver resolver(*doc, env, styleArena, sheets);
        // <style> elements of the page.
        std::vector<Element*> styles;
        querySelectorAll(*doc, "style", styles);
        for (Element* e : styles)
            sheets.push_back(css::parseStyleSheet(e->textContent(), Url::parse("http://h/"), doc->atoms()));
        StyleResolver(*doc, env, styleArena, sheets).resolveDocument();
        result = layoutDocument(*doc, layoutArena, platform::headlessPlatform(), width, height);
    }

    std::string rect(const char* selector, const char* inShadowOf = nullptr)
    {
        Element* e = nullptr;
        Node* root = doc.get();
        if (inShadowOf) {
            Element* host = nullptr;
            querySelector(*doc, inShadowOf, host);
            root = host ? host->shadowRoot() : nullptr;
        }
        if (root)
            querySelector(*root, selector, e);
        Rect r;
        if (!e || !elementRect(*e, r))
            return "(none)";
        auto n = [](float v) { return formatNumber(std::round(double(v) * 100) / 100); };
        return n(r.x) + "," + n(r.y) + " " + n(r.w) + "x" + n(r.h);
    }
};

}  // namespace

int main()
{
    {
        // An absolutely positioned child of a flex or grid box with no inset is where the alignment of the box puts a
        // lone item; an inset wins on its axis.
        Page p("<!doctype html><style>body{margin:0} .c{position:relative;width:200px;height:60px} i{position:absolute;width:10px;height:10px}</style>"
               "<div class=c style='display:flex;align-items:center;justify-content:center'><i id=a></i></div>"
               "<div class=c style='display:flex;flex-direction:row-reverse;align-items:flex-end'><i id=b></i></div>"
               "<div class=c style='display:flex;align-items:center;justify-content:center'><i id=c style='left:5px'></i></div>"
               "<div class=c style='display:grid;align-items:center;justify-items:center'><i id=d></i></div>");
        CHECK_EQ(p.rect("#a"), "95,25 10x10");
        CHECK_EQ(p.rect("#b"), "190,110 10x10");
        CHECK_EQ(p.rect("#c"), "5,145 10x10");
        CHECK_EQ(p.rect("#d"), "95,205 10x10");
    }
    {
        // text-box-trim: the box starts at the top of the capitals (0.7em here) and ends at the baseline; the first
        // and the last block of a trimmed block are trimmed.
        Page p("<!doctype html><body style='margin:0;font-size:20px;line-height:30px'><div id=a style='text-box: trim-both cap alphabetic'>One<br>two</div>"
               "<div id=b style='text-box: trim-start cap alphabetic'>One</div><div id=c style='text-box: trim-end cap alphabetic'>One</div>"
               "<div id=d style='text-box: cap alphabetic'><p id=e style='margin:0'>One</p><p id=f style='margin:0'>two</p></div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x44");   // (two lines of 30; 7 above the capitals of the first, 9 under the last baseline)
        CHECK_EQ(p.rect("#b"), "0,44 800x23");
        CHECK_EQ(p.rect("#c"), "0,67 800x21");
        CHECK_EQ(p.rect("#e"), "0,88 800x23");
        CHECK_EQ(p.rect("#f"), "0,111 800x21");
    }
    {
        // align-items: baseline in a row: the items sit on one baseline, and the line is as tall as that needs. An item
        // with no baseline has it at its bottom.
        Page p("<!doctype html><body style='margin:0'><div id=f style='display:flex;align-items:baseline'>"
               "<div id=a style='padding-top:20px'>abc</div><span id=b>text</span><div id=c style='width:5px;height:50px'></div></div>"
               // An inline flex or grid box has the baseline of its first item, also when it clips.
               "<div id=l><span id=g style='display:inline-grid;height:32px;align-items:center'><i style='display:block;width:20px;height:20px'></i></span></div>"
               "<div id=m><span style='display:inline-flex;height:32px;align-items:center;overflow:hidden'><i style='display:block;width:20px;height:20px'></i></span></div>");
        CHECK_EQ(p.rect("#a"), "0,17.2 24x36");  // (the baseline is at 50, the bottom of #c; the text has 12.8 above it)
        CHECK_EQ(p.rect("#b"), "24,37.2 32x16");
        CHECK_EQ(p.rect("#c"), "56,0 5x50");
        CHECK_EQ(p.rect("#f"), "0,0 800x53.2");
        CHECK_EQ(p.rect("#l"), "0,53.2 800x32");
        CHECK_EQ(p.rect("#m"), "0,85.2 800x32");
        // align-items: last baseline: the last lines of the items sit on one baseline.
        Page q("<!doctype html><body style='margin:0'><div id=f style='display:flex;align-items:last baseline'>"
               "<div id=a>x<br>y</div><div id=b>z</div><div id=c style='padding-bottom:10px'>w</div></div>");
        CHECK_EQ(q.rect("#a").substr(q.rect("#a").find(',')), ",0 8x32");
        CHECK_EQ(q.rect("#b").substr(q.rect("#b").find(',')), ",16 8x16");
        CHECK_EQ(q.rect("#c").substr(q.rect("#c").find(',')), ",16 8x26");
        // The same in a grid: the items of a row share the baseline, and the row has the room for it. align-items:
        // baseline puts the first lines on one baseline.
        Page r("<!doctype html><body style='margin:0'><div id=g style='display:grid;grid-template-columns:50px 50px 50px;align-items:last baseline'>"
               "<div id=a>x<br>y</div><div id=b>z</div><div id=c style='padding-bottom:10px'>w</div></div>"
               "<div id=h style='display:grid;grid-template-columns:50px 50px;align-items:baseline'>"
               "<div id=d style='padding-top:10px'>x</div><div id=e>z</div></div>");
        CHECK_EQ(r.rect("#g"), "0,0 800x42");
        CHECK_EQ(r.rect("#a"), "0,0 50x32");
        CHECK_EQ(r.rect("#b"), "50,16 50x16");
        CHECK_EQ(r.rect("#c"), "100,16 50x26");
        CHECK_EQ(r.rect("#h"), "0,42 800x26");
        CHECK_EQ(r.rect("#d"), "0,42 50x26");
        CHECK_EQ(r.rect("#e"), "50,52 50x16");
    }
    {
        // Quirks mode (no doctype): a line of images is as tall as the images; text, a border or an empty line gives
        // the line height of the block; a form has a bottom margin of 1em.
        Page p("<body style='margin:0'><div id=a><img width=20 height=10></div><div id=b><span><img width=20 height=10></span></div>"
               "<div id=c><img width=20 height=10> x</div><div id=d><span style='border:1px solid'><img width=20 height=10></span></div>"
               "<div id=e><br></div><form id=f>z</form><div id=g>e</div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x10");
        CHECK_EQ(p.rect("#b"), "0,10 800x10");
        CHECK_EQ(p.rect("#c"), "0,20 800x16");
        CHECK_EQ(p.rect("#d"), "0,36 800x16");
        CHECK_EQ(p.rect("#e"), "0,52 800x16");
        CHECK_EQ(p.rect("#g"), "0,100 800x16");
        // Not in standards mode.
        Page s("<!doctype html><body style='margin:0'><div id=a><img width=20 height=10></div>");
        CHECK_EQ(s.rect("#a"), "0,0 800x16");
    }
    {
        // A negative bottom margin of the last child makes its parent shorter when the margin stays inside the parent
        // (a border, or a formatting context of its own).
        Page p("<body style='margin:0'><div id=a style='border-bottom: 1px solid'><div style='height: 32px; margin-bottom: -10px'></div></div>"
               "<div id=b style='overflow: hidden'><div style='height: 32px; margin-bottom: -4px'></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x23");
        CHECK_EQ(p.rect("#b"), "0,23 800x28");
    }
    {
        // Block flow, body margin, collapsing margins of p.
        Page p("<style>p{margin:10px 0}</style><p id=a>Hello</p><p id=b>World wide</p>");
        // The last margin collapses through the body.
        CHECK_EQ(p.rect("body"), "8,10 784x42");
        CHECK_EQ(p.rect("#a"), "8,10 784x16");
        CHECK_EQ(p.rect("#b"), "8,36 784x16");
        CHECK_EQ(p.rect("#a span"), "(none)");
    }
    {
        // Inline text wraps; inline box fragments.
        Page p("<style>body{margin:0} div{width:80px}</style><div>aaaa bbbb cccc <span id=s>dd</span></div>");
        CHECK_EQ(p.rect("div"), "0,0 80x32");
        CHECK_EQ(p.rect("#s"), "40,16 16x16");
    }
    {
        // Width, padding, border, box-sizing, auto margins.
        Page p("<style>body{margin:0} #a{width:100px;padding:10px;border:5px solid;margin:0 auto} "
               "#b{width:100px;padding:10px;box-sizing:border-box;height:50px}</style><div id=a>x</div><div id=b></div>");
        CHECK_EQ(p.rect("#a"), "335,0 130x46");
        CHECK_EQ(p.rect("#b"), "0,46 100x50");
    }
    {
        // Floats and clear.
        Page p("<style>body{margin:0} .f{float:left;width:100px;height:50px} .r{float:right;width:50px;height:20px} "
               "#c{clear:both} p{margin:0}</style><div class=f id=f1></div><div class=r id=r1></div><p id=t>text</p><div id=c>c</div>");
        CHECK_EQ(p.rect("#f1"), "0,0 100x50");
        CHECK_EQ(p.rect("#r1"), "750,0 50x20");
        CHECK_EQ(p.rect("#c"), "0,50 800x16");
    }
    {
        // Flexbox: grow, justify, align.
        Page p("<style>body{margin:0} #f{display:flex;width:300px;height:100px;align-items:center;gap:10px} "
               "#a{width:50px;height:20px} #b{flex:1;height:30px} #c{width:40px;height:10px;align-self:flex-end}</style>"
               "<div id=f><div id=a></div><div id=b></div><div id=c></div></div>");
        CHECK_EQ(p.rect("#a"), "0,40 50x20");
        CHECK_EQ(p.rect("#b"), "60,35 190x30");
        CHECK_EQ(p.rect("#c"), "260,90 40x10");
    }
    {
        Page p("<style>body{margin:0} #f{display:flex;flex-direction:column;width:200px} #a{height:20px} "
               "#b{height:30px;margin:5px auto;width:50px}</style><div id=f><div id=a></div><div id=b></div></div>");
        CHECK_EQ(p.rect("#f"), "0,0 200x60");
        CHECK_EQ(p.rect("#a"), "0,0 200x20");
        CHECK_EQ(p.rect("#b"), "75,25 50x30");
    }
    {
        // Text right in a flex container is an anonymous item that shrinks (flex: 0 1 auto): it wraps in the
        // container and does not widen the page.
        Page p("<style>body{margin:0}</style><div id=f style='display:flex;width:200px'>aaa bbb ccc ddd eee fff ggg "
               "hhh iii jjj kkk lll mmm nnn ooo ppp</div>", 400);
        CHECK(p.result.documentWidth == 400);
        // A transformed box widens the page as it is painted: centered, it does not; moved right, it does.
        Page tc("<style>body{margin:0}</style><div style='position:relative'><i style='position:absolute;left:50%;"
                "width:970px;height:10px;transform:translateX(-50%)'></i></div>", 1200);
        CHECK(tc.result.documentWidth == 1200);
        Page tm("<style>body{margin:0}</style><div style='width:800px;height:10px;transform:translateX(100px)'></div>", 800);
        CHECK(tm.result.documentWidth == 900);
        CHECK_EQ(p.rect("#f"), "0,0 200x48");
        // <center> and align=center center a block or table whose margins are not auto (with its margins), and not
        // one in a box that sets text-align again.
        Page c("<style>body{margin:0} i{display:block;width:100px;height:10px}</style><center style='width:400px'>"
               "<table id=t width=200 cellspacing=0><tr><td></table><i id=a></i><i id=m style='margin-left:20px'></i>"
               "<div style='text-align:left'><i id=l></i></div></center><div align=center style='width:300px'><i id=b></i></div>");
        CHECK_EQ(c.rect("#t").substr(0, c.rect("#t").find(' ')), "100,0");
        CHECK_EQ(c.rect("#a").substr(0, c.rect("#a").find(' ')), "150,2");
        CHECK_EQ(c.rect("#m").substr(0, c.rect("#m").find(' ')), "160,12");
        CHECK_EQ(c.rect("#l").substr(0, c.rect("#l").find(' ')), "0,22");
        CHECK_EQ(c.rect("#b").substr(0, c.rect("#b").find(' ')), "100,32");
        // A single-line row of auto height stretches its items to its min-height.
        Page m("<style>body{margin:0}</style><div style='display:flex;min-height:100px;padding:5px'><div id=a "
               "style='display:flex;flex-direction:column;justify-content:flex-end'><i id=t style='display:block;"
               "height:10px;width:10px'></i></div></div>");
        CHECK_EQ(m.rect("#a"), "5,5 10x100");
        CHECK_EQ(m.rect("#t"), "5,95 10x10");
        // A <button> with display:flex lays out its children as flex items.
        Page b("<style>body{margin:0} button{display:flex;padding:0;border:0;margin:0;font-size:16px}</style>"
               "<button><span>ab</span><i id=i style='display:block;width:20px;height:10px'></i></button>");
        CHECK_EQ(b.rect("#i").substr(0, b.rect("#i").find(',')), "16");
        // An aspect-ratio gives a block of auto height its height, from a custom property too; content can make it taller.
        Page ar("<style>body{margin:0} div{width:200px} .r{aspect-ratio:var(--r, auto);position:relative} .c{position:absolute;height:100%}"
                " #b{aspect-ratio:2/1;padding:10px} #d{aspect-ratio:4;box-sizing:border-box;padding:10px} #o{aspect-ratio:10}</style>"
                "<div class=r id=a style='--r: 0.5'><div class=c id=ac></div></div><div id=b></div><div id=d></div>"
                "<div id=o><p style='height:50px;margin:0'></p></div>");
        CHECK_EQ(ar.rect("#a") + " " + ar.rect("#ac") + " " + ar.rect("#b") + " " + ar.rect("#d") + " " + ar.rect("#o"),
                 "0,0 200x400 0,0 200x400 0,400 220x120 0,520 200x50 0,570 200x50");
        // The children of a display:contents element in a <button> are its content; an <input> button has none.
        Page bc("<style>body{margin:0} button,input{display:flex;padding:0;border:0;margin:0;font-size:16px} span{display:contents}</style>"
               "<button id=b><span>ab<i id=i style='display:block;width:20px;height:10px'></i></span></button><input type=button id=n value=x>");
        CHECK_EQ(bc.rect("#i").substr(0, bc.rect("#i").find(',')), "16");
        CHECK_EQ(bc.rect("#b").substr(bc.rect("#b").find(' ')), " 800x16");
    }
    {
        // Grid: fixed, fr, spans, areas.
        Page p("<style>body{margin:0} #g{display:grid;width:400px;grid-template-columns:100px 1fr 1fr;"
               "grid-auto-rows:50px;gap:10px} #w{grid-column:span 2}</style>"
               "<div id=g><div id=a></div><div id=b></div><div id=c></div><div id=w></div><div id=e></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 100x50");
        CHECK_EQ(p.rect("#b"), "110,0 140x50");
        CHECK_EQ(p.rect("#c"), "260,0 140x50");
        CHECK_EQ(p.rect("#w"), "0,60 250x50");
        CHECK_EQ(p.rect("#e"), "260,60 140x50");
    }
    {
        // Long text across three auto tracks: the tracks grow to its max-content width only into free space, so the
        // text wraps in the width of the grid.
        Page p("<style>body{margin:0} #g{display:grid;width:300px;gap:16px;grid-template-areas:'t t t' 'i i i'}"
               " #t{grid-area:t;width:100%} #i{grid-area:i;height:10px}</style>"
               "<div id=g><div id=t>a long title that is much wider than the grid when it is on one line of text</div>"
               "<div id=i></div></div>");
        CHECK_EQ(p.rect("#t"), "0,0 300x48");
        CHECK_EQ(p.rect("#i"), "0,64 300x10");
    }
    {
        // An fr row of a grid with no height has the height of its items, also with a minimum of 0.
        Page p("<style>body{margin:0} .g{display:grid;width:500px} .g i{display:block;height:200px}</style>"
               "<div class=g><div id=a class=g style='grid-template-rows:minmax(0,1fr) auto;height:100%'><i></i></div></div>"
               "<div id=b class=g style='grid-template-rows:minmax(0,1fr) auto'><i></i></div>"
               "<div id=c class=g style='grid-template-rows:2fr 1fr'><i></i><i></i></div>");
        CHECK_EQ(p.rect("#a"), "0,0 500x200");
        CHECK_EQ(p.rect("#b"), "0,200 500x200");
        CHECK_EQ(p.rect("#c"), "0,400 500x600");
        // Under a min-content constraint (the minimum width of a flex item) fr columns take no free space.
        Page q("<style>body{margin:0} #f{display:flex;width:100px} #g{display:grid;grid-template-columns:1fr 3fr}"
               " #g i{display:block;width:100px;height:10px}</style><div id=f><div id=g><i></i><i></i></div></div>");
        CHECK_EQ(q.rect("#g"), "0,0 200x10");
    }
    {
        // A column flex container of auto height (a min-height is no height) gives its items no definite height: a
        // percentage height inside them acts as auto.
        Page p("<style>body{margin:0} .c{display:flex;flex-direction:column} .r{height:100%;display:grid}</style>"
               "<div class=c style='min-height:900px'><div id=h class=c>"
               "<div class=r><i style='display:block;height:91px'></i></div>"
               "<div class=r id=last><i style='display:block;height:266px'></i></div></div></div>"
               "<div class=c style='height:400px'><div class=c style='flex:1'><div class=r id=full></div></div></div>");
        CHECK_EQ(p.rect("#h"), "0,0 800x357");
        CHECK_EQ(p.rect("#last"), "0,91 800x266");
        CHECK_EQ(p.rect("#full"), "0,900 800x400");
    }
    {
        // The grid-template shorthand with areas: a row size after a string, auto for the others, columns after the
        // slash. Minified CSS has no space between the strings.
        for (const char* gt : {"\"t t t\"\"l m r\"1fr\"b b b\"/auto 1fr", "\"t t t\" \"l m r\" 1fr [x] \"b b b\" / auto 1fr"}) {
            Page p(std::string("<style>body{margin:0} #g{display:grid;width:600px;height:300px;grid-template:") + gt + "}"
                   " #t{grid-area:t;height:10px} #l{grid-area:l;width:100px} #m{grid-area:m} #b{grid-area:b;height:20px}</style>"
                   "<div id=g><div id=t></div><div id=l></div><div id=m></div><div id=b></div></div>");
            CHECK_EQ(p.rect("#t"), "0,0 600x10");
            CHECK_EQ(p.rect("#l"), "0,10 100x270");
            CHECK_EQ(p.rect("#m"), "100,10 500x270");
            CHECK_EQ(p.rect("#b"), "0,280 600x20");
        }
    }
    {
        // A closed <details> shows its first <summary> only, also when author CSS gives the rest a display.
        Page p("<style>body{margin:0} .f{display:flex;height:10px} summary{display:block;height:5px}</style>"
               "<details id=a><summary>s</summary><section class=f></section>text</details>"
               "<details open id=b><summary>s</summary><section class=f></section></details>");
        CHECK_EQ(p.rect("#a"), "0,0 800x5");
        CHECK_EQ(p.rect("#b"), "0,5 800x15");
    }
    {
        // min-width: 0 takes away a grid item's automatic minimum: an auto track shrinks below its content.
        Page p("<style>body{margin:0} b{display:block;width:900px;height:10px}</style>"
               "<div style='display:grid;width:300px'><div id=a style='min-width:0'><b></b></div></div>"
               "<div style='display:grid;width:300px'><div id=c style='min-width:50px;overflow:hidden'><b></b></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 300x10");
        CHECK_EQ(p.rect("#c"), "0,10 300x10");
    }
    {
        // A query container has no intrinsic width from its content: in a shrink-to-fit box or an auto grid track
        // it takes the space there is.
        Page p("<style>body{margin:0} .q{container-type:inline-size;padding:0 5px} b{display:block;width:900px;height:10px}</style>"
               "<div style='display:grid;width:300px'><div class=q id=a><b></b></div></div>"
               "<div style='float:left' id=f><div class=q><b></b></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 300x10");
        CHECK_EQ(p.rect("#f"), "0,10 10x10");
    }
    {
        // The width and height attributes of an <svg> are CSS lengths; a number is in px.
        Page p("<style>body{margin:0;font-size:20px} svg{display:block}</style>"
               "<svg id=a viewBox='0 0 512 512' width=1.5em height=1em></svg><svg id=b width=2rem height=10></svg>"
               "<svg id=c width='bad' height=5 viewBox='0 0 512 512'></svg>");
        CHECK_EQ(p.rect("#a"), "0,0 30x20");
        CHECK_EQ(p.rect("#b"), "0,20 32x10");
        CHECK_EQ(p.rect("#c"), "0,30 5x5");
    }
    {
        // A float that clears goes below the floats it clears.
        Page p("<style>body{margin:0} b{float:left;width:50px;height:10px} i{float:right;width:50px;height:20px}</style>"
               "<b></b><i></i><b id=a style='clear:left'></b><b id=c style='clear:right'></b><b id=d style='clear:both'></b>");
        CHECK_EQ(p.rect("#a"), "0,10 50x10");
        CHECK_EQ(p.rect("#c"), "0,20 50x10");
        CHECK_EQ(p.rect("#d"), "0,30 50x10");
    }
    {
        // The intrinsic width of a box of a fixed width keeps to its min-width and max-width.
        Page p("<style>body{margin:0} .s{float:left;clear:left}</style><div id=f class=s><div style='width:400px;max-width:350px;height:10px'>"
               "</div></div><div id=g class=s><div style='width:100px;min-width:150px;height:10px'></div></div>");
        CHECK_EQ(p.rect("#f"), "0,0 350x10");
        CHECK_EQ(p.rect("#g"), "0,10 150x10");
    }
    {
        // A flex item of a fixed width shrinks to the min-content width of its content; max-width limits it.
        Page p("<style>body{margin:0} .f{display:flex;width:300px} .f>div{width:400px} i{display:block;width:50px;height:10px}</style>"
               "<div class=f style='justify-content:center'><div id=a style='display:flex'><i></i></div></div>"
               "<div class=f><div id=b><i></i></div></div><div class=f><div id=c style='max-width:250px'><i></i></div></div>"
               "<div class=f><div id=d><i style='width:350px'></i></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 300x10");
        CHECK_EQ(p.rect("#b"), "0,10 300x10");
        CHECK_EQ(p.rect("#c"), "0,20 250x10");
        CHECK_EQ(p.rect("#d"), "0,30 350x10");
    }
    {
        // A percentage width of a flex item in a container of a definite width is its specified size: the item does not
        // grow to the min-content width of its content.
        Page p("<style>body{margin:0} .f{display:flex;width:300px} i{display:block;width:500px;height:10px}</style>"
               "<div class=f><div id=a style='width:100%;display:flex'><i></i></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 300x10");
    }
    {
        // An <svg> with a viewBox and no width or height takes the width of its container and the ratio of the viewBox.
        // It asks for no width of its own: a float around it has no width, as in Safari.
        Page p("<style>body{margin:0}</style><div style='width:128px'><svg id=a viewBox='0 -3 300 100'></svg></div>"
               "<div id=f style='float:left'><svg id=b viewBox='0 0 30 10' style='display:block'></svg></div>");
        CHECK_EQ(p.rect("#a"), "0,0 128x42.67");
        CHECK_EQ(p.rect("#b"), "0,42.67 0x0");
        // With a percentage width in such a box: the 300px of an object without a size. In a grid: the width of the grid.
        Page q("<!doctype html><style>body{margin:0}</style><div style='float:left'><svg id=a viewBox='0 0 30 10' style='display:block;width:100%'></svg></div>"
               "<div style='clear:both;display:grid;grid-template-columns:auto 1fr;width:600px'><svg id=b viewBox='0 0 30 10'></svg><i></i></div>");
        CHECK_EQ(q.rect("#a"), "0,0 300x100");
        CHECK_EQ(q.rect("#b"), "0,100 600x200");
    }
    {
        // A replaced element of percentage width gives a box that shrinks to fit the width from its height and ratio
        // (the percentage acts as auto in the max-content width), then takes its percentage of that.
        Page p("<style>body{margin:0} svg{display:block;height:32px}</style>"
               "<div style='display:flex'><div id=f><svg id=s viewBox='0 0 208 42' style='width:100%'></svg></div></div>"
               "<div id=fl style='float:left'><svg id=h viewBox='0 0 208 42' style='width:50%'></svg></div>");
        CHECK_EQ(p.rect("#f"), "0,0 158.48x32");
        CHECK_EQ(p.rect("#s"), "0,0 158.48x32");
        CHECK_EQ(p.rect("#fl"), "0,32 158.48x32");
        CHECK_EQ(p.rect("#h"), "0,32 79.24x32");
    }
    {
        // Auto columns of a column-flow grid keep the width of items that set one, also scroll containers: the grid
        // overflows. With no width of its own, a scroll container may shrink to its min-width.
        Page p("<style>body{margin:0} .g{display:grid;grid-auto-flow:column;width:300px} .g i{display:block;height:10px;"
               "overflow:hidden} #a i{width:200px} #b i{width:auto}</style>"
               "<div class=g id=a><i></i><i id=a2></i></div><div class=g id=b><i></i><i id=b2></i></div>");
        CHECK_EQ(p.rect("#a2"), "200,0 200x10");
        CHECK_EQ(p.rect("#b2"), "150,10 150x10");
    }
    {
        // Tracks of calc(), min() and max() of a length and a percent.
        Page p("<style>body{margin:0;--s:20px} .g{display:grid;width:1000px;column-gap:20px} .g>*{height:10px}"
               "#a{grid-template-columns:minmax(0,1fr)max(340px,calc(33.33% - (var(--s)/2)))}"
               "#b{grid-template-columns:min(340px,50%) calc(50% - 30px)}</style>"
               "<div class=g id=a><i id=a1></i><i id=a2></i></div><div class=g id=b><i id=b1></i><i id=b2></i></div>");
        CHECK_EQ(p.rect("#a1"), "0,0 640x10");
        CHECK_EQ(p.rect("#a2"), "660,0 340x10");
        CHECK_EQ(p.rect("#b1"), "0,10 340x10");
        CHECK_EQ(p.rect("#b2"), "360,10 470x10");
    }
    {
        Page p("<style>body{margin:0} #g{display:grid;grid-template-areas:'h h' 's m';grid-template-columns:100px 200px;"
               "grid-template-rows:20px 40px} #h{grid-area:h} #m{grid-area:m}</style>"
               "<div id=g><div id=h></div><div id=m></div></div>");
        CHECK_EQ(p.rect("#h"), "0,0 300x20");
        CHECK_EQ(p.rect("#m"), "100,20 200x40");
    }
    {
        // Tables.
        Page p("<style>body{margin:0} table{border-spacing:0} td{padding:0}</style>"
               "<table><tr><td id=a>aa</td><td id=b>bbbb</td></tr><tr><td colspan=2 id=c>c</td></tr></table>");
        CHECK_EQ(p.rect("table"), "0,0 48x32");
        CHECK_EQ(p.rect("#a"), "0,0 16x16");
        CHECK_EQ(p.rect("#b"), "16,0 32x16");
        CHECK_EQ(p.rect("#c"), "0,16 48x16");
    }
    {
        // Positioned boxes.
        Page p("<style>body{margin:0} #r{position:relative;width:200px;height:100px;top:5px} "
               "#a{position:absolute;right:10px;bottom:10px;width:30px;height:20px} "
               "#x{position:fixed;left:0;top:0;width:10px;height:10px}</style>"
               "<div id=r><div id=a></div></div><div id=x></div>");
        CHECK_EQ(p.rect("#r"), "0,5 200x100");
        CHECK_EQ(p.rect("#a"), "160,75 30x20");
        CHECK_EQ(p.rect("#x"), "0,0 10x10");
    }
    {
        // A minmax(0, 1fr) track does not grow for wide content; a 1fr track does.
        Page p("<style>body{margin:0} .g{display:grid;width:300px} .w{width:500px;height:1px}</style>"
               "<div class=g id=a style='grid-template-columns:100px minmax(0,1fr)'><i></i><div id=c><div class=w></div></div></div>"
               "<div class=g id=b style='grid-template-columns:100px 1fr'><i></i><div id=d><div class=w></div></div></div>");
        CHECK_EQ(p.rect("#c"), "100,0 200x1");
        CHECK_EQ(p.rect("#d"), "100,1 500x1");
        // A minmax(0, fixed) track grows only into the free space.
        Page q("<style>body{margin:0}</style><div style='display:grid;width:300px;column-gap:10px;"
               "grid-template-columns:minmax(0,500px) min-content'><div id=e>x</div><div style='width:40px'>y</div></div>");
        CHECK_EQ(q.rect("#e"), "0,0 250x16");
    }
    {
        // A grid in a grid track, with no template of its own: its auto track wraps the text to the track.
        std::string words;
        for (int i = 0; i < 40; ++i)
            words += "word ";
        Page p("<style>body{margin:0} .o{display:grid;width:400px;grid-template-columns:1fr 1fr} .i{display:grid}</style>"
               "<div class=o><div class=i id=a><p id=t style='margin:0'>" + words + "</p></div><div id=b>x</div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 200x128");
        CHECK_EQ(p.rect("#t"), "0,0 200x128");
        CHECK_EQ(p.rect("#b"), "200,0 200x128");
        Page q("<style>body{margin:0} .o{display:grid;width:400px;grid-template-columns:repeat(2,minmax(0,1fr))} .i{display:grid}</style>"
               "<div class=o><div class=i id=a><p id=t style='margin:0'>" + words + "</p></div><div id=b>x</div></div>");
        CHECK_EQ(q.rect("#t"), "0,0 200x128");
        // With room, an auto track takes its max-content size before the fr tracks share the rest.
        Page r("<style>body{margin:0}</style><div style='display:grid;width:300px;grid-template-columns:auto 1fr'>"
               "<div id=a>ab cd</div><div id=b>x</div></div>");
        CHECK_EQ(r.rect("#a"), "0,0 40x16");
        CHECK_EQ(r.rect("#b"), "40,0 260x16");
        // A scroll container asks for no width of its own (its min-width): a wide strip in it does not widen the grid.
        Page s("<style>body{margin:0}</style><div style='width:200px'><div id=w style='display:inline-block'>"
               "<div style='display:grid'><div id=s style='overflow-x:auto'><div style='width:500px;height:5px'></div>"
               "</div></div></div></div>"
               "<div style='display:grid;width:300px'><div id=t style='overflow-x:scroll'><div style='width:500px;height:5px'>"
               "</div></div></div>");
        CHECK_EQ(s.rect("#w").substr(s.rect("#w").find(' ')), " 200x5");
        CHECK_EQ(s.rect("#s").substr(s.rect("#s").find(' ')), " 200x5");
        CHECK_EQ(s.rect("#t").substr(s.rect("#t").find(' ')), " 300x5");
        // A container of known width: a 1fr track takes the space the others leave, whatever an item that spans it
        // asks for.
        Page f("<style>body{margin:0} i{display:block}</style><div style='display:grid;width:300px;"
               "grid-template-columns:1fr max-content;grid-template-areas:\"s d\" \"t t\"'><i id=s style='grid-area:s'>ab</i>"
               "<i id=d style='grid-area:d'>cd</i><i id=t style='grid-area:t'>one two three four five six seven eight nine ten "
               "eleven twelve thirteen fourteen fifteen sixteen seventeen eighteen nineteen twenty</i></div>");
        CHECK_EQ(f.rect("#s"), "0,0 284x16");
        CHECK_EQ(f.rect("#d"), "284,0 16x16");
        CHECK_EQ(f.rect("#t").substr(0, f.rect("#t").find('x')), "0,16 300");
        Page h("<style>body{margin:0} i{display:block;height:10px}</style><div style='display:grid;width:400px;"
               "grid-template-columns:10px 1fr minmax(0,200px) 1fr 10px'><i style='grid-column:1/-1'><b style='display:block;"
               "width:380px'></b></i><i id=c style='grid-column:3'></i></div>");
        CHECK_EQ(h.rect("#c"), "100,10 200x10");
    }
    {
        // Named lines: "name-start" and "name-end", the nth line of a name, names in repeat(), and areas.
        Page p("<style>body{margin:0} .g{display:grid;width:400px;grid-template-columns:"
               "[full-start] 50px [content-start] 1fr [content-end] 50px [full-end]} i{display:block;height:10px}</style>"
               "<div class=g><i id=a style='grid-column:content'></i><i id=b style='grid-column:full'></i>"
               "<i id=c style='grid-column:content-end / full-end'></i><i id=d style='grid-column:full-start'></i></div>"
               "<div class=g style='grid-template-columns:repeat(3,[x] 100px) [x]'><i id=e style='grid-column:x 2 / x 4'></i></div>"
               "<div class=g style='grid-template-areas:\"l m r\"'><i id=f style='grid-column:m-start / r-end'></i></div>");
        CHECK_EQ(p.rect("#a"), "50,0 300x10");
        CHECK_EQ(p.rect("#b"), "0,10 400x10");
        CHECK_EQ(p.rect("#c"), "350,20 50x10");
        CHECK_EQ(p.rect("#d"), "0,30 50x10");
        CHECK_EQ(p.rect("#e"), "100,40 200x10");
        CHECK_EQ(p.rect("#f"), "50,50 350x10");
    }
    {
        // A shadow tree (declarative): its rules stay in it, :host and ::slotted() reach out, outer rules win over
        // :host, slots show the host's children by name, a slot with none shows its own, other children are not shown.
        Page p("<style>body{margin:0} p{margin:0;height:10px} .x{width:50px} #h{height:45px}</style>"
               "<div id=h class=big><template shadowrootmode=open><style>:host{display:block;width:300px;height:99px}"
               " p{margin:0;height:10px;width:100px} ::slotted(.s){width:70px} :host(.big) .wide{width:200px}"
               " :host > slot > p.x{height:5px}</style>"
               "<p id=in class=wide></p><slot name=a></slot><slot></slot><slot name=none><p id=fb class=x></p></slot>"
               "</template><p id=d1>d</p><p slot=a class=s id=sa>a</p><p slot=zz id=un>u</p></div>");
        CHECK_EQ(p.rect("#h"), "0,0 300x45");
        CHECK_EQ(p.rect("#in", "#h"), "0,0 200x10");
        CHECK_EQ(p.rect("#sa"), "0,10 70x10");
        CHECK_EQ(p.rect("#d1"), "0,20 300x10");
        CHECK_EQ(p.rect("#fb", "#h"), "0,30 100x5");
        CHECK_EQ(p.rect("#un"), "(none)");
        CHECK_EQ(p.rect("template"), "(none)");
    }
    {
        // An absolute box in a flex item, which flex lays out more than once.
        Page p("<style>body{margin:0}</style><div style='position:relative'><div style='display:flex'>"
               "<div>x<b id=a style='position:absolute;left:5px;top:6px;width:7px;height:8px'></b>"
               "<i id=b style='position:absolute;left:1px;top:2px;width:3px;height:4px'></i></div>"
               "<div style='height:50px;flex:1'>y</div></div></div>");
        CHECK_EQ(p.rect("#a"), "5,6 7x8");
        CHECK_EQ(p.rect("#b"), "1,2 3x4");
    }
    {
        // An absolute or floating box with no width shrinks to its text.
        Page p("<style>body{margin:0} p{position:absolute;left:0;top:60px;margin:0;font:20px serif}</style><p>Text</p>");
        CHECK_EQ(p.rect("p"), "0,60 40x20");
        Page f("<style>body{margin:0} p{float:left;margin:0}</style><p>Text</p>");
        CHECK_EQ(f.rect("p"), "0,0 32x16");
    }
    {
        // Inline-block and images without data.
        Page p("<style>body{margin:0} span{display:inline-block;width:20px;height:30px}</style><div>ab<span id=s></span></div>");
        CHECK_EQ(p.rect("#s"), "16,0 20x30");
        CHECK_EQ(p.rect("div"), "0,0 800x33.2");
    }
    {
        // A line that does not fit beside the floats moves down and starts again; its floats stay where they went.
        Page p("<style>body{margin:0} i,b{float:left} span{display:inline-block;width:60px;height:10px}</style>"
               "<div style='width:100px'><i id=a style='width:80px;height:20px'></i><b id=b style='width:50px;height:10px'></b>"
               "<span id=w></span></div>");
        CHECK_EQ(p.rect("#a"), "0,0 80x20");
        CHECK_EQ(p.rect("#b"), "0,20 50x10");
        CHECK_EQ(p.rect("#w"), "0,30 60x10");  // (the line at 30; quirks mode: it is as tall as the box)
    }
    {
        // Paint order: a positioned box with z-index auto makes no stacking context, so the z-index 2 box in it goes
        // over the z-index 1 box that comes later.
        Page p("<style>body{margin:0} div{position:absolute;left:0;top:0;width:10px;height:10px}</style>"
               "<div style='position:relative'><div style='z-index:2;background:rgb(0,0,2)'></div></div>"
               "<div><div style='z-index:1;background:rgb(0,0,1)'></div><div style='background:rgb(0,0,3)'></div></div>"
               "<div style='z-index:0'><div style='z-index:5;background:rgb(0,0,4)'></div></div>"
               "<div style='z-index:-1;background:rgb(0,0,5)'></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string order;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Rect && item.color.r == 0 && item.color.g == 0 && item.color.b > 0)
                order += std::to_string(item.color.b);
        CHECK_EQ(order, "53412");
    }
    {
        // A static flex item with a z-index goes over a positioned box with a lower z-index that comes later.
        Page p("<style>body{margin:0} i{display:block;width:10px;height:10px}</style><div style='display:flex'>"
               "<i style='z-index:3;background:rgb(0,0,1)'></i></div>"
               "<i style='position:absolute;top:0;z-index:1;background:rgb(0,0,2)'></i>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string order;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Rect && item.color.r == 0 && item.color.g == 0 && item.color.b > 0)
                order += std::to_string(item.color.b);
        CHECK_EQ(order, "21");
    }
    {
        // The overflow clips around a positioned box: that of an ancestor for a relative box, and for an absolute
        // box only those of its containing block and the boxes in it.
        Page p("<style>body{margin:0} i{display:block;width:30px;height:30px;background:#000}</style>"
               "<div style='overflow:hidden;width:20px;height:20px'><i style='position:relative;z-index:1'></i></div>"
               "<div style='overflow:hidden;width:20px;height:20px;position:relative'><div style='position:absolute'>"
               "<i style='position:absolute;z-index:1'></i></div></div>"
               "<div style='overflow:hidden;width:20px;height:20px'><i style='position:absolute'></i></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        // Each box: the clips open around it.
        std::string clips;
        std::vector<const DisplayItem*> stack;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Clip || item.kind == DisplayItem::Kind::Opacity ||
                item.kind == DisplayItem::Kind::Transform)
                stack.push_back(&item);
            else if (item.kind == DisplayItem::Kind::Restore)
                stack.pop_back();
            else if (item.kind == DisplayItem::Kind::Rect && item.w == 30) {
                std::string s;
                for (const DisplayItem* c : stack)
                    if (c->kind == DisplayItem::Kind::Clip)
                        s += std::to_string(int(c->y)) + "+" + std::to_string(int(c->h)) + ";";
                clips += "[" + s + "]";
            }
        CHECK_EQ(clips, "[][0+20;][20+20;]");  // (the z-index auto box goes first)
    }
    {
        // A transform turns about its transform-origin: the center, a point by lengths or by keywords in either order.
        Page p("<style>body{margin:0} div{width:100px;height:20px;transform:rotate(-90deg)}</style><div></div>"
               "<div style='transform-origin:0 100%'></div><div style='transform-origin:bottom left'></div>"
               "<div style='transform-origin:right 5px 3px'></div><div style='-webkit-transform-origin:top'></div>"
               "<div style='transform-origin:left left'></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string moves;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Transform)
                moves += std::to_string(std::lround(item.m[4])) + "," + std::to_string(std::lround(item.m[5])) + " ";
        CHECK_EQ(moves, "40,60 -40,40 -60,60 35,165 -30,130 -60,160 ");
    }
    {
        // The functions of a transform apply in their order; skew; a percentage of a translation after a rotation.
        Page p("<style>body{margin:0} div{width:100px;height:20px;transform-origin:0 0}</style>"
               "<div style='transform:translateX(10px) rotate(90deg)'></div><div style='transform:rotate(90deg) translateX(10px)'></div>"
               "<div style='transform:skewX(45deg)'></div><div style='transform:rotate(90deg) translate(-50%, 50%) scale(2)'></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string ms;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Transform) {
                for (int i = 0; i < 6; ++i)
                    ms += std::to_string(std::lround(item.m[i])) + (i < 5 ? "," : " ");
            }
        CHECK_EQ(ms, "0,1,-1,0,10,0 0,1,-1,0,20,30 1,0,1,1,-40,0 0,2,-2,0,110,10 ");
    }
    {
        // The translate, rotate and scale properties, in this order before transform, about the transform-origin.
        Page p("<style>body{margin:0} div{width:100px;height:40px}</style><div style='translate:10px 20px'></div>"
               "<div style='rotate:90deg'></div><div style='translate:50%;scale:2'></div>"
               "<div style='rotate:90deg;transform:translateX(10px)'></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string ms;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Transform) {
                for (int i = 0; i < 6; ++i)
                    ms += std::to_string(std::lround(item.m[i])) + (i < 5 ? "," : " ");
            }
        CHECK_EQ(ms, "1,0,0,1,10,20 0,1,-1,0,110,10 2,0,0,2,0,-100 0,1,-1,0,190,100 ");
    }
    {
        // A nested <svg> clips its shapes to its viewport, unless overflow is visible.
        Page p("<style>body{margin:0}</style><svg width=100 height=100><svg x=5 y=5 width=10 height=10>"
               "<rect width=20 height=20 /></svg><svg x=50 width=10 height=10 overflow=visible><rect width=20 height=20 /></svg></svg>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string clips;
        std::vector<const DisplayItem*> stack;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Clip || item.kind == DisplayItem::Kind::Opacity ||
                item.kind == DisplayItem::Kind::Transform)
                stack.push_back(&item);
            else if (item.kind == DisplayItem::Kind::Restore)
                stack.pop_back();
            else if (item.kind == DisplayItem::Kind::Path) {
                const DisplayItem* c = stack.empty() ? nullptr : stack.back();
                clips += c && c->kind == DisplayItem::Kind::Clip ? std::to_string(int(c->x)) + "," + std::to_string(int(c->y)) + " " +
                                                                     std::to_string(int(c->w)) + "x" + std::to_string(int(c->h)) + ";"
                                                                 : std::string("none;");
            }
        CHECK_EQ(clips, "5,5 10x10;0,0 100x100;");
    }
    {
        // A fill that is a <pattern>: a clip to the shape, then the tiles that cover it (4 here), each with its clip.
        Page p("<style>body{margin:0}</style><svg width=100 height=100><pattern id=p width=20 height=20 patternUnits=userSpaceOnUse>"
               "<circle cx=10 cy=10 r=5 /></pattern><rect width=40 height=40 fill='url(#p)' /></svg>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        int clips = 0, paths = 0;
        for (const DisplayItem& item : list.items) {
            clips += item.kind == DisplayItem::Kind::ClipPath;
            paths += item.kind == DisplayItem::Kind::Path;
        }
        CHECK(clips == 5);
        CHECK(paths == 4);
    }
    {
        // mask="url(#id)" in SVG: a Mask item, then the items of the <mask> (a clip to its area, a shape, a restore),
        // then the element, then a restore. (The last restore ends the clip of the <svg>.)
        Page p("<style>body{margin:0}</style><svg width=100 height=100><mask id=k><circle cx=50 cy=50 r=20 fill=white /></mask>"
               "<rect width=100 height=100 mask='url(#k)' /></svg>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string order;
        for (const DisplayItem& item : list.items)
            order += item.kind == DisplayItem::Kind::Mask       ? "mask" + std::to_string(item.index) + " "
                     : item.kind == DisplayItem::Kind::ClipPath ? "clip "
                     : item.kind == DisplayItem::Kind::Path     ? "path "
                     : item.kind == DisplayItem::Kind::Restore  ? "restore "
                                                                : "";
        CHECK_EQ(order, "mask3 clip path restore path restore restore ");
    }
    {
        // A meter: a 12px bar; green in the best part of its range, yellow next to it, red after that. A color field
        // shows the color of its value.
        Page p("<style>body{margin:0}</style><meter value=.9 low=.3 high=.8 optimum=.9></meter><meter value=.5 low=.3 high=.8 optimum=.9></meter>"
               "<meter value=.2 low=.3 high=.8 optimum=.9></meter><input type=color value='#3366cc'>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string colors;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Rect && item.color.a == 255 && item.color.r != 229 && item.h <= 19)
                colors += std::to_string(item.color.r) + "," + std::to_string(item.color.g) + "," + std::to_string(item.color.b) + "/" +
                          std::to_string(int(item.h)) + " ";
        CHECK_EQ(colors, "52,199,89/12 255,204,0/12 255,59,48/12 51,102,204/19 ");
    }
    {
        // clip-path="url(#id)" in SVG: a clip to the shapes of the <clipPath>, around the element; the shapes draw nothing.
        Page p("<style>body{margin:0}</style><svg width=100 height=100><clipPath id=c><rect x=10 y=10 width=20 height=20 />"
               "<circle cx=60 cy=60 r=10 /></clipPath><rect width=100 height=100 clip-path='url(#c)' /><rect width=5 height=5 /></svg>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string order;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::ClipPath) {
                const DisplayPath& path = list.paths[item.index];
                // (A rect is a move, 3 lines and a close; a circle a move, 4 curves and a close.)
                order += "clip" + std::to_string(path.verbCount) + " ";
            } else if (item.kind == DisplayItem::Kind::Path) {
                order += "path ";
            } else if (item.kind == DisplayItem::Kind::Restore) {
                order += "restore ";
            }
        CHECK_EQ(order, "clip11 path restore path restore ");
    }
    {
        // <image> in SVG: the picture of its href, fitted into its box (here 40x20 into 100x100: 100x50, centered).
        Page p("<style>body{margin:0}</style><svg width=200 height=200><image href='http://test/pic.png' x=10 y=20 width=100 height=100 /></svg>");
        PaintOptions options;
        std::string asked;
        options.image = [&](const char* url) {
            asked = url;
            auto image = std::make_shared<platform::Image>();
            image->width = 40;
            image->height = 20;
            return image;
        };
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), options, list);
        std::string placed;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Image)
                placed += std::to_string(std::lround(item.x)) + "," + std::to_string(std::lround(item.y)) + " " +
                          std::to_string(std::lround(item.w)) + "x" + std::to_string(std::lround(item.h));
        CHECK_EQ(placed, "10,45 100x50");
        CHECK_EQ(asked, "http://test/pic.png");
    }
    {
        // Markers: the <marker> is drawn at the vertices of a line, turned along it, in units of the stroke width.
        Page p("<style>body{margin:0}</style><svg width=100 height=100><marker id=m markerWidth=4 markerHeight=4 refX=2 refY=2 orient=auto overflow=visible>"
               "<rect width=4 height=4 /></marker><polyline points='10,10 50,10 50,50' fill=none stroke=black stroke-width=2"
               " marker-start='url(#m)' marker-mid='url(#m)' marker-end='url(#m)' /></svg>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string boxes;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Path && list.paths[item.index].fill.a)
                boxes += std::to_string(std::lround(item.x)) + "," + std::to_string(std::lround(item.y)) + " " +
                         std::to_string(std::lround(item.w)) + "x" + std::to_string(std::lround(item.h)) + ";";
        // (8 px squares; the one at the corner is turned by 45 degrees.)
        CHECK_EQ(boxes, "6,6 8x8;44,4 11x11;46,46 8x8;");
    }
    {
        // A gradient is sized, placed and repeated as background-size, -position and -repeat say.
        Page p("<style>body{margin:0} div{width:100px;height:40px;background-image:linear-gradient(red,blue)}</style><div></div>"
               "<div style='background-size:400% 2px;background-position:left 100% top 100%;background-repeat:no-repeat'></div>"
               "<div style='background-size:30px 20px'></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string tiles;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Gradient)
                tiles += std::to_string(std::lround(item.x)) + "," + std::to_string(std::lround(item.y)) + " " +
                         std::to_string(std::lround(item.w)) + "x" + std::to_string(std::lround(item.h)) + ";";
        CHECK_EQ(tiles, "0,0 100x40;-300,78 400x2;0,80 30x20;30,80 30x20;60,80 30x20;90,80 30x20;0,100 30x20;30,100 30x20;"
                        "60,100 30x20;90,100 30x20;");
    }
    {
        // Text of no color over a background clipped to it: in the gradient's mean color, and no background box.
        Page p("<style>body{margin:0} h1{background:linear-gradient(rgb(0,0,100),rgb(0,0,200));background-clip:text;"
               "color:transparent} h2{background:rgb(0,0,50);-webkit-background-clip:text;color:transparent}</style>"
               "<h1><span>Gift</span></h1><h2>G</h2>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string kinds;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Gradient)
                kinds += "gradient;";
            else if (item.kind == DisplayItem::Kind::Text)
                kinds += "text " + std::to_string(item.color.b) + "," + std::to_string(item.color.a) + ";";
        CHECK_EQ(kinds, "text 150,255;text 50,255;");
    }
    {
        // A mask shows nothing outside the border box of its element, also of a positioned descendant.
        Page p("<style>body{margin:0} #m{display:inline-block;position:relative;width:50px;height:20px;"
               "mask-image:linear-gradient(black,transparent)} #a{position:absolute;top:100%;left:0;width:50px;height:20px;"
               "background:rgb(0,0,7)}</style><span id=m><div id=a></div></span>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string clips;
        std::vector<const DisplayItem*> stack;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Clip || item.kind == DisplayItem::Kind::Opacity ||
                item.kind == DisplayItem::Kind::Transform || item.kind == DisplayItem::Kind::Mask)
                stack.push_back(&item);
            else if (item.kind == DisplayItem::Kind::Restore)
                stack.pop_back();
            else if (item.kind == DisplayItem::Kind::Rect && item.color.b == 7) {
                const DisplayItem* c = stack.empty() ? nullptr : stack.back();
                clips += c && c->kind == DisplayItem::Kind::Mask ? std::to_string(int(c->x)) + "," + std::to_string(int(c->y)) + " " +
                                                                     std::to_string(int(c->w)) + "x" + std::to_string(int(c->h)) + ";"
                                                                 : std::string("none;");
            }
        CHECK_EQ(clips, "0,0 50x20;");
    }
    {
        // The ::placeholder color and opacity.
        Page p("<style>#b::placeholder{color:rgb(0,0,9)} #c::placeholder{opacity:0.5}</style>"
               "<input placeholder=a><input id=b placeholder=b><input id=c placeholder=c><input id=d value=d placeholder=x>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string colors;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Text)
                colors += std::to_string(item.color.r) + "," + std::to_string(item.color.b) + "," + std::to_string(item.color.a) + " ";
        CHECK_EQ(colors, "117,117,255 0,9,255 117,117,128 0,0,255 ");
    }
    {
        // Nested flex containers lay out each box a few times, not twice per level: an item laid out or measured in
        // the same space again keeps its layout.
        std::string column, row;
        for (int i = 0; i < 16; ++i) {
            column += "<div class=c>";
            row += "<div class=r>";
        }
        column += "<i id=cl>x</i>";
        row += "<i id=rl>x</i>";
        for (int i = 0; i < 16; ++i) {
            column += "</div>";
            row += "</div>";
        }
        Page p("<style>body{margin:0} .c{display:flex;flex-direction:column;padding:1px} .r{display:flex;padding:1px;min-height:10px}"
               " i{display:block;width:20px;height:5px}</style>" + column + row);
        CHECK_EQ(p.rect("#cl"), "16,16 20x5");
        CHECK_EQ(p.rect("#rl"), "16,53 20x5");
        CHECK(p.result.boxLayouts < 200);
    }
    {
        // A fixed table layout: the <col> widths are the column widths, whatever the cells hold; a <col> without a
        // width takes the rest, which can be nothing.
        Page p("<style>body{margin:0} table{table-layout:fixed;border-collapse:collapse;width:max(100%, 300px)} td{padding:0 12px;white-space:nowrap}</style>"
               "<div style='width:200px'><table id=t><colgroup><col style='width:100px'><col style='width:200px'><col></colgroup>"
               "<tr><td id=a>a long text that does not fit in the column</td><td id=b>b</td><td id=c></td></tr></table></div>");
        CHECK_EQ(p.rect("#t"), "0,0 300x16");
        CHECK_EQ(p.rect("#a"), "0,0 100x16");
        CHECK_EQ(p.rect("#b"), "100,0 200x16");
    }
    {
        // An item of a column flex box with a set height does not shrink below its content (min-height: auto).
        Page p("<style>body{margin:0} #f{display:flex;flex-direction:column;height:50px} i{display:block;height:40px}</style>"
               "<div id=f><div id=a><i></i></div><div id=b style='flex:1;min-height:0'><i></i></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x40");
        CHECK_EQ(p.rect("#b"), "0,40 800x10");
    }
    {
        // In a column flex box of auto height too: an item with flex-basis 0 is as high as its content, unless it
        // scrolls (its automatic minimum is then 0).
        Page p("<style>body{margin:0} .f{display:flex;flex-direction:column;gap:10px} .g{flex:1 1 0px} i{display:block;height:40px}"
               "</style><div class=f id=f><div class=g id=a><i></i></div><div id=b><i></i></div></div>"
               "<div class=f><div class=g id=c style='overflow:hidden'><i></i></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x40");
        CHECK_EQ(p.rect("#b"), "0,50 800x40");
        CHECK_EQ(p.rect("#f"), "0,0 800x90");
        CHECK_EQ(p.rect("#c"), "0,90 800x0");
    }
    {
        // aspect-ratio gives a definite height: to percent heights in an item of a column flex box of auto height, and
        // to a flex or grid container.
        Page p("<style>body{margin:0}</style><div style='display:flex;flex-direction:column;width:400px'>"
               "<div id=a style='aspect-ratio:2/1'><div id=b style='height:100%'></div></div></div>"
               "<div id=c style='width:300px;aspect-ratio:3/1;display:flex'><div id=d style='height:50%;width:10px'></div></div>"
               "<div id=e style='width:300px;aspect-ratio:3/1;display:grid'><div id=f></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 400x200");
        CHECK_EQ(p.rect("#b"), "0,0 400x200");
        CHECK_EQ(p.rect("#c"), "0,200 300x100");
        CHECK_EQ(p.rect("#d"), "0,200 10x50");
        CHECK_EQ(p.rect("#e"), "0,300 300x100");
        CHECK_EQ(p.rect("#f"), "0,300 300x100");
    }
    {
        // A column flex box of auto height with a min-height: the items flex in the clamped height.
        Page p("<style>body{margin:0}</style><div style='display:flex;flex-direction:column;min-height:500px'>"
               "<div id=a style='height:50px'></div><div id=b style='flex:1'><div style='height:100px'></div></div></div>"
               "<div style='display:flex;flex-direction:column;max-height:100px'><div id=c style='flex:1 1 300px'></div></div>"
               "<div style='display:flex;flex-direction:column;min-height:200px;justify-content:center'><div id=d style='height:50px'></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x50");
        CHECK_EQ(p.rect("#b"), "0,50 800x450");
        CHECK_EQ(p.rect("#c"), "0,500 800x100");
        CHECK_EQ(p.rect("#d"), "0,675 800x50");
    }
    {
        // A column flex item that is a column flex box: its items flex in the height that its own flexing gave it.
        Page p("<style>body{margin:0}</style><div style='display:flex;flex-direction:column;min-height:500px'>"
               "<div id=a style='flex:1;display:flex;flex-direction:column'><div id=b style='flex:1'></div><div style='height:20px'></div></div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 800x500");
        CHECK_EQ(p.rect("#b"), "0,0 800x480");
    }
    {
        // The hit test follows the paint order: a flex item with a z-index is over a positioned box after it, and a
        // box with a z-index in a positioned box without one is over a later positioned box.
        Page p("<style>body{margin:0} #w{display:flex;position:fixed;left:0;top:0;width:100px;height:100px} #back{position:absolute;inset:0}"
               " #pane{z-index:5;width:50px;height:50px} #pos{position:relative;width:100px;height:20px;margin-top:200px}"
               " #sash{position:absolute;z-index:5;top:0;right:-3px;width:6px;height:20px} #late{position:relative;width:100px;height:20px;margin:-20px 0 0 100px}</style>"
               "<div id=w><div id=pane></div><div id=back></div></div><div id=pos><div id=sash></div></div><div id=late></div>");
        auto at = [&](float x, float y) {
            const HitResult hit = hitTest(p.result.root, x, y, platform::headlessPlatform());
            return hit.box && hit.box->element ? std::string(hit.box->element->attribute(names::id)) : std::string();
        };
        CHECK_EQ(at(10, 10), "pane");
        CHECK_EQ(at(80, 80), "back");
        CHECK_EQ(at(98, 210), "sash");
        CHECK_EQ(at(101, 210), "sash");
        CHECK_EQ(at(110, 210), "late");
    }
    {
        // The hit test follows the transforms: the box counts where it shows, not where layout put it.
        Page p("<style>body{margin:0} div{position:absolute;width:100px;height:100px}</style><div id=under style='left:0;top:0'></div>"
               "<div id=moved style='left:50%;top:300px;transform:translate(-50%,-50%)'><div id=inner style='left:10px;top:10px;width:10px;height:10px'></div></div>"
               "<div id=turned style='left:600px;top:0;height:20px;transform:rotate(90deg)'></div>"
               "<div id=large style='left:0;top:400px;transform-origin:0 0;transform:scale(2)'><div id=child style='left:50px;top:0;width:50px;transform:translateX(10px)'></div></div>"
               "<div id=gone style='left:0;top:0;transform:scale(0)'></div>");
        auto at = [&](float x, float y) {
            const HitResult hit = hitTest(p.result.root, x, y, platform::headlessPlatform());
            return hit.box && hit.box->element ? std::string(hit.box->element->attribute(names::id)) + "|" + std::to_string(std::lround(hit.localX)) + "," + std::to_string(std::lround(hit.localY))
                                               : std::string();
        };
        CHECK_EQ(at(400, 260), "moved|50,10");
        CHECK_EQ(at(365, 265), "inner|5,5");
        CHECK_EQ(at(480, 380).substr(0, 5), "|480,");  // (where layout put the box)
        CHECK_EQ(at(650, 50), "turned|90,10");
        CHECK_EQ(at(650, 0).substr(0, 7), "turned|");
        CHECK_EQ(at(610, 10).substr(0, 1), "|");
        CHECK_EQ(at(110, 410), "large|55,5");
        CHECK_EQ(at(126, 410), "child|3,5");
        CHECK_EQ(at(216, 410), "child|48,5");
        CHECK_EQ(at(50, 50), "under|50,50");
    }
    {
        // A list of shadows: the first is on top, so it is the last in the display list. A partial rounded border.
        Page p("<style>body{margin:0} div{width:50px;height:50px;box-shadow:0 1px 2px red, 0 2px 4px 1px blue}</style><div></div>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        std::string shadows;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Shadow)
                shadows += std::to_string(int(item.blur)) + (item.color.r ? "r " : "b ");
        CHECK_EQ(shadows, "4b 2r ");
    }
    {
        // The body's background is the canvas's.
        Page p("<body style='margin:10px;background:#102030'>x");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        CHECK(list.background.r == 16);
    }
    {
        // clip: rect() without an area hides an absolutely positioned box.
        Page p("<style>i{position:absolute;clip:rect(0 0 0 0)}</style><i>hidden</i><b>shown</b>");
        DisplayList list;
        paintDocument(p.result.root, platform::headlessPlatform(), PaintOptions{}, list);
        CHECK(list.text.find("hidden") == std::string::npos);
        CHECK(list.text.find("shown") != std::string::npos);
    }
    {
        // An empty text field without a placeholder is one line high, also when its height is auto.
        Page p("<style>body{margin:0} input{display:block;border:0;padding:0;height:auto;min-height:0;line-height:24px}</style><input id=i>");
        CHECK_EQ(p.rect("#i").substr(p.rect("#i").find('x')), "x24");
    }
    {
        // A percentage height of an inline-block is a part of the height of its containing block, when that is known.
        Page p("<style>body{margin:0}</style><div style='height:80px'><span id=a style='display:inline-block;width:20px;height:50%'></span>"
               "<span id=b style='display:inline-flex;width:20px;height:100%'></span></div>"
               "<div><span id=c style='display:inline-block;width:20px;height:50%'></span></div>");
        CHECK_EQ(p.rect("#a").substr(p.rect("#a").find('x')), "x40");
        CHECK_EQ(p.rect("#b").substr(p.rect("#b").find('x')), "x80");
        CHECK_EQ(p.rect("#c").substr(p.rect("#c").find('x')), "x0");
    }
    {
        // A min-content column has the min-content width of its item; a smaller min-width of the item does not shrink it.
        Page p("<style>body{margin:0} i{display:inline-block;width:60px;height:10px}</style>"
               "<div style='display:grid;grid-template-columns:min-content min-content;justify-content:center;width:400px'>"
               "<a id=a style='display:block;min-width:10px;padding:0 5px;white-space:nowrap'><i></i></a>"
               "<a id=b style='display:block;min-width:100px;padding:0 5px'><i></i></a></div>");
        CHECK_EQ(p.rect("#a"), "110,0 70x10");
        CHECK_EQ(p.rect("#b"), "180,0 110x10");
    }
    {
        // A percentage height of a grid item is a part of the height of its grid area.
        Page p("<style>body{margin:0}</style><div style='display:grid;height:200px;width:100px'>"
               "<div id=a style='grid-area:1/1;height:100%'></div><div id=b style='grid-area:1/1;height:50%'>x</div></div>");
        CHECK_EQ(p.rect("#a"), "0,0 100x200");
        CHECK_EQ(p.rect("#b"), "0,0 100x100");
    }
    {
        // A <button> that is taller than its content has the content in its middle; a flex button aligns as flex says.
        Page p("<!doctype html><style>body{margin:0} button{display:block;border:0;padding:0;margin:0;width:100px} i{display:block;height:10px}</style>"
               "<button style='height:60px'><i id=a></i></button><button style='min-height:40px'><i id=b></i><i id=c></i></button>"
               "<button style='display:flex;height:60px'><i id=d></i></button>");
        CHECK_EQ(p.rect("#a"), "0,25 100x10");
        CHECK_EQ(p.rect("#b"), "0,70 100x10");
        CHECK_EQ(p.rect("#c"), "0,80 100x10");
        CHECK_EQ(p.rect("#d"), "0,100 0x10");
    }
    {
        // A <br> has a box of no width at the end of its line, as tall as its font. A leading of 3 px (19 - 16): 1 px
        // of it is above the text and 2 px below.
        Page p("<!doctype html><body style='margin:0;font-size:16px;line-height:19px'>one<br id=a>two<br id=b>");
        CHECK_EQ(p.rect("#a"), "24,1 0x16");
        CHECK_EQ(p.rect("#b"), "24,20 0x16");
    }
    {
        // vertical-align: super and sub: a third and a fifth of the font size of the parent, and 1px, as in Safari.
        Page p("<!doctype html><body style='margin:0;font-size:30px;line-height:60px'>"
               "<span id=a>x</span><span id=b style='vertical-align:super'>x</span><span id=c style='vertical-align:sub'>x</span>");
        const auto top = [&](const char* id) { return std::stof(p.rect(id).substr(p.rect(id).find(',') + 1)); };
        CHECK(std::abs(top("#a") - top("#b") - 11) < 0.01f);
        CHECK(std::abs(top("#c") - top("#a") - 7) < 0.01f);
        // Quirks mode: a line with only a raised inline box is as tall as that box.
        Page q("<body style='margin:0'><div id=d><span id=s style='vertical-align:super'>x</span></div>"
               "<div id=e><span style='vertical-align:sub'>x</span></div>");
        CHECK_EQ(q.rect("#d"), "0,0 800x" + q.rect("#s").substr(q.rect("#s").find('x') + 1));
        CHECK_EQ(q.rect("#e"), "0,16 800x16");
    }
    {
        // CSS counters (a character is 8px wide): counter-reset, counter-increment and counter-set count in the order of
        // the tree; counter() gives the innermost counter in a counter style, counters() all of them. A counter ends
        // with the parent of the element that made it. An element with no box does not count.
        Page p("<!doctype html><style>body{margin:0;counter-reset:s} b,u{display:inline-block} b{counter-increment:s}"
               "b::before{content:counter(s, upper-roman)} .h{display:none}"
               "ol{counter-reset:i;list-style:none;margin:0;padding:0} li{counter-increment:i} u::before{content:counters(i, '.') '-' counter(none)}"
               "i{display:inline-block;counter-set:s 26} i::before{counter-increment:s 2;content:'<' counter(s, lower-alpha) '>'}</style>"
               "<b id=a></b><b id=b></b><b class=h></b><b id=c></b>"
               "<ol><li><u id=d></u></li><li><ol><li></li><li><u id=e></u></li></ol><u id=f></u></li></ol><i id=g></i><b id=h></b>");
        CHECK_EQ(p.rect("#a"), "0,0 8x16");    // I
        CHECK_EQ(p.rect("#b"), "8,0 16x16");   // II
        CHECK_EQ(p.rect("#c"), "24,0 24x16");  // III
        CHECK_EQ(p.rect("#d"), "0,16 24x16");  // 1-0
        CHECK_EQ(p.rect("#e"), "0,32 40x16");  // 2.2-0
        CHECK_EQ(p.rect("#f"), "0,48 40x16");  // 2.2-0: the counter of the inner list lives to the end of the item
        CHECK_EQ(p.rect("#g").substr(p.rect("#g").find(' ')), " 32x16");  // <ab>: 26 and 2
        CHECK_EQ(p.rect("#h").substr(p.rect("#h").find(' ')), " 32x16");  // XXIX
    }
    {
        // font-variant: small-caps: the lowercase letters are capitals at 70% of the font size (a character is half an
        // em wide: 8px, and 5.6px for a small one).
        Page p("<!doctype html><body style='margin:0;font-variant:small-caps'><span id=a>abc</span><span id=b>Ab 1c</span>"
               "<span id=c style='font-variant:normal'>abc</span><span id=d style='letter-spacing:1px'>ab</span>");
        CHECK_EQ(p.rect("#a"), "0,0 16.8x16");
        CHECK_EQ(p.rect("#b"), "16.8,0 35.2x16");
        CHECK_EQ(p.rect("#c"), "52,0 24x16");
        CHECK_EQ(p.rect("#d"), "76,0 13.2x16");
        DisplayList list;
        PaintOptions options;
        options.viewportWidth = 200;
        options.viewportHeight = 100;
        paintDocument(p.result.root, platform::headlessPlatform(), options, list);
        std::string texts;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Text)
                texts += list.text.substr(item.textOffset, item.textLength) + "@" + formatNumber(std::round(double(item.x) * 10) / 10) + "|";
        CHECK_EQ(texts, "ABC@0|A@16.8|B@24.8| 1@30.4|C@46.4|abc@52|AB@76|");
    }
    {
        // A table column with a width in percent whose content needs more than that part keeps the width of its
        // content; the other columns with a percent share the rest (the group and the list of a Wikipedia navbox).
        Page p("<!doctype html><style>body{margin:0} table{border-spacing:0;width:400px} td{padding:0}</style>"
               "<table><tr><td id=a style='width:1%;white-space:nowrap'>0123456789</td><td id=b style='width:100%'>x</td></tr></table>"
               "<table><tr><td id=c style='width:30%'>x</td><td id=d style='width:30%'>x</td><td id=e>x</td></tr></table>");
        CHECK_EQ(p.rect("#a"), "0,0 80x16");
        CHECK_EQ(p.rect("#b"), "80,0 320x16");
        CHECK_EQ(p.rect("#c"), "0,16 120x16");
        CHECK_EQ(p.rect("#d"), "120,16 120x16");
        CHECK_EQ(p.rect("#e"), "240,16 160x16");
    }
    {
        // Image layers of a background: the list of each property has a value for each layer; the last layer is drawn
        // first. A list that is shorter starts again. A mask has the layers too.
        Page p("<!doctype html><style>body{margin:0} div{width:100px;height:50px}"
               "#a{background:linear-gradient(#f00,#f00) no-repeat 10px 5px / 20px 10px, linear-gradient(#00f,#00f) no-repeat right bottom / 30px 30px, #eee}"
               "#b{background-image:linear-gradient(#f00,#f00),linear-gradient(#00f,#00f),linear-gradient(#0f0,#0f0);"
               "background-size:10px 10px,20px 20px;background-repeat:no-repeat;background-position:0 0,right 5px top 5px}"
               "#c{background:#0a0;mask:linear-gradient(#000,#000) no-repeat 0 0 / 10px 10px, linear-gradient(#000,#000) no-repeat 50px 20px / 10px 10px}</style>"
               "<div id=a></div><div id=b></div><div id=c></div>");
        DisplayList list;
        PaintOptions options;
        options.viewportWidth = 200;
        options.viewportHeight = 200;
        paintDocument(p.result.root, platform::headlessPlatform(), options, list);
        std::string gradients;
        int inMask = -1;
        for (const DisplayItem& item : list.items) {
            if (item.kind == DisplayItem::Kind::Mask)
                inMask = int(item.index);
            if (item.kind == DisplayItem::Kind::Gradient)
                gradients += formatNumber(item.x) + "," + formatNumber(item.y) + " " + formatNumber(item.w) + "x" + formatNumber(item.h) + "|";
        }
        CHECK_EQ(gradients, "70,20 30x30|10,5 20x10|"            // a: the blue one, then the red one over it
                            "0,50 10x10|75,55 20x20|0,50 10x10|"  // b: the third layer has the size and place of the first
                            "50,120 10x10|0,100 10x10|");         // c: the two layers of the mask
        CHECK(inMask > 0);
    }
    {
        // A mask layer in its own box (mask-origin, mask-clip), and on the layer under it with mask-composite: a ring.
        Page p("<!doctype html><style>body{margin:0} div{width:100px;height:40px;padding:4px;background:#0a0;"
               "mask:linear-gradient(#000 0 0) content-box,linear-gradient(#000 0 0);mask-composite:exclude}</style><div></div>");
        DisplayList list;
        PaintOptions options;
        options.viewportWidth = 200;
        options.viewportHeight = 200;
        paintDocument(p.result.root, platform::headlessPlatform(), options, list);
        std::string order;
        for (const DisplayItem& item : list.items) {
            const auto box = [&] {
                return formatNumber(item.x) + "," + formatNumber(item.y) + " " + formatNumber(item.w) + "x" + formatNumber(item.h);
            };
            order += item.kind == DisplayItem::Kind::Mask       ? "mask" + std::to_string(item.index) + " "
                     : item.kind == DisplayItem::Kind::Opacity  ? "layer" + std::to_string(int(item.composite)) + " "
                     : item.kind == DisplayItem::Kind::Clip     ? "clip " + box() + " "
                     : item.kind == DisplayItem::Kind::Gradient ? "gradient " + box() + " "
                     : item.kind == DisplayItem::Kind::Restore  ? "restore "
                                                                : "";
        }
        // The bottom layer fills the border box; the top one, in the content box, takes away what it covers (xor: 3).
        CHECK_EQ(order, "mask4 gradient 0,0 108x48 layer3 gradient 4,4 100x40 restore restore ");
    }
    {
        // A cell over two columns that needs more than they have: the columns grow in the proportions of their
        // preferred widths (16 and 32), and the spacing between them is a part of the cell.
        Page p("<!doctype html><style>body{margin:0} table{border-spacing:3px} td{padding:0}</style>"
               "<table id=t><tr><td colspan=2><div style='width:100px;height:5px'></div></td></tr><tr><td id=a>aa</td><td id=b>bbbb</td></tr></table>");
        CHECK_EQ(p.rect("#t"), "0,0 106x30");
        CHECK_EQ(p.rect("#a"), "3,11 32.33x16");
        CHECK_EQ(p.rect("#b"), "38.33,11 64.67x16");
    }
    {
        // As Safari: text that cannot wrap and has a space in it stays on the line when it is too wide by no more than
        // that space (8px). A word without a space does not.
        Page p("<!doctype html><style>body{margin:0} div{width:60px} span{white-space:nowrap}</style>"
               "<div>xx <span id=a>ab cd</span></div><div style='width:55px'>xx <span id=b>ab cd</span></div>"
               "<div>xx <span id=c>abcde</span></div>");
        CHECK_EQ(p.rect("#a"), "24,0 40x16");
        CHECK_EQ(p.rect("#b"), "0,32 40x16");
        CHECK_EQ(p.rect("#c"), "0,64 40x16");
    }
    {
        // word-spacing: a space and a no-break space get it; the painter gives a text item for each word.
        Page p("<!doctype html><body style='margin:0;word-spacing:4px'><span id=a>a b&nbsp;c</span>");
        CHECK_EQ(p.rect("#a"), "0,0 48x16");
        DisplayList list;
        PaintOptions options;
        options.viewportWidth = 200;
        options.viewportHeight = 100;
        paintDocument(p.result.root, platform::headlessPlatform(), options, list);
        std::string at;
        for (const DisplayItem& item : list.items)
            if (item.kind == DisplayItem::Kind::Text)
                at += formatNumber(item.x) + "|";
        CHECK_EQ(at, "0|20|40|");
    }
    {
        // cullDisplayList: what is outside the viewport or its clip goes, with the groups that then draw nothing; a
        // layer of opacity gets the bounds of its content.
        Page p("<!doctype html><style>body{margin:0} div{height:50px}</style>"
               "<div style='background:red'></div><div style='opacity:.5;width:40px;margin-left:20px;background:blue'></div>"
               "<div style='overflow:hidden;height:20px'><p style='margin:30px 0 0;height:10px;background:green'></p></div>"
               "<div style='margin-top:500px;opacity:.5;background:red'>below</div><div style='opacity:0;background:red'></div>");
        DisplayList list;
        PaintOptions options;
        options.viewportWidth = 200;
        options.viewportHeight = 300;
        paintDocument(p.result.root, platform::headlessPlatform(), options, list);
        const std::size_t before = list.items.size();
        cullDisplayList(list);
        std::string kinds;
        const DisplayItem* layer = nullptr;
        for (const DisplayItem& item : list.items) {
            kinds += "RBTIGSLCOXrPKM"[int(item.kind)];
            if (item.kind == DisplayItem::Kind::Opacity)
                layer = &item;
        }
        CHECK(before > list.items.size());
        CHECK_EQ(kinds, "RORr");
        CHECK(layer && layer->x == 19 && layer->y == 49 && layer->w == 42 && layer->h == 52);
    }
    return check::finish("layout");
}
