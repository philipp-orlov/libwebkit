// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "css/values.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "base/string.hpp"

namespace webkit::css {

namespace {

struct NamedColor
{
    const char* name;
    std::uint32_t rgb;
};

// Sorted for a binary search.
const NamedColor kNamedColors[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff}, {"aquamarine", 0x7fffd4},
    {"azure", 0xf0ffff}, {"beige", 0xf5f5dc}, {"bisque", 0xffe4c4}, {"black", 0x000000},
    {"blanchedalmond", 0xffebcd}, {"blue", 0x0000ff}, {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a},
    {"burlywood", 0xdeb887}, {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00}, {"chocolate", 0xd2691e},
    {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed}, {"cornsilk", 0xfff8dc}, {"crimson", 0xdc143c},
    {"cyan", 0x00ffff}, {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b}, {"darkgoldenrod", 0xb8860b},
    {"darkgray", 0xa9a9a9}, {"darkgreen", 0x006400}, {"darkgrey", 0xa9a9a9}, {"darkkhaki", 0xbdb76b},
    {"darkmagenta", 0x8b008b}, {"darkolivegreen", 0x556b2f}, {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc},
    {"darkred", 0x8b0000}, {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f}, {"darkslateblue", 0x483d8b},
    {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f}, {"darkturquoise", 0x00ced1}, {"darkviolet", 0x9400d3},
    {"deeppink", 0xff1493}, {"deepskyblue", 0x00bfff}, {"dimgray", 0x696969}, {"dimgrey", 0x696969},
    {"dodgerblue", 0x1e90ff}, {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0}, {"forestgreen", 0x228b22},
    {"fuchsia", 0xff00ff}, {"gainsboro", 0xdcdcdc}, {"ghostwhite", 0xf8f8ff}, {"gold", 0xffd700},
    {"goldenrod", 0xdaa520}, {"gray", 0x808080}, {"green", 0x008000}, {"greenyellow", 0xadff2f},
    {"grey", 0x808080}, {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4}, {"indianred", 0xcd5c5c},
    {"indigo", 0x4b0082}, {"ivory", 0xfffff0}, {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa},
    {"lavenderblush", 0xfff0f5}, {"lawngreen", 0x7cfc00}, {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6},
    {"lightcoral", 0xf08080}, {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2}, {"lightgray", 0xd3d3d3},
    {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3}, {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a},
    {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa}, {"lightslategray", 0x778899}, {"lightslategrey", 0x778899},
    {"lightsteelblue", 0xb0c4de}, {"lightyellow", 0xffffe0}, {"lime", 0x00ff00}, {"limegreen", 0x32cd32},
    {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000}, {"mediumaquamarine", 0x66cdaa},
    {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3}, {"mediumpurple", 0x9370db}, {"mediumseagreen", 0x3cb371},
    {"mediumslateblue", 0x7b68ee}, {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc},
    {"mediumvioletred", 0xc71585}, {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1},
    {"moccasin", 0xffe4b5}, {"navajowhite", 0xffdead}, {"navy", 0x000080}, {"oldlace", 0xfdf5e6},
    {"olive", 0x808000}, {"olivedrab", 0x6b8e23}, {"orange", 0xffa500}, {"orangered", 0xff4500},
    {"orchid", 0xda70d6}, {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98}, {"paleturquoise", 0xafeeee},
    {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9}, {"peru", 0xcd853f},
    {"pink", 0xffc0cb}, {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6}, {"purple", 0x800080},
    {"rebeccapurple", 0x663399}, {"red", 0xff0000}, {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1},
    {"saddlebrown", 0x8b4513}, {"salmon", 0xfa8072}, {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57},
    {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"silver", 0xc0c0c0}, {"skyblue", 0x87ceeb},
    {"slateblue", 0x6a5acd}, {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xfffafa},
    {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c}, {"teal", 0x008080},
    {"thistle", 0xd8bfd8}, {"tomato", 0xff6347}, {"turquoise", 0x40e0d0}, {"violet", 0xee82ee},
    {"wheat", 0xf5deb3}, {"white", 0xffffff}, {"whitesmoke", 0xf5f5f5}, {"yellow", 0xffff00},
    {"yellowgreen", 0x9acd32},
};

const NamedColor kSystemColors[] = {
    {"accentcolor", 0x0a64d6}, {"accentcolortext", 0xffffff}, {"activetext", 0xff0000}, {"buttonborder", 0x767676},
    {"buttonface", 0xc0c0c0}, {"buttontext", 0x000000}, {"canvas", 0xffffff}, {"canvastext", 0x000000},
    {"field", 0xffffff}, {"fieldtext", 0x000000}, {"graytext", 0x808080}, {"highlight", 0xb3d7ff},
    {"highlighttext", 0x000000}, {"linktext", 0x0000ee}, {"mark", 0xffff00}, {"marktext", 0x000000},
    {"selecteditem", 0x0a64d6}, {"selecteditemtext", 0xffffff}, {"visitedtext", 0x551a8b},
    {"-webkit-link", 0x0000ee}, {"-webkit-text", 0x000000}, {"windowtext", 0x000000}, {"window", 0xffffff},
    {"buttonhighlight", 0xffffff}, {"buttonshadow", 0x888888}, {"threeddarkshadow", 0x666666},
    {"menu", 0xffffff}, {"menutext", 0x000000}, {"infobackground", 0xfbfcc5}, {"infotext", 0x000000},
    {"threedface", 0xc0c0c0}, {"-webkit-focus-ring-color", 0x0a64d6},
};

// The system colors that differ in the dark color scheme.
const NamedColor kDarkSystemColors[] = {
    {"accentcolor", 0x0a84ff}, {"activetext", 0xff9e9e}, {"buttonborder", 0x8e8e93}, {"buttonface", 0x6b6b6b},
    {"buttontext", 0xffffff}, {"canvas", 0x1e1e1e}, {"canvastext", 0xffffff}, {"field", 0x1e1e1e}, {"fieldtext", 0xffffff},
    {"graytext", 0x7f7f7f}, {"highlight", 0x3f638b}, {"highlighttext", 0xffffff}, {"linktext", 0x9e9eff},
    {"visitedtext", 0xd0adf0}, {"-webkit-link", 0x9e9eff}, {"-webkit-text", 0xffffff}, {"windowtext", 0xffffff},
    {"window", 0x1e1e1e}, {"menu", 0x2a2a2a}, {"menutext", 0xffffff}, {"threedface", 0x6b6b6b},
    {"buttonhighlight", 0x8e8e93}, {"buttonshadow", 0x3b3b3b}, {"infotext", 0x000000},
};

bool lookupName(std::string_view name, Color& out, bool dark = false)
{
    std::string n = asciiLower(name);
    if (dark)
        for (const NamedColor& c : kDarkSystemColors)
            if (n == c.name) {
                out = Color::rgb(std::uint8_t(c.rgb >> 16), std::uint8_t(c.rgb >> 8), std::uint8_t(c.rgb));
                return true;
            }
    const NamedColor* b = std::begin(kNamedColors);
    const NamedColor* e = std::end(kNamedColors);
    const NamedColor* it = std::lower_bound(b, e, n, [](const NamedColor& c, const std::string& k) { return k > c.name; });
    if (it != e && n == it->name) {
        out = Color::rgb(std::uint8_t(it->rgb >> 16), std::uint8_t(it->rgb >> 8), std::uint8_t(it->rgb));
        return true;
    }
    for (const NamedColor& c : kSystemColors)
        if (n == c.name) {
            out = Color::rgb(std::uint8_t(c.rgb >> 16), std::uint8_t(c.rgb >> 8), std::uint8_t(c.rgb));
            return true;
        }
    return false;
}

std::uint8_t clampByte(double v) { return std::uint8_t(std::lround(std::clamp(v, 0.0, 255.0))); }

double hueToRgb(double m1, double m2, double h)
{
    if (h < 0)
        h += 1;
    if (h > 1)
        h -= 1;
    if (h * 6 < 1)
        return m1 + (m2 - m1) * h * 6;
    if (h * 2 < 1)
        return m2;
    if (h * 3 < 2)
        return m1 + (m2 - m1) * (2.0 / 3 - h) * 6;
    return m1;
}

// The arguments of a color function: numbers, percentages, angles, "none", separated by commas, spaces or "/".
struct Arg
{
    double value = 0;
    bool percent = false;
    bool angle = false;
    bool none = false;
};

bool readArgs(const Token* t, std::size_t n, std::vector<Arg>& args, int& slashAt)
{
    slashAt = -1;
    for (std::size_t k = 0; k < n;) {
        const Token& tok = t[k];
        if (tok.type == TokenType::Whitespace || tok.type == TokenType::Comma) {
            ++k;
            continue;
        }
        if (tok.type == TokenType::Delim && tok.delim == '/') {
            slashAt = int(args.size());
            ++k;
            continue;
        }
        Arg a;
        if (tok.type == TokenType::Number) {
            a.value = tok.number;
        } else if (tok.type == TokenType::Percentage) {
            a.value = tok.number;
            a.percent = true;
        } else if (tok.type == TokenType::Dimension) {
            double deg;
            if (!parseAngle(&tok, 1, deg))
                return false;
            a.value = deg;
            a.angle = true;
        } else if (tok.type == TokenType::Ident && equalsIgnoringCase(tok.text, "none")) {
            a.none = true;
        } else if (tok.type == TokenType::Function) {
            std::size_t end = valueEnd(t, k, n);
            double v;
            if (!parseNumber(t + k, end - k, v))
                return false;
            a.value = v;
            k = end;
            args.push_back(a);
            continue;
        } else {
            return false;
        }
        args.push_back(a);
        ++k;
    }
    return true;
}

}  // namespace

bool isNamedColor(std::string_view name)
{
    Color c;
    return lookupName(name, c) || equalsIgnoringCase(name, "transparent") || equalsIgnoringCase(name, "currentcolor");
}

std::size_t valueEnd(const Token* t, std::size_t begin, std::size_t end)
{
    std::size_t k = begin;
    while (k < end && t[k].type == TokenType::Whitespace)
        ++k;
    if (k >= end)
        return end;
    if (t[k].type != TokenType::Function && t[k].type != TokenType::LeftParen)
        return k + 1;
    int depth = 0;
    for (; k < end; ++k) {
        if (t[k].type == TokenType::Function || t[k].type == TokenType::LeftParen)
            ++depth;
        else if (t[k].type == TokenType::RightParen && --depth == 0)
            return k + 1;
    }
    return end;
}

bool parseColor(const Token* t, std::size_t n, Color& out, bool* currentColor, bool dark)
{
    while (n && t->type == TokenType::Whitespace) {
        ++t;
        --n;
    }
    while (n && t[n - 1].type == TokenType::Whitespace)
        --n;
    if (!n)
        return false;
    if (currentColor)
        *currentColor = false;
    const Token& first = t[0];
    if (first.type == TokenType::Hash && n == 1) {
        std::string_view h = first.text;
        for (char c : h)
            if (!isAsciiHex(c))
                return false;
        auto nib = [&](std::size_t i) { return std::uint8_t(hexValue(h[i])); };
        if (h.size() == 3 || h.size() == 4) {
            out = Color::rgb(nib(0) * 17, nib(1) * 17, nib(2) * 17, h.size() == 4 ? nib(3) * 17 : 255);
            return true;
        }
        if (h.size() == 6 || h.size() == 8) {
            out = Color::rgb(nib(0) * 16 + nib(1), nib(2) * 16 + nib(3), nib(4) * 16 + nib(5),
                             h.size() == 8 ? nib(6) * 16 + nib(7) : 255);
            return true;
        }
        return false;
    }
    if (first.type == TokenType::Ident && n == 1) {
        if (equalsIgnoringCase(first.text, "transparent")) {
            out = Color();
            return true;
        }
        if (equalsIgnoringCase(first.text, "currentcolor")) {
            if (currentColor)
                *currentColor = true;
            out = Color::rgb(0, 0, 0);
            return true;
        }
        return lookupName(first.text, out, dark);
    }
    if (first.type != TokenType::Function)
        return false;
    std::string fn = asciiLower(first.text);
    // The arguments, without the closing parenthesis.
    std::size_t argEnd = n;
    if (t[n - 1].type == TokenType::RightParen)
        --argEnd;
    if (fn == "light-dark") {
        std::size_t a = 1, b = valueEnd(t, 1, argEnd);
        std::size_t comma = b;
        while (comma < argEnd && t[comma].type != TokenType::Comma)
            ++comma;
        if (comma >= argEnd)
            return false;
        return dark ? parseColor(t + comma + 1, argEnd - comma - 1, out, currentColor, dark)
                    : parseColor(t + a, comma - a, out, currentColor, dark);
    }
    if (fn == "color-mix") {
        // color-mix(in srgb, A p%, B): the two colors mixed in sRGB.
        std::vector<std::pair<std::size_t, std::size_t>> parts;
        std::size_t start = 1;
        int depth = 0;
        for (std::size_t k = 1; k <= argEnd; ++k) {
            if (k == argEnd || (t[k].type == TokenType::Comma && depth == 0)) {
                parts.emplace_back(start, k);
                start = k + 1;
                continue;
            }
            if (t[k].type == TokenType::Function || t[k].type == TokenType::LeftParen)
                ++depth;
            else if (t[k].type == TokenType::RightParen)
                --depth;
        }
        if (parts.size() != 3)
            return false;
        Color c[2];
        double p[2] = {-1, -1};
        for (int k = 0; k < 2; ++k) {
            std::size_t b = parts[k + 1].first, e = parts[k + 1].second;
            while (b < e && t[b].type == TokenType::Whitespace)
                ++b;
            while (e > b && t[e - 1].type == TokenType::Whitespace)
                --e;
            // The percentage, a token or a calc(), is before the color or after it.
            auto percentage = [&](std::size_t from, std::size_t to) {
                Length l;
                if (to <= from || !parseLength(t + from, to - from, LengthContext(), l) || l.kind != Length::Percent)
                    return false;
                p[k] = std::max(0.0, double(l.percent) / 100);
                return true;
            };
            if (e > b && t[b].type == TokenType::Percentage && percentage(b, b + 1)) {
                ++b;
            } else if (e > b && t[e - 1].type == TokenType::Percentage && percentage(e - 1, e)) {
                --e;
            } else if (e > b && t[b].type == TokenType::Function && asciiLower(t[b].text) == "calc") {
                std::size_t close = b + 1;
                for (int level = 1; close < e && level > 0; ++close)
                    level += t[close].type == TokenType::Function || t[close].type == TokenType::LeftParen ? 1 : t[close].type == TokenType::RightParen ? -1 : 0;
                if (!percentage(b, close))
                    return false;
                b = close;
            } else if (e > b && t[e - 1].type == TokenType::RightParen) {
                // (A calc() at the end: the function that the last parenthesis closes.)
                std::size_t open = e - 1;
                for (int level = 1; open > b && level > 0;) {
                    --open;
                    level += t[open].type == TokenType::RightParen ? 1 : t[open].type == TokenType::Function || t[open].type == TokenType::LeftParen ? -1 : 0;
                }
                if (open > b && t[open].type == TokenType::Function && asciiLower(t[open].text) == "calc") {
                    if (!percentage(open, e))
                        return false;
                    e = open;
                }
            }
            if (!parseColor(t + b, e - b, c[k], nullptr, dark))
                return false;
        }
        if (p[0] < 0 && p[1] < 0)
            p[0] = p[1] = 0.5;
        else if (p[0] < 0)
            p[0] = std::max(0.0, 1 - p[1]);
        else if (p[1] < 0)
            p[1] = std::max(0.0, 1 - p[0]);
        const double sum = p[0] + p[1];
        if (sum <= 0)
            return false;
        // The colors mix with their alpha multiplied in; percentages that sum to less than 100% lower the alpha.
        const double w0 = p[0] / sum, w1 = p[1] / sum;
        const double a = c[0].a * w0 + c[1].a * w1;
        auto mix = [&](std::uint8_t x, std::uint8_t y) { return a > 0 ? clampByte((x * c[0].a * w0 + y * c[1].a * w1) / a) : std::uint8_t(0); };
        out = Color::rgb(mix(c[0].r, c[1].r), mix(c[0].g, c[1].g), mix(c[0].b, c[1].b), clampByte(a * std::min(1.0, sum)));
        return true;
    }
    // color(<space> c1 c2 c3 [/ alpha]): the space comes first.
    std::string space;
    std::size_t argBegin = 1;
    if (fn == "color") {
        while (argBegin < argEnd && t[argBegin].type == TokenType::Whitespace)
            ++argBegin;
        if (argBegin >= argEnd || t[argBegin].type != TokenType::Ident)
            return false;
        space = asciiLower(t[argBegin].text);
        ++argBegin;
    }
    std::vector<Arg> args;
    int slashAt;
    if (!readArgs(t + argBegin, argEnd - argBegin, args, slashAt))
        return false;
    double alpha = 1;
    if (args.size() == 4) {
        alpha = args[3].none ? 0 : args[3].percent ? args[3].value / 100 : args[3].value;
        args.pop_back();
    }
    if (args.size() != 3)
        return false;
    auto v = [&](int i) { return args[i].none ? 0.0 : args[i].value; };
    if (fn == "rgb" || fn == "rgba") {
        auto channel = [&](int i) { return clampByte(args[i].percent ? v(i) * 2.55 : v(i)); };
        out = Color::rgb(channel(0), channel(1), channel(2), clampByte(alpha * 255));
        return true;
    }
    if (fn == "hsl" || fn == "hsla" || fn == "hwb") {
        double h = std::fmod(v(0), 360);
        if (h < 0)
            h += 360;
        h /= 360;
        if (fn == "hwb") {
            double w = std::clamp(v(1) / 100, 0.0, 1.0), bl = std::clamp(v(2) / 100, 0.0, 1.0);
            if (w + bl >= 1) {
                std::uint8_t g = clampByte(w / (w + bl) * 255);
                out = Color::rgb(g, g, g, clampByte(alpha * 255));
                return true;
            }
            double r = hueToRgb(0, 1, h + 1.0 / 3), gg = hueToRgb(0, 1, h), b = hueToRgb(0, 1, h - 1.0 / 3);
            auto f = [&](double c) { return clampByte((c * (1 - w - bl) + w) * 255); };
            out = Color::rgb(f(r), f(gg), f(b), clampByte(alpha * 255));
            return true;
        }
        double s = std::clamp(v(1) / 100, 0.0, 1.0), l = std::clamp(v(2) / 100, 0.0, 1.0);
        double m2 = l <= 0.5 ? l * (s + 1) : l + s - l * s, m1 = l * 2 - m2;
        out = Color::rgb(clampByte(hueToRgb(m1, m2, h + 1.0 / 3) * 255), clampByte(hueToRgb(m1, m2, h) * 255),
                         clampByte(hueToRgb(m1, m2, h - 1.0 / 3) * 255), clampByte(alpha * 255));
        return true;
    }
    // The rest go through linear sRGB (CSS Color 4, section 18: the conversions; out of gamut is clipped).
    auto gamma = [](double x) {
        x = std::clamp(x, 0.0, 1.0);
        return x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055;
    };
    auto linear = [](double x) {
        const double a = std::abs(x);
        return std::copysign(a <= 0.04045 ? a / 12.92 : std::pow((a + 0.055) / 1.055, 2.4), x);
    };
    auto fromLinear = [&](double r, double g, double b) {
        out = Color::rgb(clampByte(gamma(r) * 255), clampByte(gamma(g) * 255), clampByte(gamma(b) * 255),
                         clampByte(alpha * 255));
        return true;
    };
    auto fromXyz65 = [&](double x, double y, double z) {
        return fromLinear(3.2409699419045226 * x - 1.537383177570094 * y - 0.4986107602930034 * z,
                          -0.9692436362808796 * x + 1.8759675015077202 * y + 0.04155505740717559 * z,
                          0.05563007969699366 * x - 0.20397695888897652 * y + 1.0569715142428786 * z);
    };
    auto fromXyz50 = [&](double x, double y, double z) {
        // Bradford adaptation from D50 to D65.
        return fromXyz65(0.955473421488075 * x - 0.02309845494876471 * y + 0.06325924320057072 * z,
                         -0.0283697093338637 * x + 1.0099953980813041 * y + 0.021041441191917323 * z,
                         0.012314014864481998 * x - 0.020507649298898964 * y + 1.330365926242124 * z);
    };
    const double toRad = 3.14159265358979 / 180;
    if (fn == "oklch" || fn == "oklab") {
        const double L = args[0].percent ? v(0) / 100 : v(0);
        double A, B;
        if (fn == "oklch") {
            const double c = args[1].percent ? v(1) / 100 * 0.4 : v(1);
            A = c * std::cos(v(2) * toRad);
            B = c * std::sin(v(2) * toRad);
        } else {
            A = args[1].percent ? v(1) / 100 * 0.4 : v(1);
            B = args[2].percent ? v(2) / 100 * 0.4 : v(2);
        }
        double l_ = L + 0.3963377774 * A + 0.2158037573 * B, m_ = L - 0.1055613458 * A - 0.0638541728 * B,
               s_ = L - 0.0894841775 * A - 1.2914855480 * B;
        double l3 = l_ * l_ * l_, m3 = m_ * m_ * m_, s3 = s_ * s_ * s_;
        return fromLinear(4.0767416621 * l3 - 3.3077115913 * m3 + 0.2309699292 * s3,
                          -1.2684380046 * l3 + 2.6097574011 * m3 - 0.3413193965 * s3,
                          -0.0041960863 * l3 - 0.7034186147 * m3 + 1.7076147010 * s3);
    }
    if (fn == "lab" || fn == "lch") {
        // CIE Lab in D50: L 0..100 (100%), a and b 125 at 100%, chroma 150 at 100%.
        const double L = v(0);
        double A, B;
        if (fn == "lch") {
            const double c = args[1].percent ? v(1) * 1.5 : v(1);
            A = c * std::cos(v(2) * toRad);
            B = c * std::sin(v(2) * toRad);
        } else {
            A = args[1].percent ? v(1) * 1.25 : v(1);
            B = args[2].percent ? v(2) * 1.25 : v(2);
        }
        const double kappa = 24389.0 / 27, eps = 216.0 / 24389;
        const double fy = (L + 16) / 116, fx = fy + A / 500, fz = fy - B / 200;
        const double xr = fx * fx * fx > eps ? fx * fx * fx : (116 * fx - 16) / kappa;
        const double yr = L > kappa * eps ? fy * fy * fy : L / kappa;
        const double zr = fz * fz * fz > eps ? fz * fz * fz : (116 * fz - 16) / kappa;
        return fromXyz50(xr * 0.3457 / 0.3585, yr, zr * (1 - 0.3457 - 0.3585) / 0.3585);
    }
    if (fn == "color") {
        auto c = [&](int i) { return args[i].percent ? v(i) / 100 : v(i); };
        if (space == "srgb")
            return fromLinear(linear(c(0)), linear(c(1)), linear(c(2)));
        if (space == "srgb-linear")
            return fromLinear(c(0), c(1), c(2));
        if (space == "display-p3") {
            const double r = linear(c(0)), g = linear(c(1)), b = linear(c(2));
            return fromXyz65(0.4865709486482162 * r + 0.26566769316909306 * g + 0.1982172852343625 * b,
                             0.2289745640697488 * r + 0.6917385218365064 * g + 0.079286914093745 * b,
                             0.04511338185890264 * g + 1.043944368900976 * b);
        }
        if (space == "xyz" || space == "xyz-d65")
            return fromXyz65(c(0), c(1), c(2));
        if (space == "xyz-d50")
            return fromXyz50(c(0), c(1), c(2));
        return false;
    }
    return false;
}

bool isColorValue(const Token* t, std::size_t n)
{
    Color c;
    return parseColor(t, n, c);
}

std::string serializeColor(Color c)
{
    char buf[64];
    if (c.a == 255)
        std::snprintf(buf, sizeof buf, "rgb(%d, %d, %d)", c.r, c.g, c.b);
    else {
        // Two decimals when they give the same alpha back (128 is 0.5), else three (CSSOM).
        double alpha = std::round(c.a / 255.0 * 100) / 100;
        if (std::lround(alpha * 255) != c.a)
            alpha = std::round(c.a / 255.0 * 1000) / 1000;
        std::snprintf(buf, sizeof buf, "rgba(%d, %d, %d, %s)", c.r, c.g, c.b, formatNumber(alpha).c_str());
    }
    return buf;
}

float unitToPx(Unit unit, float v, const LengthContext& c)
{
    switch (unit) {
    case Unit::Px: return v;
    case Unit::Em: return v * c.fontSize;
    case Unit::Rem: return v * c.rootFontSize;
    case Unit::Ex: return v * (c.fontUnit ? c.fontUnit(c.fontUnitData, true) : c.fontSize * 0.5f);
    case Unit::Ch: return v * (c.fontUnit ? c.fontUnit(c.fontUnitData, false) : c.fontSize * 0.5f);
    case Unit::Lh: return v * c.lineHeight;
    case Unit::Vw:
    case Unit::Vh:
    case Unit::Vmin:
    case Unit::Vmax:
        if (c.usedViewport)
            *c.usedViewport = true;
        return v / 100 *
               (unit == Unit::Vw     ? c.viewportWidth
                : unit == Unit::Vh   ? c.viewportHeight
                : unit == Unit::Vmin ? std::min(c.viewportWidth, c.viewportHeight)
                                     : std::max(c.viewportWidth, c.viewportHeight));
    case Unit::Cqw:
    case Unit::Cqh:
    case Unit::Cqmin:
    case Unit::Cqmax: {
        const float w = c.containerWidth < 0 ? c.viewportWidth : c.containerWidth;
        const float h = c.containerHeight < 0 ? c.viewportHeight : c.containerHeight;
        if (c.usedViewport && (c.containerWidth < 0 || c.containerHeight < 0))
            *c.usedViewport = true;
        return v / 100 * (unit == Unit::Cqw ? w : unit == Unit::Cqh ? h : unit == Unit::Cqmin ? std::min(w, h) : std::max(w, h));
    }
    case Unit::Pt: return v * 4 / 3;
    case Unit::Pc: return v * 16;
    case Unit::In: return v * 96;
    case Unit::Cm: return v * 96 / 2.54f;
    case Unit::Mm: return v * 96 / 25.4f;
    case Unit::Q: return v * 96 / 101.6f;
    default: return v;
    }
}

float Length::resolve(float basis, float fallback) const
{
    switch (kind) {
    case Fixed:
        return px;
    case Percent:
        return percent * basis / 100;
    case Calc:
        return px + percent * basis / 100;
    case Expression: {
        if (!expr)
            return fallback;
        float values[4];
        for (int k = 0; k < expr->count; ++k)
            values[k] = expr->px[k] + expr->percent[k] * basis / 100;
        if (expr->op == LengthExpression::Min)
            return *std::min_element(values, values + expr->count);
        if (expr->op == LengthExpression::Max)
            return *std::max_element(values, values + expr->count);
        return std::max(values[0], std::min(values[1], values[2]));
    }
    default:
        return fallback;
    }
}

namespace {

// calc(): a value is px + percent, or a plain number.
struct CalcValue
{
    double px = 0;
    double percent = 0;
    double number = 0;
    bool isNumber = true;
    bool mixedMinMax = false;  ///< a min/max with mixed terms: kept as an expression
    LengthExpression expr{};
};

class Calc
{
public:
    Calc(const Token* t, std::size_t n, const LengthContext& c) : t_(t), n_(n), c_(c) {}

    bool expression(CalcValue& out)
    {
        if (!term(out))
            return false;
        while (true) {
            skip();
            if (k_ >= n_ || t_[k_].type != TokenType::Delim || (t_[k_].delim != '+' && t_[k_].delim != '-')) {
                // "100% -20px": a signed number right after a value is taken as a sum.
                if (k_ < n_ && (t_[k_].type == TokenType::Dimension || t_[k_].type == TokenType::Number ||
                                t_[k_].type == TokenType::Percentage) && t_[k_].number < 0) {
                    CalcValue r;
                    if (!term(r) || !add(out, r, 1))
                        return false;
                    continue;
                }
                return true;
            }
            const double sign = t_[k_].delim == '-' ? -1 : 1;
            ++k_;
            CalcValue r;
            if (!term(r) || !add(out, r, sign))
                return false;
        }
    }

    bool done()
    {
        skip();
        return k_ >= n_;
    }

private:
    static bool add(CalcValue& a, const CalcValue& b, double sign)
    {
        if (a.mixedMinMax || b.mixedMinMax)
            return false;
        if (a.isNumber != b.isNumber) {
            // 0 mixes with lengths.
            if (a.isNumber && a.number == 0) {
                a = b;
                if (sign < 0) {
                    a.px = -a.px;
                    a.percent = -a.percent;
                }
                return true;
            }
            if (b.isNumber && b.number == 0)
                return true;
            return false;
        }
        a.px += sign * b.px;
        a.percent += sign * b.percent;
        a.number += sign * b.number;
        return true;
    }

    void skip()
    {
        while (k_ < n_ && t_[k_].type == TokenType::Whitespace)
            ++k_;
    }

    bool term(CalcValue& out)
    {
        if (!factor(out))
            return false;
        while (true) {
            skip();
            if (k_ >= n_ || t_[k_].type != TokenType::Delim || (t_[k_].delim != '*' && t_[k_].delim != '/'))
                return true;
            const bool divide = t_[k_].delim == '/';
            ++k_;
            CalcValue r;
            if (!factor(r) || out.mixedMinMax || r.mixedMinMax)
                return false;
            if (divide) {
                if (!r.isNumber || r.number == 0)
                    return false;
                out.px /= r.number;
                out.percent /= r.number;
                out.number /= r.number;
            } else if (r.isNumber) {
                out.px *= r.number;
                out.percent *= r.number;
                out.number *= r.number;
            } else if (out.isNumber) {
                const double f = out.number;
                out = r;
                out.px *= f;
                out.percent *= f;
            } else {
                return false;
            }
        }
    }

    bool factor(CalcValue& out)
    {
        skip();
        if (k_ >= n_)
            return false;
        const Token& t = t_[k_];
        switch (t.type) {
        case TokenType::Number:
            out = CalcValue();
            out.number = t.number;
            ++k_;
            return true;
        case TokenType::Percentage:
            out = CalcValue();
            out.isNumber = false;
            out.percent = t.number;
            ++k_;
            return true;
        case TokenType::Dimension:
            if (t.unit == Unit::Unknown || t.unit >= Unit::Deg)
                return false;
            out = CalcValue();
            out.isNumber = false;
            out.px = unitToPx(t.unit, float(t.number), c_);
            ++k_;
            return true;
        case TokenType::LeftParen: {
            ++k_;
            if (!expression(out))
                return false;
            skip();
            if (k_ >= n_ || t_[k_].type != TokenType::RightParen)
                return false;
            ++k_;
            return true;
        }
        case TokenType::Ident:
            if (equalsIgnoringCase(t.text, "pi")) {
                out = CalcValue();
                out.number = 3.14159265358979;
                ++k_;
                return true;
            }
            if (equalsIgnoringCase(t.text, "e")) {
                out = CalcValue();
                out.number = 2.71828182845905;
                ++k_;
                return true;
            }
            return false;
        case TokenType::Function:
            return function(out);
        default:
            return false;
        }
    }

    bool function(CalcValue& out)
    {
        std::string fn = asciiLower(t_[k_].text);
        ++k_;
        std::vector<CalcValue> args;
        while (true) {
            CalcValue v;
            if (!expression(v))
                return false;
            args.push_back(v);
            skip();
            if (k_ < n_ && t_[k_].type == TokenType::Comma) {
                ++k_;
                continue;
            }
            if (k_ < n_ && t_[k_].type == TokenType::RightParen) {
                ++k_;
                break;
            }
            return false;
        }
        if (fn == "calc" || fn == "-webkit-calc") {
            if (args.size() != 1)
                return false;
            out = args[0];
            return true;
        }
        if (fn == "min" || fn == "max" || fn == "clamp") {
            if (args.empty() || args.size() > 4 || (fn == "clamp" && args.size() != 3))
                return false;
            bool anyPercent = false, number = args[0].isNumber;
            for (const CalcValue& a : args) {
                if (a.mixedMinMax || a.isNumber != number)
                    return false;
                if (a.percent != 0)
                    anyPercent = true;
            }
            if (!anyPercent) {
                auto val = [&](const CalcValue& a) { return number ? a.number : a.px; };
                double r = val(args[0]);
                if (fn == "min")
                    for (const CalcValue& a : args)
                        r = std::min(r, val(a));
                else if (fn == "max")
                    for (const CalcValue& a : args)
                        r = std::max(r, val(a));
                else
                    r = std::max(val(args[0]), std::min(val(args[1]), val(args[2])));
                out = CalcValue();
                out.isNumber = number;
                (number ? out.number : out.px) = r;
                return true;
            }
            out = CalcValue();
            out.isNumber = false;
            out.mixedMinMax = true;
            out.expr.op = fn == "min" ? LengthExpression::Min : fn == "max" ? LengthExpression::Max : LengthExpression::Clamp;
            out.expr.count = std::uint8_t(args.size());
            for (std::size_t k = 0; k < args.size(); ++k) {
                out.expr.px[k] = float(args[k].px);
                out.expr.percent[k] = float(args[k].percent);
            }
            return true;
        }
        if (args.size() == 1 && args[0].isNumber) {
            double x = args[0].number;
            out = CalcValue();
            if (fn == "abs")
                out.number = std::fabs(x);
            else if (fn == "sqrt")
                out.number = std::sqrt(x);
            else if (fn == "sin")
                out.number = std::sin(x);
            else if (fn == "cos")
                out.number = std::cos(x);
            else if (fn == "sign")
                out.number = x > 0 ? 1 : x < 0 ? -1 : 0;
            else
                return false;
            return true;
        }
        if (fn == "abs" && args.size() == 1) {
            out = args[0];
            out.px = std::fabs(out.px);
            out.percent = std::fabs(out.percent);
            return true;
        }
        return false;
    }

    const Token* t_;
    std::size_t n_;
    std::size_t k_ = 0;
    const LengthContext& c_;
};

}  // namespace

bool parseLength(const Token* t, std::size_t n, const LengthContext& c, Length& out, bool allowUnitless,
                 ExpressionAllocator alloc, void* allocContext)
{
    while (n && t->type == TokenType::Whitespace) {
        ++t;
        --n;
    }
    while (n && t[n - 1].type == TokenType::Whitespace)
        --n;
    if (!n)
        return false;
    const Token& first = t[0];
    if (n == 1) {
        if (first.type == TokenType::Dimension) {
            if (first.unit == Unit::Unknown || first.unit >= Unit::Deg)
                return false;
            out = Length::fixed(unitToPx(first.unit, float(first.number), c));
            return true;
        }
        if (first.type == TokenType::Percentage) {
            out = Length::pct(float(first.number));
            return true;
        }
        if (first.type == TokenType::Number && (first.number == 0 || allowUnitless)) {
            out = Length::fixed(float(first.number));
            return true;
        }
        return false;
    }
    if (first.type != TokenType::Function)
        return false;
    Calc calc(t, n, c);
    CalcValue v;
    if (!calc.expression(v) || !calc.done())
        return false;
    if (v.mixedMinMax) {
        if (!alloc)
            return false;
        LengthExpression* e = alloc(allocContext);
        *e = v.expr;
        out = Length{Length::Expression, 0, 0, e};
        return true;
    }
    if (v.isNumber) {
        if (v.number != 0 && !allowUnitless)
            return false;
        out = Length::fixed(float(v.number));
        return true;
    }
    if (v.percent == 0)
        out = Length::fixed(float(v.px));
    else if (v.px == 0)
        out = Length::pct(float(v.percent));
    else
        out = Length{Length::Calc, float(v.px), float(v.percent), nullptr};
    return true;
}

bool parseNumber(const Token* t, std::size_t n, double& out)
{
    while (n && t->type == TokenType::Whitespace) {
        ++t;
        --n;
    }
    while (n && t[n - 1].type == TokenType::Whitespace)
        --n;
    if (n == 1 && t->type == TokenType::Number) {
        out = t->number;
        return true;
    }
    if (n < 2 || t->type != TokenType::Function)
        return false;
    LengthContext c;
    Calc calc(t, n, c);
    CalcValue v;
    if (!calc.expression(v) || !calc.done() || !v.isNumber)
        return false;
    out = v.number;
    return true;
}

bool parseAngle(const Token* t, std::size_t n, double& degrees)
{
    while (n && t->type == TokenType::Whitespace) {
        ++t;
        --n;
    }
    if (!n)
        return false;
    if (t->type == TokenType::Number && t->number == 0) {
        degrees = 0;
        return true;
    }
    if (t->type != TokenType::Dimension)
        return false;
    switch (t->unit) {
    case Unit::Deg: degrees = t->number; return true;
    case Unit::Rad: degrees = t->number * 180 / 3.14159265358979; return true;
    case Unit::Grad: degrees = t->number * 0.9; return true;
    case Unit::Turn: degrees = t->number * 360; return true;
    default: return false;
    }
}

}  // namespace webkit::css
