// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "webgl/shader.hpp"

#include <algorithm>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>

namespace webkit::webgl {

namespace {

struct Failure
{
    std::string message;
};

[[noreturn]] void fail(int line, const std::string& token, const std::string& what)
{
    throw Failure{"ERROR: 0:" + std::to_string(line) + ": '" + token + "' : " + what + "\n"};
}

// ------------------------------------------------------------------------------------ tokens and preprocessor ---

struct Token
{
    enum Kind : std::uint8_t { End, Name, Int, UInt, Float, Op } kind = End;
    std::string text;
    int line = 0;
};

bool nameStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool digit(char c) { return c >= '0' && c <= '9'; }

/// The tokens of one line. A line that is not active (between #if and #endif) can have any character.
std::vector<Token> tokensOf(const std::string& s, int line, bool active = true)
{
    std::vector<Token> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
            ++i;
            continue;
        }
        Token t;
        t.line = line;
        const std::size_t start = i;
        if (nameStart(c)) {
            while (i < s.size() && (nameStart(s[i]) || digit(s[i])))
                ++i;
            t.kind = Token::Name;
        } else if (digit(c) || (c == '.' && i + 1 < s.size() && digit(s[i + 1]))) {
            t.kind = Token::Int;
            if (c == '0' && i + 1 < s.size() && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
                i += 2;
                while (i < s.size() && std::isxdigit(static_cast<unsigned char>(s[i])))
                    ++i;
            } else {
                while (i < s.size() && digit(s[i]))
                    ++i;
                if (i < s.size() && s[i] == '.') {
                    t.kind = Token::Float;
                    ++i;
                    while (i < s.size() && digit(s[i]))
                        ++i;
                }
                if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                    std::size_t k = i + 1;
                    if (k < s.size() && (s[k] == '+' || s[k] == '-'))
                        ++k;
                    if (k < s.size() && digit(s[k])) {
                        t.kind = Token::Float;
                        i = k;
                        while (i < s.size() && digit(s[i]))
                            ++i;
                    }
                }
            }
            t.text = s.substr(start, i - start);
            if (i < s.size() && (s[i] == 'u' || s[i] == 'U') && t.kind == Token::Int) {
                t.kind = Token::UInt;
                ++i;
            } else if (i < s.size() && (s[i] == 'f' || s[i] == 'F') && t.kind == Token::Float) {
                ++i;
            }
            out.push_back(std::move(t));
            continue;
        } else {
            static const char* const kOps[] = {"<<=", ">>=", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||", "^^",
                                               "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "##"};
            t.kind = Token::Op;
            for (const char* op : kOps)
                if (s.compare(i, std::strlen(op), op) == 0) {
                    i += std::strlen(op);
                    break;
                }
            if (i == start) {
                if (active && !std::strchr("+-*/%<>=!&|^~?:;,.()[]{}#", c))
                    fail(line, std::string(1, c), "invalid character");
                ++i;
            }
        }
        t.text = s.substr(start, i - start);
        out.push_back(std::move(t));
    }
    return out;
}

class Preprocessor
{
public:
    Preprocessor(const ShaderOptions& options, int& version) : options_(options), version_(version) {}

    std::vector<Token> run(const std::string& source)
    {
        const std::string text = withoutComments(source);
        std::vector<Token> out, pending;
        int line = 1;
        bool first = true;
        std::size_t at = 0;
        while (at <= text.size()) {
            std::size_t end = text.find('\n', at);
            if (end == std::string::npos)
                end = text.size();
            std::string one = text.substr(at, end - at);
            at = end + 1;
            const int number = line++;
            while (!one.empty() && (one.back() == '\\' || (one.size() > 1 && one.back() == '\r' && one[one.size() - 2] == '\\')) && at <= text.size()) {
                one.resize(one.rfind('\\'));
                end = std::min(text.find('\n', at), text.size());
                one += text.substr(at, end - at);
                at = end + 1;
                ++line;
            }
            const std::size_t begin = one.find_first_not_of(" \t\r\v\f");
            if (begin == std::string::npos)
                continue;
            if (one[begin] == '#') {
                flush(pending, out);
                directive(tokensOf(one.substr(begin + 1), number, active()), number, first);
                first = false;
                continue;
            }
            first = false;
            // (A source without a directive on its first line still has the macros of the language.)
            if (!setUp_)
                predefine();
            if (!active())
                continue;
            for (Token& t : tokensOf(one, number))
                pending.push_back(std::move(t));
        }
        flush(pending, out);
        if (!conditions_.empty())
            fail(line, "#if", "no #endif");
        out.push_back(Token{Token::End, "end of the source", line});
        return out;
    }

private:
    struct Macro
    {
        bool function = false;
        std::vector<std::string> parameters;
        std::vector<Token> body;
    };
    struct Condition
    {
        bool outer, active, done, hasElse = false;
    };

    static std::string withoutComments(const std::string& s)
    {
        std::string out;
        out.reserve(s.size());
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') {
                // (A backslash before the end of the line: the comment goes on.)
                std::string more;
                while (i < s.size() && s[i] != '\n') {
                    if (s[i] == '\\' && (s.compare(i + 1, 1, "\n") == 0 || s.compare(i + 1, 2, "\r\n") == 0)) {
                        i += s[i + 1] == '\r' ? 2 : 1;
                        more += '\n';
                    }
                    ++i;
                }
                out += more + '\n';
                if (i >= s.size())
                    break;
            } else if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
                out += ' ';
                i += 2;
                while (i + 1 < s.size() && !(s[i] == '*' && s[i + 1] == '/')) {
                    if (s[i] == '\n')
                        out += '\n';
                    ++i;
                }
                if (i + 1 >= s.size())
                    fail(int(std::count(out.begin(), out.end(), '\n')) + 1, "/*", "the comment has no end");
                ++i;
            } else {
                out += s[i];
            }
        }
        return out;
    }

    bool active() const { return conditions_.empty() || conditions_.back().active; }

    void flush(std::vector<Token>& pending, std::vector<Token>& out)
    {
        std::set<std::string> hidden;
        expand(pending, hidden, out);
        pending.clear();
        if (out.size() > 2000000)
            fail(0, "#define", "the shader is too long");
    }

    void expand(const std::vector<Token>& in, std::set<std::string>& hidden, std::vector<Token>& out)
    {
        for (std::size_t i = 0; i < in.size(); ++i) {
            const Token& t = in[i];
            if (t.kind != Token::Name || hidden.count(t.text)) {
                out.push_back(t);
                continue;
            }
            if (t.text == "__LINE__" || t.text == "__FILE__" || t.text == "__VERSION__") {
                out.push_back(Token{Token::Int, std::to_string(t.text == "__LINE__" ? t.line : t.text == "__FILE__" ? 0 : version_), t.line});
                continue;
            }
            const auto it = macros_.find(t.text);
            if (it == macros_.end()) {
                out.push_back(t);
                continue;
            }
            const Macro& m = it->second;
            std::vector<Token> body;
            if (m.function) {
                if (i + 1 >= in.size() || in[i + 1].text != "(") {
                    out.push_back(t);
                    continue;
                }
                std::vector<std::vector<Token>> arguments(1);
                int depth = 1;
                std::size_t k = i + 2;
                for (; k < in.size(); ++k) {
                    if (in[k].text == "(")
                        ++depth;
                    else if (in[k].text == ")" && --depth == 0)
                        break;
                    if (in[k].text == "," && depth == 1)
                        arguments.emplace_back();
                    else
                        arguments.back().push_back(in[k]);
                }
                if (k >= in.size())
                    fail(t.line, t.text, "no ) after the arguments of the macro");
                if (m.parameters.empty() && arguments.size() == 1 && arguments[0].empty())
                    arguments.clear();
                if (arguments.size() != m.parameters.size())
                    fail(t.line, t.text, "wrong number of arguments of the macro");
                std::vector<std::vector<Token>> expanded(arguments.size());
                for (std::size_t a = 0; a < arguments.size(); ++a)
                    expand(arguments[a], hidden, expanded[a]);
                for (const Token& b : m.body) {
                    const auto p = b.kind == Token::Name ? std::find(m.parameters.begin(), m.parameters.end(), b.text) : m.parameters.end();
                    if (p == m.parameters.end())
                        body.push_back(b);
                    else
                        body.insert(body.end(), expanded[std::size_t(p - m.parameters.begin())].begin(), expanded[std::size_t(p - m.parameters.begin())].end());
                }
                i = k;
            } else {
                body = m.body;
            }
            for (Token& b : body)
                b.line = t.line;
            if (out.size() + body.size() > 2000000 || hidden.size() > 200)
                fail(t.line, t.text, "the shader is too long");
            const std::string name = t.text;
            hidden.insert(name);
            expand(body, hidden, out);
            hidden.erase(name);
        }
    }

    // The value of an #if: C integer expressions with `defined`.
    long long condition(std::vector<Token> tokens, int line)
    {
        std::vector<Token> plain;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].text != "defined") {
                plain.push_back(tokens[i]);
                continue;
            }
            const bool parens = i + 1 < tokens.size() && tokens[i + 1].text == "(";
            const std::size_t name = i + (parens ? 2 : 1);
            if (name >= tokens.size() || tokens[name].kind != Token::Name || (parens && (name + 1 >= tokens.size() || tokens[name + 1].text != ")")))
                fail(line, "defined", "syntax error");
            plain.push_back(Token{Token::Int, defined(tokens[name].text) ? "1" : "0", line});
            i = name + (parens ? 1 : 0);
        }
        std::vector<Token> in;
        std::set<std::string> hidden;
        expand(plain, hidden, in);
        std::size_t at = 0;
        const auto peek = [&]() -> std::string { return at < in.size() ? in[at].text : std::string(); };
        std::function<long long(int)> binary;
        std::function<long long()> unary = [&]() -> long long {
            const std::string t = peek();
            ++at;
            if (t == "!") return !unary();
            if (t == "-") return -unary();
            if (t == "+") return unary();
            if (t == "~") return ~unary();
            if (t == "(") {
                const long long v = binary(0);
                if (peek() != ")")
                    fail(line, "#if", "syntax error");
                ++at;
                return v;
            }
            if (at > in.size() || in[at - 1].kind != Token::Int)
                fail(line, t.empty() ? "#if" : t, "syntax error in the condition");
            return std::strtoll(t.c_str(), nullptr, 0);
        };
        static const std::vector<std::vector<std::string>> kLevels = {{"||"}, {"&&"}, {"|"}, {"^"}, {"&"}, {"==", "!="}, {"<", ">", "<=", ">="},
                                                                     {"<<", ">>"}, {"+", "-"}, {"*", "/", "%"}};
        binary = [&](int level) -> long long {
            if (std::size_t(level) == kLevels.size())
                return unary();
            long long a = binary(level + 1);
            while (at < in.size() && std::count(kLevels[std::size_t(level)].begin(), kLevels[std::size_t(level)].end(), in[at].text)) {
                const std::string op = in[at++].text;
                const long long b = binary(level + 1);
                if ((op == "/" || op == "%") && b == 0)
                    fail(line, op, "division by zero");
                a = op == "||" ? (a || b) : op == "&&" ? (a && b) : op == "|" ? (a | b) : op == "^" ? (a ^ b) : op == "&" ? (a & b)
                    : op == "==" ? a == b : op == "!=" ? a != b : op == "<" ? a < b : op == ">" ? a > b : op == "<=" ? a <= b : op == ">=" ? a >= b
                    : op == "<<" ? (long long)((unsigned long long)a << (b & 63)) : op == ">>" ? a >> (b & 63)
                    : op == "+" ? a + b : op == "-" ? a - b : op == "*" ? a * b : op == "/" ? a / b : a % b;
            }
            return a;
        };
        const long long v = binary(0);
        if (at != in.size())
            fail(line, peek(), "syntax error in the condition");
        return v;
    }

    bool defined(const std::string& name) const
    {
        return macros_.count(name) || name == "__LINE__" || name == "__FILE__" || name == "__VERSION__";
    }

    void directive(const std::vector<Token>& t, int line, bool first)
    {
        if (!setUp_) {
            setUp_ = true;
            const bool version = !t.empty() && t[0].text == "version";
            if (version && first && t.size() == 3 && t[1].text == "300" && t[2].text == "es" && options_.webgl2)
                version_ = 300;
            else if (version && !(first && t.size() == 2 && t[1].text == "100"))
                fail(line, "version", first ? "the version is not supported" : "#version must be the first line");
            predefine();
            if (version)
                return;
        }
        if (t.empty())
            return;
        const std::string& name = t[0].text;
        if (name == "ifdef" || name == "ifndef" || name == "if") {
            const bool outer = active();
            bool yes = false;
            if (outer) {
                if (name == "if")
                    yes = condition(std::vector<Token>(t.begin() + 1, t.end()), line) != 0;
                else if (t.size() < 2 || t[1].kind != Token::Name)
                    fail(line, name, "no name");
                else
                    yes = defined(t[1].text) == (name == "ifdef");
            }
            conditions_.push_back(Condition{outer, outer && yes, yes});
            return;
        }
        if (name == "elif" || name == "else" || name == "endif") {
            if (conditions_.empty())
                fail(line, name, "no #if before it");
            Condition& c = conditions_.back();
            if (name == "endif") {
                conditions_.pop_back();
                return;
            }
            if (c.hasElse)
                fail(line, name, "after #else");
            if (name == "else") {
                c.hasElse = true;
                c.active = c.outer && !c.done;
            } else {
                c.active = c.outer && !c.done && condition(std::vector<Token>(t.begin() + 1, t.end()), line) != 0;
            }
            c.done = c.done || c.active;
            return;
        }
        if (!active())
            return;
        if (name == "define") {
            if (t.size() < 2 || t[1].kind != Token::Name)
                fail(line, name, "no name");
            const std::string& macro = t[1].text;
            if (macro.size() > (options_.webgl2 ? 1024u : 256u))
                fail(line, macro.substr(0, 20), "the name is too long");
            if (macro.compare(0, 3, "GL_") == 0 || macro == "defined" || macro == "__LINE__" || macro == "__FILE__" || macro == "__VERSION__")
                fail(line, macro, "the name is reserved");
            Macro m;
            std::size_t at = 2;
            // (A "(" next to the name begins parameters. The tokens have no spaces: one that is before a list of names
            // and a ")" with more tokens after it is a function too, which is what each real shader means.)
            if (at < t.size() && t[at].text == "(" && functionLike(t)) {
                m.function = true;
                for (++at; at < t.size() && t[at].text != ")"; ++at)
                    if (t[at].kind == Token::Name)
                        m.parameters.push_back(t[at].text);
                ++at;
            }
            m.body.assign(t.begin() + std::ptrdiff_t(std::min(at, t.size())), t.end());
            macros_[macro] = std::move(m);
        } else if (name == "undef") {
            if (t.size() > 1)
                macros_.erase(t[1].text);
        } else if (name == "error") {
            std::string message;
            for (std::size_t i = 1; i < t.size(); ++i)
                message += (i > 1 ? " " : "") + t[i].text;
            fail(line, "#error", message);
        } else if (name == "extension") {
            if (t.size() != 4 || t[2].text != ":")
                fail(line, name, "syntax error");
            const auto& on = options_.extensions;
            const bool known = std::find(on.begin(), on.end(), t[1].text) != on.end();
            if (t[3].text == "require" && !known)
                fail(line, t[1].text, "extension is not supported");
            if (t[3].text == "disable") {
                enabled_.erase(t[1].text);
                if (t[1].text == "all")
                    enabled_.clear();
            } else if (known) {
                enabled_.insert(t[1].text);
            }
        } else if (name == "version") {
            fail(line, name, "#version must be the first line");
        } else if (name != "pragma" && name != "line") {
            fail(line, name, "invalid directive");
        }
    }

    static bool functionLike(const std::vector<Token>& t)
    {
        std::size_t i = 3;
        bool wantName = true;
        for (; i < t.size() && t[i].text != ")"; ++i) {
            if (wantName ? t[i].kind != Token::Name : t[i].text != ",")
                return false;
            wantName = !wantName;
        }
        return i + 1 < t.size() && (i == 3 || !wantName) && t[i + 1].text != "." ;
    }

public:
    void predefine()
    {
        setUp_ = true;
        const auto one = [this](const std::string& name) { macros_[name] = Macro{false, {}, {Token{Token::Int, "1", 0}}}; };
        one("GL_ES");
        one("GL_FRAGMENT_PRECISION_HIGH");
        for (const std::string& e : options_.extensions)
            one(e);
    }
    /// The extensions that the shader asked for (#extension).
    const std::set<std::string>& enabled() const { return enabled_; }

private:
    const ShaderOptions& options_;
    int& version_;
    bool setUp_ = false;
    std::set<std::string> enabled_;
    std::map<std::string, Macro> macros_;
    std::vector<Condition> conditions_;
};

// ------------------------------------------------------------------------------------------------------ types ---

enum class Base : std::uint8_t { Void, Float, Int, UInt, Bool, Sampler, Struct };

struct Struct;

struct Type
{
    Base base = Base::Void;
    int cols = 1, rows = 1;  ///< a matrix has 2 columns or more; a vector is one column
    int array = 0;           ///< the elements; 0: no array; -1: no size yet
    unsigned sampler = 0;    ///< the enum of a sampler
    const Struct* st = nullptr;

    bool operator==(const Type& o) const
    {
        return base == o.base && cols == o.cols && rows == o.rows && array == o.array && sampler == o.sampler && st == o.st;
    }
    bool operator!=(const Type& o) const { return !(*this == o); }
    bool numeric() const { return !array && (base == Base::Float || base == Base::Int || base == Base::UInt); }
    bool integer() const { return !array && (base == Base::Int || base == Base::UInt); }
    bool plain() const { return !array && base != Base::Void && base != Base::Sampler && base != Base::Struct; }
    bool scalar() const { return plain() && cols == 1 && rows == 1; }
    bool vector() const { return plain() && cols == 1 && rows > 1; }
    bool matrix() const { return plain() && cols > 1; }
    int components() const { return cols * rows; }
};

struct Field
{
    std::string name;
    Type type;
    bool rowMajor = false;
};
struct Struct
{
    std::string name, hlsl;
    std::vector<Field> fields;
    int depth = 1;          ///< of the structs in it
    bool arrays = false;    ///< it has an array, also in a member
    bool samplers = false;  ///< the same
};

Type make(Base b, int rows = 1, int cols = 1)
{
    Type t;
    t.base = b;
    t.rows = rows;
    t.cols = cols;
    return t;
}

const Type kFloat = make(Base::Float), kInt = make(Base::Int), kUInt = make(Base::UInt), kBool = make(Base::Bool);

std::string hlslName(const Type& t)
{
    std::string s;
    switch (t.base) {
    case Base::Void: return "void";
    case Base::Struct: return t.st->hlsl;
    case Base::Float: s = "float"; break;
    case Base::Int: s = "int"; break;
    case Base::UInt: s = "uint"; break;
    case Base::Bool: s = "bool"; break;
    case Base::Sampler: return "sampler";
    }
    if (t.cols > 1)
        return s + std::to_string(t.cols) + "x" + std::to_string(t.rows);
    return t.rows > 1 ? s + std::to_string(t.rows) : s;
}
std::string suffix(const Type& t) { return t.array ? "[" + std::to_string(t.array) + "]" : std::string(); }

std::string glslName(const Type& t)
{
    std::string s;
    const bool one = t.rows == 1 && t.cols == 1;
    switch (t.base) {
    case Base::Void: s = "void"; break;
    case Base::Struct: s = t.st->name; break;
    case Base::Sampler: s = "sampler"; break;
    case Base::Float: s = one ? "float" : t.cols > 1 ? "mat" : "vec"; break;
    case Base::Int: s = one ? "int" : "ivec"; break;
    case Base::UInt: s = one ? "uint" : "uvec"; break;
    case Base::Bool: s = one ? "bool" : "bvec"; break;
    }
    if (t.cols > 1)
        s += std::to_string(t.cols) + (t.cols == t.rows ? "" : "x" + std::to_string(t.rows));
    else if (t.rows > 1)
        s += std::to_string(t.rows);
    return s + suffix(t);
}

unsigned glType(const Type& t)
{
    if (t.base == Base::Sampler)
        return t.sampler;
    if (t.cols > 1) {
        static const unsigned kMatrices[3][3] = {{0x8B5A, 0x8B65, 0x8B66}, {0x8B67, 0x8B5B, 0x8B68}, {0x8B69, 0x8B6A, 0x8B5C}};
        return kMatrices[t.cols - 2][t.rows - 2];
    }
    switch (t.base) {
    case Base::Float: return t.rows == 1 ? 0x1406 : 0x8B50 + unsigned(t.rows) - 2;
    case Base::Int: return t.rows == 1 ? 0x1404 : 0x8B53 + unsigned(t.rows) - 2;
    case Base::UInt: return t.rows == 1 ? 0x1405 : 0x8DC6 + unsigned(t.rows) - 2;
    default: return t.rows == 1 ? 0x8B56 : 0x8B57 + unsigned(t.rows) - 2;
    }
}

struct SamplerType
{
    const char* name;
    unsigned type;
    const char* texture;  ///< the type of HLSL
    int coordinates;      ///< with the layer
    Base result;
    bool shadow, es3;
};
const SamplerType kSamplers[] = {
    {"sampler2D", 0x8B5E, "Texture2D<float4>", 2, Base::Float, false, false},
    {"samplerCube", 0x8B60, "TextureCube<float4>", 3, Base::Float, false, false},
    {"sampler3D", 0x8B5F, "Texture3D<float4>", 3, Base::Float, false, true},
    {"sampler2DArray", 0x8DC1, "Texture2DArray<float4>", 3, Base::Float, false, true},
    {"sampler2DShadow", 0x8B62, "Texture2D<float>", 2, Base::Float, true, true},
    {"samplerCubeShadow", 0x8DC5, "TextureCube<float>", 3, Base::Float, true, true},
    {"sampler2DArrayShadow", 0x8DC4, "Texture2DArray<float>", 3, Base::Float, true, true},
    {"isampler2D", 0x8DCA, "Texture2D<int4>", 2, Base::Int, false, true},
    {"isampler3D", 0x8DCB, "Texture3D<int4>", 3, Base::Int, false, true},
    {"isamplerCube", 0x8DCC, "TextureCube<int4>", 3, Base::Int, false, true},
    {"isampler2DArray", 0x8DCF, "Texture2DArray<int4>", 3, Base::Int, false, true},
    {"usampler2D", 0x8DD2, "Texture2D<uint4>", 2, Base::UInt, false, true},
    {"usampler3D", 0x8DD3, "Texture3D<uint4>", 3, Base::UInt, false, true},
    {"usamplerCube", 0x8DD4, "TextureCube<uint4>", 3, Base::UInt, false, true},
    {"usampler2DArray", 0x8DD7, "Texture2DArray<uint4>", 3, Base::UInt, false, true},
};
const SamplerType& samplerType(const Type& t)
{
    for (const SamplerType& s : kSamplers)
        if (s.type == t.sampler)
            return s;
    return kSamplers[0];
}
const char* samplerState(const Type& t) { return samplerType(t).shadow ? "SamplerComparisonState" : "SamplerState"; }

// ------------------------------------------------------------------------------------------- the layout std140 ---

int alignedTo(int v, int a) { return (v + a - 1) / a * a; }

int sizeOf(const Type& t);
int alignOf(const Type& t)
{
    if (t.array || t.base == Base::Struct || t.cols > 1 || t.rows > 2)
        return 16;
    return t.rows * 4;
}
int elementSize(Type t)
{
    t.array = 0;
    return sizeOf(t);
}
int sizeOf(const Type& t)
{
    if (t.array)
        return alignedTo(elementSize(t), 16) * t.array;
    if (t.base == Base::Struct) {
        int at = 0;
        for (const Field& f : t.st->fields)
            at = alignedTo(at, alignOf(f.type)) + sizeOf(f.type);
        return alignedTo(at, 16);
    }
    if (t.cols > 1)
        return t.cols * 16;
    return t.rows * 4;
}

/// Writes members with the offsets of std140: the packing of HLSL has other rules, so what lacks is filled.
class Layout
{
public:
    int place(const Type& t, bool rowMajor, const std::string& name)
    {
        // (A row_major matrix of GLSL has its rows in the registers.)
        Type placed = t;
        if (rowMajor && t.cols > 1)
            std::swap(placed.cols, placed.rows);
        const int offset = alignedTo(at_, alignOf(placed));
        fill(offset);
        text += (rowMajor && t.cols > 1 ? "column_major " : "") + hlslName(t) + " " + name + suffix(t) + ";\n";
        at_ = offset + sizeOf(placed);
        // The end of an array or a matrix, where HLSL puts the next member.
        packed_ = at_;
        if (placed.array)
            packed_ -= alignedTo(elementSize(placed), 16) - lastPart(placed);
        else if (placed.cols > 1)
            packed_ -= 16 - placed.rows * 4;
        return offset;
    }
    void fill(int offset)
    {
        for (; packed_ < offset; packed_ += 4)
            text += "float " + pad + std::to_string(pads_++) + ";\n";
    }
    int end()
    {
        at_ = alignedTo(at_, 16);
        fill(at_);
        return at_;
    }
    std::string text, pad = "_pad";

private:
    static int lastPart(Type t)
    {
        t.array = 0;
        return t.base == Base::Struct ? alignedTo(sizeOf(t), 16) : t.cols > 1 ? t.cols * 16 - 16 + t.rows * 4 : t.rows * 4;
    }
    int at_ = 0, packed_ = 0, pads_ = 0;
};

// ------------------------------------------------------------------------------------------------- the parser ---

struct Expr
{
    Type type;
    std::string text;
    bool lvalue = false;
    std::optional<long long> value;  ///< of a constant int, uint or bool
    std::string state;               ///< of a sampler: its SamplerState
    std::string list;                ///< of an array constructor: { a, b, c }
    std::string path;                ///< of a uniform struct with samplers: its name, as the page writes it
    bool global = false;             ///< a variable that lives outside the function
    bool effects = false;            ///< it changes a variable, or can stop the shader
    /// Of a component or a column that a computed index picks: HLSL cannot write to it. `base` is the whole value, and
    /// `at` the index or `swizzle` the components in it. See Parser::store.
    std::shared_ptr<Expr> base;
    std::string at, swizzle;
};

struct Symbol
{
    Type type;
    std::string hlsl;
    bool lvalue = true;
    std::optional<long long> value;
    std::string state;
    bool* used = nullptr;
    const std::vector<Field>* block = nullptr;  ///< a block with an instance name
    int blocks = 0;                             ///< the elements of an array of blocks
    std::string path;                           ///< see Expr
};

struct Function
{
    std::string name, hlsl;
    Type result;
    struct Parameter
    {
        Type type;
        std::string qualifier;
        std::string hlsl;
    };
    std::vector<Parameter> parameters;
    bool defined = false;
    bool effects = false;  ///< see Expr
};

/// The functions that HLSL does not have, by the name that the code uses.
const std::map<std::string, std::string>& helperSources()
{
    static const std::map<std::string, std::string> kHelpers = [] {
        std::map<std::string, std::string> h;
        for (const char* n : {"", "2", "3", "4"}) {
            const std::string t = std::string("float") + n;
            h["_mod"] += t + " _mod(" + t + " x, " + t + " y) { return x - y * floor(x / y); }\n";
            h["_asinh"] += t + " _asinh(" + t + " x) { return sign(x) * log(abs(x) + sqrt(x * x + 1.0)); }\n";
            h["_acosh"] += t + " _acosh(" + t + " x) { return log(x + sqrt(x * x - 1.0)); }\n";
            h["_atanh"] += t + " _atanh(" + t + " x) { return 0.5 * log((1.0 + x) / (1.0 - x)); }\n";
        }
        h["_inverse"] =
            "float2x2 _inverse(float2x2 m) { return float2x2(m[1][1], -m[0][1], -m[1][0], m[0][0]) / determinant(m); }\n"
            "float3x3 _inverse(float3x3 m) { float3 a = m[0], b = m[1], c = m[2]; float3 x = cross(b, c), y = cross(c, a), z = cross(a, b);"
            " return transpose(float3x3(x, y, z)) / dot(a, x); }\n"
            "float4x4 _inverse(float4x4 m) {\n"
            " float s0 = m[0][0] * m[1][1] - m[1][0] * m[0][1], s1 = m[0][0] * m[1][2] - m[1][0] * m[0][2], s2 = m[0][0] * m[1][3] - m[1][0] * m[0][3];\n"
            " float s3 = m[0][1] * m[1][2] - m[1][1] * m[0][2], s4 = m[0][1] * m[1][3] - m[1][1] * m[0][3], s5 = m[0][2] * m[1][3] - m[1][2] * m[0][3];\n"
            " float c5 = m[2][2] * m[3][3] - m[3][2] * m[2][3], c4 = m[2][1] * m[3][3] - m[3][1] * m[2][3], c3 = m[2][1] * m[3][2] - m[3][1] * m[2][2];\n"
            " float c2 = m[2][0] * m[3][3] - m[3][0] * m[2][3], c1 = m[2][0] * m[3][2] - m[3][0] * m[2][2], c0 = m[2][0] * m[3][1] - m[3][0] * m[2][1];\n"
            " float d = 1.0 / (s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0);\n"
            " return float4x4(m[1][1] * c5 - m[1][2] * c4 + m[1][3] * c3, -m[0][1] * c5 + m[0][2] * c4 - m[0][3] * c3,"
            " m[3][1] * s5 - m[3][2] * s4 + m[3][3] * s3, -m[2][1] * s5 + m[2][2] * s4 - m[2][3] * s3,\n"
            " -m[1][0] * c5 + m[1][2] * c2 - m[1][3] * c1, m[0][0] * c5 - m[0][2] * c2 + m[0][3] * c1,"
            " -m[3][0] * s5 + m[3][2] * s2 - m[3][3] * s1, m[2][0] * s5 - m[2][2] * s2 + m[2][3] * s1,\n"
            " m[1][0] * c4 - m[1][1] * c2 + m[1][3] * c0, -m[0][0] * c4 + m[0][1] * c2 - m[0][3] * c0,"
            " m[3][0] * s4 - m[3][1] * s2 + m[3][3] * s0, -m[2][0] * s4 + m[2][1] * s2 - m[2][3] * s0,\n"
            " -m[1][0] * c3 + m[1][1] * c1 - m[1][2] * c0, m[0][0] * c3 - m[0][1] * c1 + m[0][2] * c0,"
            " -m[3][0] * s3 + m[3][1] * s1 - m[3][2] * s0, m[2][0] * s3 - m[2][1] * s1 + m[2][2] * s0) * d; }\n";
        h["_pack"] =
            "uint _packSnorm2x16(float2 v) { int2 i = int2(round(clamp(v, -1.0, 1.0) * 32767.0)); return (uint(i.x) & 0xFFFFu) | (uint(i.y) << 16); }\n"
            "float2 _unpackSnorm2x16(uint p) { int2 i = int2(int(p << 16) >> 16, int(p) >> 16); return clamp(float2(i) / 32767.0, -1.0, 1.0); }\n"
            "uint _packUnorm2x16(float2 v) { uint2 i = uint2(round(saturate(v) * 65535.0)); return i.x | (i.y << 16); }\n"
            "float2 _unpackUnorm2x16(uint p) { return float2(p & 0xFFFFu, p >> 16) / 65535.0; }\n"
            "uint _packHalf2x16(float2 v) { uint2 i = f32tof16(v); return i.x | (i.y << 16); }\n"
            "float2 _unpackHalf2x16(uint p) { return f16tof32(uint2(p & 0xFFFFu, p >> 16)); }\n";
        return h;
    }();
    return kHelpers;
}

class Parser
{
public:
    Parser(std::vector<Token> tokens, const ShaderOptions& options, ShaderCode& out)
        : tokens_(std::move(tokens)), options_(options), out_(out), es3_(out.version == 300)
    {
        scopes_.emplace_back();
    }

    void run()
    {
        while (peek().kind != Token::End)
            external();
        const auto main = functions_.find("main");
        if (main == functions_.end() || !main->second[0]->defined)
            fail(peek().line, "main", "no function main()");
        layout_.end();
        out_.uniformText = layout_.text;
        out_.uniformBytes = layout_.end();
        std::string helpers;
        for (const std::string& name : helpers_) {
            const auto it = helperSources().find(name);
            helpers += it != helperSources().end() ? it->second : made_[name];
        }
        out_.structs = structText_ + helpers;
        for (const auto& i : inputs_) out_.inputs.push_back(*i);
        for (const auto& o : outputs_) out_.outputs.push_back(*o);
        for (const auto& u : uniforms_) {
            // (The members of a struct share the mark of the struct.)
            for (ShaderVariable& v : u->leaves) {
                v.used = u->used;
                (v.offset < 0 ? out_.samplers : out_.uniforms).push_back(v);
            }
        }
        for (const auto& b : blocks_) {
            ShaderBlock block = *b;
            for (ShaderVariable& m : block.members)
                m.used = block.used;
            out_.blocks.push_back(std::move(block));
        }
    }

private:
    struct Uniform
    {
        bool used = false;
        std::vector<ShaderVariable> leaves;
    };

    // --- tokens ---
    const Token& peek(std::size_t ahead = 0) const { return tokens_[std::min(at_ + ahead, tokens_.size() - 1)]; }
    Token next()
    {
        const Token& t = peek();
        if (at_ < tokens_.size() - 1)
            ++at_;
        return t;
    }
    bool is(const char* text) const { return peek().text == text && peek().kind != Token::End; }
    bool accept(const char* text)
    {
        if (!is(text))
            return false;
        ++at_;
        return true;
    }
    void expect(const char* text)
    {
        if (!accept(text))
            syntax();
    }
    [[noreturn]] void syntax() const { fail(peek().line, peek().text, "syntax error"); }
    [[noreturn]] void error(const std::string& token, const std::string& what) const { fail(tokens_[at_ ? at_ - 1 : 0].line, token, what); }
    std::string identifier()
    {
        const Token t = next();
        if (t.kind != Token::Name || keyword(t.text))
            fail(t.line, t.text, "syntax error");
        if (t.text.compare(0, 3, "gl_") == 0 || t.text.compare(0, 6, "webgl_") == 0 || t.text.compare(0, 7, "_webgl_") == 0)
            fail(t.line, t.text, "the name is reserved");
        if (t.text.size() > (options_.webgl2 ? 1024u : 256u))
            fail(t.line, t.text.substr(0, 20), "the name is too long");
        return t.text;
    }
    bool keyword(const std::string& s) const
    {
        static const std::set<std::string> kWords = {
            "attribute", "const", "uniform", "varying", "break", "continue", "do", "for", "while", "if", "else", "in", "out", "inout", "true", "false",
            "lowp", "mediump", "highp", "precision", "invariant", "discard", "return", "struct", "void", "asm", "class", "union", "enum", "typedef",
            "hvec2", "hvec3", "hvec4", "dvec2", "dvec3", "dvec4", "fvec2", "fvec3", "fvec4", "sampler1D", "sampler1DShadow", "sampler2DRect",
            "sampler3DRect", "sampler2DRectShadow",
            "template", "this", "goto", "switch", "default", "inline", "noinline", "volatile", "public", "static", "extern", "external", "interface",
            "long", "short", "double", "half", "fixed", "unsigned", "superp", "input", "output", "sizeof", "cast", "namespace", "using"};
        static const std::set<std::string> kWords3 = {"layout", "centroid", "flat", "smooth", "case", "sample", "patch", "coherent", "restrict", "readonly",
                                                      "writeonly", "resource", "subroutine", "common", "partition", "active", "filter"};
        static const std::set<std::string> kWords1 = {"packed", "flat", "sampler3D", "sampler2DShadow"};
        if (kWords.count(s) || (es3_ ? kWords3 : kWords1).count(s))
            return true;
        Type t;
        return basicType(s, t);
    }

    // --- scopes ---
    Symbol* find(const std::string& name)
    {
        for (auto s = scopes_.rbegin(); s != scopes_.rend(); ++s)
            if (const auto it = s->variables.find(name); it != s->variables.end())
                return &it->second;
        return nullptr;
    }
    const Struct* findStruct(const std::string& name) const
    {
        for (auto s = scopes_.rbegin(); s != scopes_.rend(); ++s) {
            if (const auto it = s->structs.find(name); it != s->structs.end())
                return it->second;
            if (s->variables.count(name))
                return nullptr;
        }
        return nullptr;
    }
    void declare(const std::string& name, Symbol symbol)
    {
        Scope& s = scopes_.back();
        if (s.variables.count(name) || s.structs.count(name) || (scopes_.size() == 1 && functions_.count(name)))
            error(name, "redefinition");
        s.variables[name] = std::move(symbol);
    }
    std::string unique(const std::string& name) { return "v_" + name + "_" + std::to_string(++names_); }

    // --- types ---
    bool basicType(const std::string& s, Type& t) const
    {
        static const std::map<std::string, Type> kTypes = [] {
            std::map<std::string, Type> m;
            m["void"] = Type();
            m["float"] = kFloat, m["int"] = kInt, m["bool"] = kBool;
            for (int n = 2; n <= 4; ++n) {
                const std::string d = std::to_string(n);
                m["vec" + d] = make(Base::Float, n), m["ivec" + d] = make(Base::Int, n), m["bvec" + d] = make(Base::Bool, n);
                m["mat" + d] = make(Base::Float, n, n);
            }
            return m;
        }();
        static const std::map<std::string, Type> kTypes3 = [] {
            std::map<std::string, Type> m;
            m["uint"] = kUInt;
            for (int n = 2; n <= 4; ++n) {
                m["uvec" + std::to_string(n)] = make(Base::UInt, n);
                for (int k = 2; k <= 4; ++k)
                    m["mat" + std::to_string(n) + "x" + std::to_string(k)] = make(Base::Float, k, n);
            }
            return m;
        }();
        if (const auto it = kTypes.find(s); it != kTypes.end())
            return t = it->second, true;
        if (es3_)
            if (const auto it = kTypes3.find(s); it != kTypes3.end())
                return t = it->second, true;
        for (const SamplerType& k : kSamplers)
            if (s == k.name && (es3_ || !k.es3)) {
                t = Type();
                t.base = Base::Sampler;
                t.sampler = k.type;
                return true;
            }
        return false;
    }
    bool typeAhead() const
    {
        const Token& t = peek();
        if (t.kind != Token::Name)
            return false;
        Type unused;
        return basicType(t.text, unused) || t.text == "struct" || findStruct(t.text) != nullptr;
    }
    bool precisionWord()
    {
        const bool word = accept("highp") || accept("mediump") || accept("lowp");
        precise_ = precise_ || word;
        return word;
    }
    /// precision mediump float;
    void precision()
    {
        if (!precisionWord())
            syntax();
        precise_ = false;
        Type t;
        if (!basicType(next().text, t) || (t.base != Base::Float && t.base != Base::Int && t.base != Base::Sampler) || !(t.rows == 1 && t.cols == 1))
            error("precision", "the type has no precision");
        if (t.base == Base::Float)
            scopes_.back().floats = true;
        if (t.base == Base::Sampler)
            scopes_.back().samplers.insert(t.sampler);
        expect(";");
    }

    /// A type with its precision, and in ES 3.00 with the size of an array ("float[2]").
    Type typeSpecifier(bool needsPrecision = true)
    {
        precisionWord();
        const bool precise = precise_;
        precise_ = false;
        Type t;
        if (is("struct"))
            t = structType();
        else {
            const Token name = next();
            if (name.kind == Token::Name && basicType(name.text, t)) {
            } else if (const Struct* s = name.kind == Token::Name ? findStruct(name.text) : nullptr) {
                t.base = Base::Struct;
                t.st = s;
            } else {
                fail(name.line, name.text, "syntax error");
            }
            if (precise && (t.base == Base::Bool || t.base == Base::Void || t.base == Base::Struct))
                fail(name.line, name.text, "the type has no precision");
            if (needsPrecision && !precise && t.base == Base::Float && !options_.vertex && std::none_of(scopes_.begin(), scopes_.end(), [](const Scope& s) { return s.floats; }))
                fail(name.line, name.text, "no precision for float");
            if (es3_ && !precise && t.base == Base::Sampler && t.sampler != 0x8B5E && t.sampler != 0x8B60 &&
                std::none_of(scopes_.begin(), scopes_.end(), [&](const Scope& s) { return s.samplers.count(t.sampler) != 0; }))
                fail(name.line, name.text, "no precision for the sampler");
        }
        if (is("[")) {
            if (!es3_)
                syntax();
            t.array = arraySize(true);
        }
        return t;
    }
    /// The brackets of an array: its size, or -1 for [].
    int arraySize(bool mayBeEmpty)
    {
        expect("[");
        if (is("]")) {
            if (!mayBeEmpty || !es3_)
                syntax();
            next();
            return -1;
        }
        const Expr e = ternary();
        expect("]");
        if (!e.value || !e.type.scalar() || !e.type.integer())
            error("[]", "the size of an array must be a constant integer");
        if (*e.value <= 0 || *e.value > 65536)
            error("[]", "the size of the array is not valid");
        return int(*e.value);
    }
    void arraySuffix(Type& t, bool mayBeEmpty = false)
    {
        if (!is("["))
            return;
        if (t.array)
            error("[", "an array of arrays is not supported");
        t.array = arraySize(mayBeEmpty);
    }

    Type structType()
    {
        expect("struct");
        auto s = std::make_unique<Struct>();
        if (!is("{"))
            s->name = identifier();
        s->hlsl = unique(s->name.empty() ? "struct" : s->name);
        expect("{");
        Layout layout;
        while (!accept("}")) {
            if (is("struct"))
                error("struct", "a struct in a struct needs a declaration of its own");
            Type t = typeSpecifier();
            do {
                Field f;
                f.name = identifier();
                f.type = t;
                arraySuffix(f.type);
                if (f.type.base == Base::Void)
                    error(f.name, "a member cannot be void");
                s->arrays = s->arrays || f.type.array || (f.type.st && f.type.st->arrays);
                s->samplers = s->samplers || f.type.base == Base::Sampler || (f.type.st && f.type.st->samplers);
                if (f.type.st)
                    s->depth = std::max(s->depth, f.type.st->depth + 1);
                if (s->depth > 4)
                    error(f.name, "too many structs in structs");
                for (const Field& o : s->fields)
                    if (o.name == f.name)
                        error(f.name, "redefinition of the member");
                if (f.type.base != Base::Sampler)
                    layout.place(f.type, false, "u_" + f.name);
                else if (layout.text.empty())
                    layout.place(kFloat, false, "_none");  // (a struct of samplers alone is no empty struct)
                s->fields.push_back(f);
            } while (accept(","));
            expect(";");
        }
        if (s->fields.empty())
            error("struct", "the struct is empty");
        layout.end();
        structText_ += "struct " + s->hlsl + " {\n" + layout.text + "};\n";
        std::string parameters, body, equal;
        for (std::size_t i = 0; i < s->fields.size(); ++i) {
            const Field& f = s->fields[i];
            const std::string p = "p" + std::to_string(i);
            if (f.type.base == Base::Sampler)
                continue;
            parameters += (parameters.empty() ? "" : ", ") + hlslName(f.type) + " " + p + suffix(f.type);
            body += " r.u_" + f.name + " = " + p + ";";
            equal += " && " + same(f.type, "a.u_" + f.name, "b.u_" + f.name);
        }
        structText_ += s->hlsl + " " + s->hlsl + "_make(" + parameters + ") { " + s->hlsl + " r = (" + s->hlsl + ")0;" + body + " return r; }\n";
        structText_ += "bool " + s->hlsl + "_eq(" + s->hlsl + " a, " + s->hlsl + " b) { return true" + equal + "; }\n";
        structText_ += s->hlsl + " " + s->hlsl + "_select(bool c, " + s->hlsl + " a, " + s->hlsl + " b) { if (c) return a; return b; }\n";
        Type t;
        t.base = Base::Struct;
        t.st = s.get();
        if (!s->name.empty()) {
            if (scopes_.back().structs.count(s->name) || scopes_.back().variables.count(s->name))
                error(s->name, "redefinition");
            scopes_.back().structs[s->name] = s.get();
        }
        structs_.push_back(std::move(s));
        return t;
    }

    /// The text that compares two values.
    std::string same(const Type& t, const std::string& a, const std::string& b)
    {
        if (t.array) {
            Type one = t;
            one.array = 0;
            const std::string name = "_same" + std::to_string(t.array) + "_" + hlslName(t);
            if (compared_.insert(name).second) {
                const std::string test = same(one, "a[i]", "b[i]"), n = "[" + std::to_string(t.array) + "]", h = hlslName(t);
                structText_ += "bool " + name + "(" + h + " a" + n + ", " + h + " b" + n + ") { bool r = true; for (int i = 0; i < " + std::to_string(t.array) + "; ++i) r = r && " + test +
                               "; return r; }\n";
            }
            return name + "(" + a + ", " + b + ")";
        }
        return t.base == Base::Struct ? t.st->hlsl + "_eq(" + a + ", " + b + ")" : "all(" + a + " == " + b + ")";
    }

    // --- declarations outside functions ---
    struct Qualifiers
    {
        std::string storage;  ///< const, attribute, varying, uniform, in, out
        bool flat = false, invariant = false, rowMajor = false, any = false;
        int location = -1;
        bool std140 = true;
    };
    Qualifiers qualifiers()
    {
        Qualifiers q;
        for (;; q.any = true) {
            if (accept("invariant"))
                q.invariant = true;
            else if (es3_ && (accept("centroid") || accept("smooth")))
                ;
            else if (es3_ && accept("flat"))
                q.flat = true;
            else if (es3_ && accept("layout"))
                layoutQualifier(q);
            else if (is("const") || is("uniform") || (!es3_ && (is("attribute") || is("varying"))) || (es3_ && (is("in") || is("out")))) {
                if (!q.storage.empty())
                    syntax();
                q.storage = next().text;
            } else if (!precisionWord())
                return q;
        }
    }
    void layoutQualifier(Qualifiers& q)
    {
        expect("(");
        do {
            const std::string name = next().text;
            if (name == "row_major" || name == "column_major")
                q.rowMajor = name == "row_major";
            else if (name == "location") {
                expect("=");
                const Expr e = ternary();
                if (!e.value || *e.value < 0)
                    error(name, "the location is not valid");
                q.location = int(*e.value);
            } else if (name != "std140" && name != "shared" && name != "packed")
                error(name, "the layout is not valid");
        } while (accept(","));
        expect(")");
    }

    void external()
    {
        if (accept(";"))
            return;
        if (accept("precision"))
            return precision();
        const Qualifiers q = qualifiers();
        if (q.any && peek().kind == Token::Name && q.storage.empty() && !typeAhead()) {
            // invariant gl_Position;
            do {
                const Token t = next();
                if (t.kind != Token::Name)
                    syntax();
                for (auto* list : {&inputs_, &outputs_})
                    for (const auto& v : *list)
                        if (v->name == t.text)
                            v->invariant = v->invariant || q.invariant;
            } while (accept(","));
            expect(";");
            return;
        }
        if (q.storage == "uniform" && accept(";")) {
            defaultRowMajor_ = q.rowMajor;
            return;
        }
        if (es3_ && q.storage == "uniform" && peek().kind == Token::Name && peek(1).text == "{" && !typeAhead()) {
            block(q);
            return;
        }
        Type t = typeSpecifier();
        if (accept(";"))
            return;  // (a struct alone)
        if (accept(","))
            ;  // ("float, a;" has an empty declaration first)
        if (peek(1).text == "(" && q.storage.empty()) {
            function(t);
            return;
        }
        do {
            const std::string name = identifier();
            Type v = t;
            arraySuffix(v, q.storage.empty() || q.storage == "const");
            if (v.base == Base::Void)
                error(name, "a variable cannot be void");
            if (q.storage.empty() || q.storage == "const")
                variable(name, v, q.storage == "const", true);
            else if (q.storage == "uniform")
                uniform(name, v, q);
            else
                interface(name, v, q);
        } while (accept(","));
        expect(";");
    }

    void addLeaves(const std::string& name, const Type& t, int offset, bool rowMajor, std::vector<ShaderVariable>& out)
    {
        if (t.base == Base::Struct) {
            const int stride = alignedTo(elementSize(t), 16);
            for (int i = 0; i < std::max(t.array, 1); ++i) {
                int at = 0;
                for (const Field& f : t.st->fields) {
                    const std::string part = name + (t.array ? "[" + std::to_string(i) + "]" : "") + "." + f.name;
                    if (f.type.base == Base::Sampler) {
                        out.push_back(sampler(part, "s" + std::to_string(samplers_.size()) + "_" + f.name, f.type));
                        samplers_[part] = out.back().hlsl;
                        continue;
                    }
                    at = alignedTo(at, alignOf(f.type));
                    addLeaves(part, f.type, offset + i * stride + at, rowMajor, out);
                    at += sizeOf(f.type);
                }
            }
            return;
        }
        ShaderVariable v;
        v.name = name;
        v.type = glType(t);
        v.size = std::max(t.array, 1);
        v.array = t.array != 0;
        v.offset = offset;
        v.stride = alignedTo(elementSize(t), 16);
        v.rowMajor = rowMajor && t.cols > 1;
        out.push_back(std::move(v));
    }

    static ShaderVariable sampler(const std::string& name, const std::string& hlsl, const Type& t)
    {
        ShaderVariable v;
        v.name = name;
        v.hlsl = hlsl;
        v.hlslType = samplerType(t).texture;
        v.type = t.sampler;
        v.size = std::max(t.array, 1);
        v.array = t.array != 0;
        v.offset = -1;
        return v;
    }

    void uniform(const std::string& name, const Type& t, const Qualifiers&)
    {
        auto u = std::make_unique<Uniform>();
        Symbol s;
        s.type = t;
        s.lvalue = false;
        s.used = &u->used;
        s.hlsl = "u_" + name;
        if (t.base == Base::Sampler) {
            u->leaves.push_back(sampler(name, s.hlsl, t));
            s.state = s.hlsl + "_state";
        } else {
            const int offset = layout_.place(t, false, s.hlsl);
            addLeaves(name, t, offset, false, u->leaves);
            if (t.st && t.st->samplers)
                s.path = name;
        }
        declare(name, s);
        uniforms_.push_back(std::move(u));
    }

    void block(const Qualifiers& q)
    {
        const std::string blockName = identifier();
        const bool blockRowMajor = q.rowMajor || defaultRowMajor_;
        expect("{");
        auto fields = std::make_unique<std::vector<Field>>();
        while (!accept("}")) {
            Qualifiers m;
            m.rowMajor = blockRowMajor;
            while (is("layout") || is("highp") || is("mediump") || is("lowp") || is("uniform"))
                if (accept("layout"))
                    layoutQualifier(m);
                else if (!precisionWord())
                    next();
            const Type t = typeSpecifier();
            do {
                Field f;
                f.name = identifier();
                f.type = t;
                f.rowMajor = m.rowMajor;
                arraySuffix(f.type);
                if (f.type.base == Base::Void || f.type.base == Base::Sampler || (f.type.st && f.type.st->samplers))
                    error(f.name, "the type is not valid in a block");
                if (f.rowMajor && f.type.base == Base::Struct)
                    error(f.name, "a row_major struct is not supported");
                fields->push_back(f);
            } while (accept(","));
            expect(";");
        }
        std::string instance;
        int count = 0;
        if (!is(";")) {
            instance = identifier();
            if (is("["))
                count = arraySize(false);
        }
        // (Each element of an array of blocks is a buffer of its own.)
        ShaderBlock* first = nullptr;
        for (int k = 0; k < std::max(count, 1); ++k) {
            auto b = std::make_unique<ShaderBlock>();
            const std::string element = count ? "_" + std::to_string(k) : std::string(), prefix = "b_" + blockName + element + "_";
            b->name = blockName + (count ? "[" + std::to_string(k) + "]" : "");
            b->hlsl = "_block_" + blockName + element;
            Layout layout;
            layout.pad = "_pad_" + blockName + element + "_";
            for (const Field& f : *fields) {
                const int offset = layout.place(f.type, f.rowMajor, prefix + f.name);
                addLeaves(instance.empty() ? f.name : blockName + "." + f.name, f.type, offset, f.rowMajor, b->members);
                if (instance.empty()) {
                    Symbol s;
                    s.type = f.type;
                    s.lvalue = false;
                    s.used = &b->used;
                    s.hlsl = prefix + f.name;
                    declare(f.name, s);
                }
            }
            b->size = layout.end();
            b->text = layout.text;
            first = first ? first : b.get();
            if (count)
                b->used = true;
            blocks_.push_back(std::move(b));
        }
        if (!instance.empty()) {
            Symbol s;
            s.lvalue = false;
            s.used = &first->used;
            s.hlsl = "b_" + blockName + "_";
            s.block = fields.get();
            s.blocks = count;
            declare(instance, s);
        }
        blockFields_.push_back(std::move(fields));
        expect(";");
    }

    void interface(const std::string& name, const Type& t, const Qualifiers& q)
    {
        const bool input = q.storage == "attribute" || q.storage == "in" || (q.storage == "varying" && !options_.vertex);
        if (q.storage == "attribute" && !options_.vertex)
            error(name, "an attribute is for vertex shaders");
        if (t.array && (q.storage == "attribute" || (q.storage == "in" && options_.vertex)))
            error(name, "an attribute cannot be an array");
        if (t.base == Base::Sampler || t.base == Base::Bool || (!es3_ && t.base != Base::Float))
            error(name, "the type is not valid here");
        const bool varying = input != options_.vertex;
        if (t.base == Base::Struct) {
            if (!es3_ || !varying || t.array)
                error(name, "the type is not valid here");
            Symbol s;
            s.type = t;
            s.hlsl = "u_" + name;
            s.lvalue = !input;
            declare(name, s);
            out_.body += "static " + hlslName(t) + " " + s.hlsl + " = (" + hlslName(t) + ")0;\n";
            varyingLeaves(name, s.hlsl, t, q, input ? inputs_ : outputs_);
            return;
        }
        if (varying && t.integer() && !q.flat && !input)
            ;  // (the fragment shader says that it is flat)
        auto v = std::make_unique<ShaderVariable>();
        v->name = name;
        v->hlsl = "u_" + name;
        v->hlslType = hlslName(t);
        v->type = glType(t);
        v->size = std::max(t.array, 1);
        v->array = t.array != 0;
        v->flat = q.flat || t.base == Base::Int || t.base == Base::UInt;
        v->location = q.location;
        v->invariant = q.invariant;
        Symbol s;
        s.type = t;
        s.hlsl = v->hlsl;
        s.lvalue = !input;
        s.used = &v->used;
        declare(name, s);
        out_.body += "static " + hlslName(t) + " " + v->hlsl + suffix(t) + (t.array ? "" : " = (" + hlslName(t) + ")0") + ";\n";
        (input ? inputs_ : outputs_).push_back(std::move(v));
    }

    /// A struct between the shaders goes as its members.
    void varyingLeaves(const std::string& name, const std::string& hlsl, const Type& t, const Qualifiers& q, std::vector<std::unique_ptr<ShaderVariable>>& out)
    {
        for (const Field& f : t.st->fields) {
            if (f.type.base == Base::Sampler || f.type.base == Base::Bool || (f.type.st && f.type.array))
                error(f.name, "the type is not valid here");
            if (f.type.st) {
                varyingLeaves(name + "." + f.name, hlsl + ".u_" + f.name, f.type, q, out);
                continue;
            }
            auto v = std::make_unique<ShaderVariable>();
            v->name = name + "." + f.name;
            v->hlsl = hlsl + ".u_" + f.name;
            v->hlslType = hlslName(f.type);
            v->type = glType(f.type);
            v->size = std::max(f.type.array, 1);
            v->array = f.type.array != 0;
            v->flat = q.flat || f.type.base != Base::Float;
            v->invariant = q.invariant;
            v->used = true;
            out.push_back(std::move(v));
        }
    }

    /// The declaration of a variable, from after its name and array.
    void variable(const std::string& name, Type t, bool constant, bool global)
    {
        if (t.base == Base::Sampler || (t.st && t.st->samplers))
            error(name, "a sampler must be a uniform");
        Symbol s;
        s.hlsl = global ? "u_" + name : unique(name);
        s.lvalue = !constant;
        std::string text, value;
        if (accept("=")) {
            const Expr e = assignment();
            value = e.text;
            if (t.array == -1 && e.type.array)
                t.array = e.type.array;
            if (e.type != t)
                error(name, "cannot convert from '" + glslName(e.type) + "' to '" + glslName(t) + "'");
            if (constant)
                s.value = e.value;
            text = " = " + (e.list.empty() ? e.text : e.list);
        } else if (constant) {
            error(name, "a constant needs a value");
        } else if (t.array == -1) {
            error(name, "the array has no size");
        } else {
            text = zero(t);
        }
        s.type = t;
        declare(name, s);
        if (hoist_ && scopes_.size() == hoistDepth_) {
            *hoist_ += hlslName(t) + " " + s.hlsl + suffix(t) + zero(t) + ";\n";
            code_ += take(pre_) + (value.empty() ? "" : s.hlsl + " = " + value + ";\n");
            return;
        }
        const std::string line = std::string(global ? "static " : "") + (constant ? "const " : "") + hlslName(t) + " " + s.hlsl + suffix(t) + text + ";\n";
        if (global) {
            out_.body += take(pre_) + line;
        } else {
            code_ += take(pre_) + line;
        }
    }
    static std::string zero(const Type& t)
    {
        if (!t.array)
            return " = (" + hlslName(t) + ")0";
        std::string list = " = { ";
        for (int i = 0; i < t.array; ++i)
            list += (i ? ", " : "") + ("(" + hlslName(t) + ")0");
        return list + " }";
    }
    static std::string take(std::string& s)
    {
        std::string out;
        out.swap(s);
        return out;
    }

    void function(const Type& result)
    {
        auto f = std::make_unique<Function>();
        f->result = result;
        f->name = identifier();
        if (result.array == -1)
            error(f->name, "the array has no size");
        if (scopes_.back().variables.count(f->name) || scopes_.back().structs.count(f->name))
            error(f->name, "redefinition");
        expect("(");
        std::vector<std::string> names;
        if (is("void") && peek(1).text == ")")
            next();
        while (!is(")")) {
            Function::Parameter p;
            bool constant = false;
            for (;;) {
                if (accept("const"))
                    constant = true;
                else if (is("in") || is("out") || is("inout"))
                    p.qualifier = next().text;
                else if (!precisionWord())
                    break;
            }
            (void)constant;
            p.type = typeSpecifier();
            names.push_back(is(",") || is(")") || is("[") ? std::string() : identifier());
            arraySuffix(p.type);
            if (p.type.base == Base::Void)
                error(f->name, "a parameter cannot be void");
            if (p.type.st && p.type.st->samplers && (p.qualifier == "out" || p.qualifier == "inout"))
                error(f->name, "a struct with a sampler cannot be an out parameter");
            f->parameters.push_back(p);
            if (!accept(",") && !is(")"))
                syntax();
        }
        expect(")");
        Function* known = nullptr;
        for (const auto& o : functions_[f->name])
            if (sameParameters(*o, f->parameters))
                known = o.get();
        if (known && known->result != f->result)
            error(f->name, "the function has another type before");
        if (!known) {
            f->hlsl = f->name == "main" ? "_main" : unique(f->name);
            if (f->name == "main" && (!f->parameters.empty() || f->result.base != Base::Void))
                error("main", "main() must be a void function without parameters");
            known = f.get();
            functions_[f->name].push_back(std::move(f));
        }
        // (HLSL has no function that returns an array: the array is a parameter.)
        std::string head = (known->result.array ? "void" : hlslName(known->result)) + " " + known->hlsl + "(";
        scopes_.emplace_back();
        std::string start;
        for (std::size_t i = 0; i < known->parameters.size(); ++i) {
            const Function::Parameter& p = known->parameters[i];
            Symbol s;
            s.type = p.type;
            s.hlsl = unique(names[i].empty() ? "p" : names[i]);
            head += i ? ", " : "";
            if (p.type.base == Base::Sampler) {
                s.lvalue = false;
                s.state = s.hlsl + "_state";
                head += std::string(samplerType(p.type).texture) + " " + s.hlsl + suffix(p.type) + ", " + samplerState(p.type) + " " + s.state + suffix(p.type);
            } else {
                head += (p.qualifier.empty() ? "" : p.qualifier + " ") + hlslName(p.type) + " " + s.hlsl + suffix(p.type);
                // (The samplers of a struct are parameters of their own.)
                if (p.type.st && p.type.st->samplers) {
                    s.path = s.hlsl;
                    for (const auto& [part, type] : samplerParts(p.type, "")) {
                        const std::string id = unique("sampler");
                        samplers_[s.path + part] = id;
                        head += std::string(", ") + samplerType(type).texture + " " + id + suffix(type) + ", " + samplerState(type) + " " + id + "_state" + suffix(type);
                    }
                }
                if (p.qualifier == "out" && !p.type.array)
                    start += s.hlsl + " = (" + hlslName(p.type) + ")0;\n";
                else if (p.qualifier == "out")
                    for (int k = 0; k < p.type.array; ++k)
                        start += s.hlsl + "[" + std::to_string(k) + "] = (" + hlslName(p.type) + ")0;\n";
            }
            if (!names[i].empty())
                declare(names[i], s);
        }
        if (known->result.array) {
            result_ = unique("result");
            head += (known->parameters.empty() ? "out " : ", out ") + hlslName(known->result) + " " + result_ + suffix(known->result);
            for (int k = 0; k < known->result.array; ++k)
                start += result_ + "[" + std::to_string(k) + "] = (" + hlslName(known->result) + ")0;\n";
        }
        head += ")";
        if (accept(";")) {
            scopes_.pop_back();
            out_.body += head + ";\n";
            return;
        }
        if (known->defined)
            error(known->name, "redefinition of the function");
        known->defined = true;
        current_ = known;
        returned_ = false;
        code_.clear();
        for (const Function::Parameter& p : known->parameters)
            known->effects = known->effects || p.qualifier == "out" || p.qualifier == "inout";
        expect("{");
        while (!accept("}"))
            statement();
        scopes_.pop_back();
        // (A path without a return gives zero, as the values that a shader does not set.)
        if (known->result.base != Base::Void && !known->result.array)
            code_ += "return (" + hlslName(known->result) + ")0;\n";
        out_.body += head + " {\n" + start + code_ + "}\n";
        if (!options_.vertex && known->name != "main") {
            std::string first = code_;
            firstLevels(first);
            if (first != code_) {
                sampling_.insert(known->hlsl);
                head.replace(head.find(known->hlsl + "("), known->hlsl.size(), known->hlsl + "_0_");
                out_.body += head + " {\n" + start + first + "}\n";
            }
        }
        code_.clear();
        current_ = nullptr;
    }
    /// The samplers in a struct: ".member", "[1].member.member".
    static std::vector<std::pair<std::string, Type>> samplerParts(const Type& t, const std::string& path)
    {
        std::vector<std::pair<std::string, Type>> out;
        for (int i = 0; i < std::max(t.array, 1); ++i)
            for (const Field& f : t.st->fields) {
                const std::string part = path + (t.array ? "[" + std::to_string(i) + "]" : "") + "." + f.name;
                if (f.type.base == Base::Sampler)
                    out.emplace_back(part, f.type);
                else if (f.type.st && f.type.st->samplers)
                    for (auto& inner : samplerParts(f.type, part))
                        out.push_back(std::move(inner));
            }
        return out;
    }
    static bool sameParameters(const Function& f, const std::vector<Function::Parameter>& p)
    {
        if (f.parameters.size() != p.size())
            return false;
        for (std::size_t i = 0; i < p.size(); ++i)
            if (f.parameters[i].type != p[i].type)
                return false;
        return true;
    }

    // --- statements ---
    struct Depth
    {
        explicit Depth(Parser& p) : parser(p)
        {
            if (++parser.depth_ > 100)
                fail(parser.peek().line, parser.peek().text, "the shader is too complex");
        }
        ~Depth() { --parser.depth_; }
        Parser& parser;
    };

    void blockOrStatement()
    {
        scopes_.emplace_back();
        code_ += "{\n";
        if (accept("{"))
            while (!accept("}"))
                statement();
        else
            statement();
        code_ += "}\n";
        scopes_.pop_back();
    }
    Expr condition()
    {
        Expr e = expression();
        if (e.type != kBool)
            error("", "the condition must be a bool");
        return e;
    }
    void simple()
    {
        // A declaration or an expression, without its ";".
        if (is("const") || is("highp") || is("mediump") || is("lowp") || (typeAhead() && !(peek(1).text == "(" || (es3_ && constructorArray())))) {
            const bool constant = accept("const");
            const Type t = typeSpecifier();
            if (is(";"))
                return;
            accept(",");  // ("float, a;")
            do {
                const std::string name = identifier();
                Type v = t;
                arraySuffix(v, true);
                if (v.base == Base::Void)
                    error(name, "a variable cannot be void");
                variable(name, v, constant, false);
            } while (accept(","));
            return;
        }
        const Expr e = expression();
        code_ += take(pre_) + e.text + ";\n";
    }
    /// float[2](...) or float[](...) at this place, not a declaration.
    bool constructorArray() const
    {
        if (peek(1).text != "[")
            return false;
        std::size_t i = 1;
        for (int depth = 0; at_ + i < tokens_.size(); ++i) {
            if (peek(i).text == "[")
                ++depth;
            else if (peek(i).text == "]" && --depth == 0)
                break;
        }
        return peek(i + 1).text == "(";
    }
    void statement()
    {
        const Depth depth(*this);
        if (accept(";"))
            return;
        if (accept("precision"))
            return precision();
        if (!es3_ && (is("while") || is("do")))
            fail(peek().line, peek().text, "WebGL has no such loop");
        if (is("{")) {
            blockOrStatement();
        } else if (accept("if")) {
            expect("(");
            const Expr c = condition();
            expect(")");
            code_ += take(pre_) + "if (" + c.text + ")\n";
            blockOrStatement();
            if (accept("else")) {
                code_ += "else\n";
                blockOrStatement();
            }
        } else if (accept("for")) {
            expect("(");
            scopes_.emplace_back();
            code_ += "{\n";
            if (!accept(";")) {
                simple();
                expect(";");
            }
            const std::string start = take(pre_);
            Expr c;
            const std::size_t from = at_;
            if (!is(";"))
                c = condition();
            const bool counted = at_ > from && counts(from, at_);
            const std::string before = take(pre_);
            expect(";");
            std::string step;
            if (!is(")")) {
                step_ = true;
                step = expression().text;
                step_ = false;
            }
            const std::string beforeStep = take(pre_);
            expect(")");
            code_ += start;
            loop(before, c.text, beforeStep, step, counted, [this] { blockOrStatement(); });
            code_ += "}\n";
            scopes_.pop_back();
        } else if (accept("while")) {
            expect("(");
            const Expr c = condition();
            const std::string before = take(pre_);
            expect(")");
            loop(before, c.text, "", "", false, [this] { blockOrStatement(); });
        } else if (accept("do")) {
            const std::string before = take(code_);
            ++loops_;
            const bool outer = std::exchange(leaves_, true);
            blockOrStatement();
            --loops_;
            const std::string body = take(code_);
            expect("while");
            expect("(");
            const Expr c = condition();
            expect(")");
            expect(";");
            if (pre_.empty()) {
                code_ = "do\n" + body + "while (" + c.text + ");\n";
            } else {
                const std::string next = unique("next");
                code_ = "bool " + next + " = false;\nfor (;;) {\nif (" + next + ") {\n" + take(pre_) + "if (!(" + c.text + "))\nbreak;\n}\n" + next + " = true;\n" + body + "}\n";
            }
            endLoop(before, outer);
        } else if (es3_ && accept("switch")) {
            switchStatement();
        } else if (is("break") || is("continue")) {
            const std::string word = next().text;
            if (word == "break" ? !loops_ && !switches_ : !loops_)
                error(word, "not in a loop");
            leaves_ = leaves_ || loops_ > 0;
            code_ += word + ";\n";
            expect(";");
        } else if (accept("discard")) {
            leaves_ = leaves_ || loops_ > 0;
            if (options_.vertex)
                error("discard", "only for fragment shaders");
            current_->effects = true;
            code_ += "discard;\n";
            expect(";");
        } else if (accept("return")) {
            leaves_ = leaves_ || loops_ > 0;
            if (is(";")) {
                if (current_->result.base != Base::Void)
                    error("return", "the function returns a value");
                code_ += "return;\n";
            } else {
                const Expr e = expression();
                if (e.type != current_->result)
                    error("return", "cannot convert from '" + glslName(e.type) + "' to '" + glslName(current_->result) + "'");
                code_ += take(pre_) + (e.type.array ? result_ + " = " + e.text + ";\nreturn;\n" : "return " + e.text + ";\n");
            }
            expect(";");
        } else {
            simple();
            expect(";");
        }
    }
    /// A loop. `before` and `beforeStep`: statements that the condition and the step need first.
    /// The compiler of Direct3D takes no derivative in a loop whose end it does not know, or it tries for minutes. The
    /// textures in such a loop show their first level, also in the functions that the loop calls: "f_0_" for "f".
    void firstLevels(std::string& code) const
    {
        const auto all = [&code](const std::string& from, const std::string& to) {
            for (std::size_t at = 0; (at = code.find(from, at)) != std::string::npos; at += to.size())
                code.replace(at, from.size(), to);
        };
        for (const char* name : {"._SAMPLE(", "._SAMPLE_OFFSET(", "._SAMPLE_BIAS(", "._SAMPLE_CMP("})
            all(name, "._FIRST" + std::string(name + 8));
        for (const std::string& name : sampling_)
            all(name + "(", name + "_0_(");
    }
    /// A condition that only compares one variable with constants.
    bool counts(std::size_t from, std::size_t to)
    {
        std::set<std::string> names;
        for (std::size_t i = from; i < to; ++i) {
            const Token& t = tokens_[i];
            if (t.text == "(" && i > from && tokens_[i - 1].kind == Token::Name)
                return false;
            if (t.kind != Token::Name || t.text == "true" || t.text == "false")
                continue;
            const Symbol* s = find(t.text);
            if (!s || s->lvalue || s->used)
                names.insert(t.text);
        }
        return names.size() <= 1;
    }

    template <class F>
    void loop(const std::string& before, const std::string& condition, const std::string& beforeStep, const std::string& step, bool counted, F&& body)
    {
        ++loops_;
        const std::string outside = take(code_);
        const bool outer = std::exchange(leaves_, !counted);
        if (before.empty() && beforeStep.empty()) {
            code_ += "for (; " + condition + "; " + step + ")\n";
            body();
        } else {
            const std::string next = unique("next");
            code_ += "bool " + next + " = false;\nfor (;;) {\nif (" + next + ") {\n" + beforeStep + (step.empty() ? "" : step + ";\n") + "}\n" + next + " = true;\n" + before +
                     (condition.empty() ? "" : "if (!(" + condition + "))\nbreak;\n");
            body();
            code_ += "}\n";
        }
        --loops_;
        endLoop(outside, outer);
    }
    void endLoop(const std::string& outside, bool outer)
    {
        if (leaves_)
            firstLevels(code_);
        code_ = outside + code_;
        leaves_ = leaves_ || outer;
    }
    /// HLSL has no fall-through from a case with statements: such a case gets a copy of the cases after it.
    void switchStatement()
    {
        expect("(");
        const Expr v = expression();
        if (!v.type.scalar() || !v.type.integer())
            error("switch", "the value must be an integer");
        expect(")");
        expect("{");
        scopes_.emplace_back();
        ++switches_;
        std::string before = take(code_) + take(pre_), declared;
        std::string* const outerHoist = std::exchange(hoist_, &declared);
        const std::size_t outerDepth = std::exchange(hoistDepth_, scopes_.size());
        struct Case
        {
            std::string label, body;
            bool leaves = false;
        };
        std::vector<Case> cases;
        while (!accept("}")) {
            if (is("case") || is("default")) {
                Case c;
                if (accept("default")) {
                    c.label = "default:\n";
                } else {
                    next();
                    const Expr e = expression();
                    if (e.type != v.type || !e.value)
                        error("case", "the label must be a constant of the type of the switch");
                    c.label = "case " + e.text + ":\n";
                }
                expect(":");
                cases.push_back(c);
                continue;
            }
            if (cases.empty())
                syntax();
            const std::string word = peek().text;
            statement();
            cases.back().body += take(code_);
            cases.back().leaves = word == "break" || word == "return" || word == "continue" || word == "discard";
        }
        --switches_;
        scopes_.pop_back();
        hoist_ = outerHoist;
        hoistDepth_ = outerDepth;
        if (cases.empty()) {
            code_ = before + (v.effects ? v.text + ";\n" : "");
            return;
        }
        for (std::size_t i = cases.size(); i-- > 0;) {
            Case& c = cases[i];
            if (!c.leaves && !c.body.empty())
                c.body += i + 1 < cases.size() ? cases[i + 1].body : std::string("break;\n");
            else if (c.body.empty() && i + 1 == cases.size())
                c.body = "break;\n";
            if (c.body.size() > 200000)
                error("switch", "the shader is too complex");
        }
        code_ = before + "{\n" + declared + "switch (" + v.text + ") {\n";
        for (const Case& c : cases)
            code_ += c.label + (c.body.empty() ? "" : "{\n" + c.body + "}\n");
        code_ += "}\n}\n";
    }

    // --- expressions ---
    bool extension(const char* name) const { return std::count(options_.extensions.begin(), options_.extensions.end(), name) != 0; }

    Expr expression()
    {
        Expr e = assignment();
        while (is(",")) {
            next();
            const std::string first = take(pre_);
            Expr b = assignment();
            if (es3_)
                for (const Expr* x : {&e, &b})
                    if (x->type.array || x->type.base == Base::Void || (x->type.st && x->type.st->arrays))
                        error(",", "the type is not valid here");
            const bool effects = e.effects || b.effects;
            if (step_ && pre_.empty()) {
                b.text = "(" + e.text + ", " + b.text + ")";
                pre_ = first;
            } else {
                // (The order of the statements is certain; that of the comma of HLSL is not.)
                pre_ = first + (e.effects ? e.text + ";\n" : "") + take(pre_);
            }
            b.effects = effects;
            b.lvalue = false;
            if (es3_)
                b.value.reset();
            e = std::move(b);
        }
        return e;
    }

    /// A value that needs `before` and changes a variable: only one of two such values may run. The result is a
    /// variable that a statement before the expression sets.
    Expr choice(const std::string& first, const std::string& condition, const Type& type, const std::string& beforeA, const std::string& a,
                const std::string& beforeB, const std::string& b)
    {
        if (scopes_.size() == 1)
            error("?:", "the value is not constant");
        Expr r;
        r.type = type;
        r.text = unique("choice");
        pre_ = first + hlslName(type) + " " + r.text + " = (" + hlslName(type) + ")0;\nif (" + condition + ") {\n" + beforeA + r.text + " = " + a + ";\n} else {\n" + beforeB +
               r.text + " = " + b + ";\n}\n";
        return r;
    }

    /// Writes to a value with a `base`: a statement before the expression, that sets the whole value.
    void store(const Expr& target, const std::string& value)
    {
        std::string text = value;
        const Expr* e = &target;
        for (; e->base; e = e->base.get()) {
            const Type& whole = e->base->type;
            const std::string h = hlslName(whole), part = hlslName(e->type), name = "_put_" + h + "_" + e->swizzle;
            std::string body;
            if (!e->swizzle.empty())
                body = "v." + e->swizzle + " = x;";
            else
                for (int i = 0; i < (whole.matrix() ? whole.cols : whole.rows); ++i)
                    body += " if (i == " + std::to_string(i) + ") v[" + std::to_string(i) + "] = x;";
            made_[name] = h + " " + name + "(" + h + " v, int i, " + part + " x) { " + body + " return v; }\n";
            helpers_.insert(name);
            text = name + "(" + e->base->text + ", " + (e->at.empty() ? "0" : "int(" + e->at + ")") + ", " + text + ")";
        }
        pre_ += e->text + " = " + text + ";\n";
    }
    /// A variable before the statement, with the value.
    std::string kept(const Type& t, const std::string& value)
    {
        const std::string id = unique("kept");
        pre_ += hlslName(t) + " " + id + " = " + value + ";\n";
        return id;
    }

    void changes(const Expr& target)
    {
        if (target.global && current_)
            current_->effects = true;
    }

    Expr assignment()
    {
        const Depth depth(*this);
        Expr a = ternary();
        static const std::set<std::string> kAssign = {"=", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "^=", "|="};
        if (!kAssign.count(peek().text))
            return a;
        const std::string op = next().text;
        if (!a.lvalue)
            error(op, "the left side cannot change");
        const Expr b = assignment();
        changes(a);
        Expr r;
        r.type = a.type;
        if (a.base) {
            if (op == "=" && a.type != b.type)
                error("=", "cannot convert from '" + glslName(b.type) + "' to '" + glslName(a.type) + "'");
            const Expr value = op == "=" ? b : binary(op.substr(0, op.size() - 1), a, b);
            if (value.type != a.type)
                error(op, "wrong types '" + glslName(a.type) + "' and '" + glslName(b.type) + "'");
            store(a, value.text);
            r.text = a.text;
            return r;
        }
        r.effects = true;
        if (!es3_ && a.type.st && a.type.st->arrays)
            error(op, "a struct with an array cannot change as a whole");
        if (op == "=") {
            if (a.type != b.type)
                error("=", "cannot convert from '" + glslName(b.type) + "' to '" + glslName(a.type) + "'");
            if (a.type.array && !a.effects) {
                // (A statement of its own: d3dcompiler takes an old value for it in the condition of a loop.)
                pre_ += a.text + " = " + b.text + ";\n";
                r.text = a.text;
                r.effects = false;
                return r;
            }
            r.text = "(" + a.text + " = " + b.text + ")";
            return r;
        }
        const Expr value = binary(op.substr(0, op.size() - 1), a, b);
        if (value.type != a.type)
            error(op, "wrong types '" + glslName(a.type) + "' and '" + glslName(b.type) + "'");
        // (An index with an effect must run one time.)
        r.text = a.effects && value.text.compare(0, 4, "mul(") != 0 ? "(" + a.text + " " + op + " " + b.text + ")" : "(" + a.text + " = " + value.text + ")";
        return r;
    }

    Expr ternary()
    {
        Expr c = binaryLevel(0);
        if (!accept("?"))
            return c;
        if (c.type != kBool)
            error("?", "the condition must be a bool");
        const std::string first = take(pre_);
        const Expr a = expression();
        const std::string beforeA = take(pre_);
        expect(":");
        const Expr b = assignment();
        const std::string beforeB = take(pre_);
        pre_ = first;
        if (a.type != b.type)
            error("?:", "the types '" + glslName(a.type) + "' and '" + glslName(b.type) + "' are not the same");
        Expr r;
        r.type = a.type;
        if (a.type.array || a.type.base == Base::Sampler || a.type.base == Base::Void || (a.type.st && (a.type.st->samplers || a.type.st->arrays)))
            error("?:", "the type is not valid here");
        if (a.effects || b.effects || !beforeA.empty() || !beforeB.empty())
            return choice(first, c.text, a.type, beforeA, a.text, beforeB, b.text);
        if (a.type.base == Base::Struct)
            r.text = a.type.st->hlsl + "_select(" + c.text + ", " + a.text + ", " + b.text + ")";
        else
            r.text = "(" + c.text + " ? " + a.text + " : " + b.text + ")";
        if (c.value && a.value && b.value)
            r.value = *c.value ? a.value : b.value;
        return r;
    }

    /// The operators from `level` on: one call for all of them, because each call of the parser needs space on the stack.
    Expr binaryLevel(int level)
    {
        static const std::map<std::string, int> kLevels = {{"||", 0}, {"^^", 1}, {"&&", 2}, {"|", 3}, {"^", 4}, {"&", 5}, {"==", 6}, {"!=", 6}, {"<", 7}, {">", 7},
                                                           {"<=", 7}, {">=", 7}, {"<<", 8}, {">>", 8}, {"+", 9}, {"-", 9}, {"*", 10}, {"/", 10}, {"%", 10}};
        Expr a = unary();
        for (int count = 0; peek().kind == Token::Op; ++count) {
            const auto found = kLevels.find(peek().text);
            if (found == kLevels.end() || found->second < level)
                break;
            const std::string op = next().text;
            if (!es3_ && (op == "%" || op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>"))
                error(op, "the operator is reserved");
            const std::string first = take(pre_);
            const Expr b = binaryLevel(found->second + 1);
            const std::string beforeB = take(pre_);
            // (The compiler of Direct3D takes no longer row.)
            if (count > 500 || a.text.size() + b.text.size() > 4000000)
                error(op, "the shader is too complex");
            const bool effects = a.effects || b.effects;
            if ((op == "&&" || op == "||") && (b.effects || !beforeB.empty()) && a.type == kBool && b.type == kBool) {
                a = op == "&&" ? choice(first, a.text, kBool, beforeB, b.text, "", "false") : choice(first, a.text, kBool, "", "true", beforeB, b.text);
                continue;
            }
            pre_ = first + beforeB;
            a = binary(op, a, b);
            a.effects = effects;
        }
        return a;
    }

    Expr binary(const std::string& op, const Expr& a, const Expr& b)
    {
        const auto wrong = [&]() { error(op, "wrong operand types '" + glslName(a.type) + "' and '" + glslName(b.type) + "'"); };
        Expr r;
        const std::string plain = "(" + a.text + " " + op + " " + b.text + ")";
        if (op == "&&" || op == "||" || op == "^^") {
            if (a.type != kBool || b.type != kBool)
                wrong();
            r.type = kBool;
            r.text = op == "^^" ? "(" + a.text + " != " + b.text + ")" : plain;
            if (a.value && b.value)
                r.value = op == "&&" ? (*a.value && *b.value) : op == "||" ? (*a.value || *b.value) : (!*a.value != !*b.value);
            return r;
        }
        if (op == "==" || op == "!=") {
            if (a.type != b.type || (a.type.array && !es3_) || a.type.base == Base::Sampler || a.type.base == Base::Void || (a.type.st && (a.type.st->samplers || (a.type.st->arrays && !es3_))))
                wrong();
            r.type = kBool;
            if (a.type.array || a.type.base == Base::Struct)
                r.text = (op == "==" ? "" : "!") + same(a.type, a.text, b.text);
            else if (a.type.scalar())
                r.text = plain;
            else
                r.text = (op == "==" ? "all" : "any") + plain;
            if (a.value && b.value)
                r.value = (*a.value == *b.value) == (op == "==");
            return r;
        }
        if (op == "<" || op == ">" || op == "<=" || op == ">=") {
            if (a.type != b.type || !a.type.scalar() || !a.type.numeric())
                wrong();
            r.type = kBool;
            r.text = plain;
            if (a.value && b.value)
                r.value = op == "<" ? *a.value < *b.value : op == ">" ? *a.value > *b.value : op == "<=" ? *a.value <= *b.value : *a.value >= *b.value;
            return r;
        }
        if (!a.type.numeric() || !b.type.numeric())
            wrong();
        const bool shift = op == "<<" || op == ">>";
        const bool bits = shift || op == "%" || op == "&" || op == "|" || op == "^";
        if (bits && (!a.type.integer() || !b.type.integer()))
            wrong();
        if (a.type.base != b.type.base && !shift)
            wrong();
        r.text = plain;
        if (op == "*" && (a.type.matrix() || b.type.matrix()) && !a.type.scalar() && !b.type.scalar()) {
            // (The matrices are transposed: the order of the product changes.)
            const int aCols = a.type.vector() ? a.type.rows : a.type.cols;
            if (aCols != b.type.rows)
                wrong();
            r.type = a.type.vector() ? make(Base::Float, b.type.cols) : b.type.vector() ? make(Base::Float, a.type.rows)
                                                                                      : make(Base::Float, a.type.rows, b.type.cols);
            r.text = "mul(" + b.text + ", " + a.text + ")";
            return r;
        }
        if (a.type.scalar() && !shift)
            r.type = b.type;
        else if (b.type.scalar() || (a.type.rows == b.type.rows && a.type.cols == b.type.cols))
            r.type = a.type;
        else
            wrong();
        if (a.value && b.value && r.type.scalar()) {
            const long long x = *a.value, y = *b.value;
            if ((op == "/" || op == "%") && y == 0)
                error(op, "division by zero");
            long long v = op == "+" ? x + y : op == "-" ? x - y : op == "*" ? x * y : op == "/" ? x / y : op == "%" ? x % y : op == "&" ? (x & y)
                          : op == "|" ? (x | y) : op == "^" ? (x ^ y) : op == "<<" ? (long long)((unsigned long long)x << (y & 31)) : x >> (y & 31);
            r.value = r.type.base == Base::UInt ? (long long)std::uint32_t(v) : (long long)std::int32_t(v);
        }
        return r;
    }

    Expr unary()
    {
        const Depth depth(*this);
        const Token t = peek();
        if (t.kind == Token::Op && (t.text == "++" || t.text == "--" || t.text == "+" || t.text == "-" || t.text == "!" || t.text == "~")) {
            next();
            Expr a = unary();
            Expr r;
            r.type = a.type;
            r.effects = a.effects || t.text.size() == 2;
            if (t.text.size() == 2)
                changes(a);
            if (t.text == "!") {
                if (a.type != kBool)
                    error("!", "the operand must be a bool");
                if (a.value)
                    r.value = !*a.value;
            } else if (t.text == "~") {
                if (!es3_ || !a.type.integer())
                    error("~", "the operand must be an integer");
                if (a.value)
                    r.value = a.type.base == Base::UInt ? (long long)std::uint32_t(~*a.value) : ~*a.value;
            } else {
                if (!a.type.numeric())
                    error(t.text, "wrong operand type '" + glslName(a.type) + "'");
                if (t.text.size() == 2 && !a.lvalue)
                    error(t.text, "the operand cannot change");
                if (t.text.size() == 2 && a.base) {
                    store(a, "(" + a.text + (t.text == "++" ? " + 1)" : " - 1)"));
                    r.text = a.text;
                    r.effects = false;
                    return r;
                }
                if (t.text.size() == 2 && a.type.matrix()) {
                    r.text = "(" + a.text + (t.text == "++" ? " += 1.0)" : " -= 1.0)");
                    return r;
                }
                if (a.value && t.text.size() == 1)
                    r.value = t.text == "+" ? *a.value : a.type.base == Base::UInt ? (long long)std::uint32_t(-*a.value) : -*a.value;
            }
            r.text = "(" + t.text + a.text + ")";
            return r;
        }
        return postfix();
    }

    Expr postfix()
    {
        Expr e = primary();
        for (;;) {
            if (accept("[")) {
                const Expr i = expression();
                expect("]");
                e = index(e, i);
            } else if (accept(".")) {
                e = member(e);
            } else if (is("++") || is("--")) {
                const std::string op = next().text;
                if (!e.lvalue || !e.type.numeric())
                    error(op, "the operand cannot change");
                changes(e);
                if (e.base) {
                    Expr old;
                    old.type = e.type;
                    old.text = kept(e.type, e.text);
                    store(e, "(" + e.text + (op == "++" ? " + 1)" : " - 1)"));
                    e = old;
                    continue;
                }
                e.text = e.type.matrix() ? "((" + e.text + (op == "++" ? " += 1.0) - 1.0)" : " -= 1.0) + 1.0)") : "(" + e.text + op + ")";
                e.effects = true;
                e.lvalue = false;
                e.value.reset();
            } else {
                return e;
            }
        }
    }

    Expr index(const Expr& e, Expr i)
    {
        if (!i.type.scalar() || !i.type.integer())
            error("[]", "the index must be an integer");
        const int count = e.type.array ? e.type.array : e.type.matrix() ? e.type.cols : e.type.vector() ? e.type.rows : 0;
        if (!count)
            error("[]", "'" + glslName(e.type) + "' has no elements");
        if (i.value && (*i.value < 0 || *i.value >= count))
            error("[]", "the index is out of range");
        const bool computed = e.lvalue && !e.type.array && !i.value;
        if (e.lvalue && !i.value && i.effects && scopes_.size() > 1) {
            i.text = kept(i.type, i.text);
            i.effects = false;
        }
        Expr r;
        r.lvalue = e.lvalue;
        r.global = e.global;
        r.effects = e.effects || i.effects;
        r.type = e.type;
        // (An index that the shader computes stays in the array.)
        std::string at = i.value || e.type.base == Base::Sampler ? i.text
                         : i.type.base == Base::UInt ? "min(" + i.text + ", " + std::to_string(count - 1) + "u)"
                                                     : "clamp(" + i.text + ", 0, " + std::to_string(count - 1) + ")";
        if (i.value)
            at = std::to_string(*i.value);
        if (e.type.array)
            r.type.array = 0;
        else if (e.type.matrix())
            r.type.cols = 1;
        else
            r.type.rows = 1;
        r.text = e.text + "[" + at + "]";
        if (e.base || computed) {
            r.base = std::make_shared<Expr>(e);
            r.at = at;
        }
        if (!e.path.empty())
            r.path = e.path + "[" + (i.value ? at : "?") + "]";
        if (!e.state.empty())
            r.state = e.state + "[" + at + "]";
        return r;
    }

    Expr member(const Expr& e)
    {
        const Token t = next();
        if (t.kind != Token::Name)
            fail(t.line, t.text, "syntax error");
        Expr r;
        r.lvalue = e.lvalue;
        r.global = e.global;
        r.effects = e.effects;
        if (e.type.array && es3_ && t.text == "length" && is("(")) {
            expect("(");
            expect(")");
            if (e.effects)
                pre_ += e.text + ";\n";
            r.effects = false;
            r.type = kInt;
            r.value = e.type.array;
            r.text = std::to_string(e.type.array);
            r.lvalue = false;
            return r;
        }
        if (e.type.base == Base::Struct && !e.type.array) {
            for (const Field& f : e.type.st->fields)
                if (f.name == t.text) {
                    r.type = f.type;
                    r.text = e.text + ".u_" + f.name;
                    r.path = e.path.empty() ? e.path : e.path + "." + f.name;
                    if (f.type.base == Base::Sampler) {
                        const auto known = samplers_.find(r.path);
                        if (known == samplers_.end())
                            fail(t.line, t.text, "the index of a struct with a sampler must be constant");
                        r.text = known->second;
                        r.state = r.text + "_state";
                    }
                    return r;
                }
            fail(t.line, t.text, "no such member");
        }
        if (!e.type.vector() || t.text.size() > 4)
            fail(t.line, t.text, "the value has no such member");
        static const char* const kSets[] = {"xyzw", "rgba", "stpq"};
        const char* set = nullptr;
        for (const char* s : kSets)
            if (std::strchr(s, t.text[0]))
                set = s;
        std::string swizzle;
        bool twice = false;
        for (const char c : t.text) {
            const char* p = set ? std::strchr(set, c) : nullptr;
            if (!p || p - set >= e.type.rows)
                fail(t.line, t.text, "the vector has no such component");
            const char name = "xyzw"[p - set];
            twice = twice || swizzle.find(name) != std::string::npos;
            swizzle += name;
        }
        r.type = make(e.type.base, int(swizzle.size()));
        r.text = e.text + "." + swizzle;
        r.lvalue = e.lvalue && !twice;
        if (e.base) {
            r.base = std::make_shared<Expr>(e);
            r.swizzle = swizzle;
        }
        return r;
    }

    Expr primary()
    {
        const Token t = next();
        Expr e;
        switch (t.kind) {
        case Token::Int:
        case Token::UInt: {
            const unsigned long long v = std::strtoull(t.text.c_str(), nullptr, 0);
            if (v > 0xFFFFFFFFull)
                fail(t.line, t.text, "the number is too large");
            if (t.kind == Token::UInt && !es3_)
                fail(t.line, t.text, "syntax error");
            e.type = t.kind == Token::UInt ? kUInt : kInt;
            e.value = t.kind == Token::UInt ? (long long)v : (long long)std::int32_t(std::uint32_t(v));
            e.text = t.kind == Token::UInt ? std::to_string(v) + "u" : *e.value < 0 ? "(" + std::to_string(*e.value) + ")" : std::to_string(*e.value);
            return e;
        }
        case Token::Float: {
            e.type = kFloat;
            const double wide = std::strtod(t.text.c_str(), nullptr);
            if (wide > 3.4028235677973366e38) {
                e.text = "1.#INF";
                return e;
            }
            const float v = float(wide);
            char buffer[40];
            std::snprintf(buffer, sizeof buffer, "%.9g", double(v));
            e.text = buffer;
            if (e.text.find_first_of(".e") == std::string::npos)
                e.text += ".0";
            return e;
        }
        case Token::Op:
            if (t.text == "(") {
                e = expression();
                expect(")");
                e.text = "(" + e.text + ")";
                return e;
            }
            break;
        case Token::Name: {
            if (t.text == "true" || t.text == "false") {
                e.type = kBool;
                e.text = t.text;
                e.value = t.text == "true";
                return e;
            }
            --at_;
            if (typeAhead() && !is("struct"))
                return constructor();
            ++at_;
            if (is("(")) {
                if (find(t.text))
                    fail(t.line, t.text, "is not a function");
                next();
                return call(t);
            }
            if (t.text.compare(0, 3, "gl_") == 0)
                return builtinVariable(t);
            Symbol* s = find(t.text);
            if (!s)
                fail(t.line, t.text, keyword(t.text) ? "syntax error" : "undeclared identifier");
            if (s->used)
                *s->used = true;
            if (s->block) {
                std::string prefix = s->hlsl;
                if (s->blocks) {
                    expect("[");
                    const Expr i = expression();
                    expect("]");
                    if (!i.value || *i.value < 0 || *i.value >= s->blocks)
                        error(t.text, "the index of a block must be a constant in its range");
                    prefix += std::to_string(*i.value) + "_";
                }
                expect(".");
                const std::string name = next().text;
                for (const Field& f : *s->block)
                    if (f.name == name) {
                        e.type = f.type;
                        e.text = prefix + name;
                        return e;
                    }
                error(name, "no such member in the block");
            }
            e.type = s->type;
            e.text = s->hlsl;
            e.lvalue = s->lvalue;
            e.value = s->value;
            e.state = s->state;
            e.path = s->path;
            e.global = scopes_[0].variables.count(t.text) && s == &scopes_[0].variables[t.text];
            return e;
        }
        default: break;
        }
        fail(t.line, t.text, "syntax error");
    }

    Expr builtinVariable(const Token& t)
    {
        struct Known
        {
            const char* name;
            Type type;
            int stages;  ///< 1 vertex, 2 fragment
            bool lvalue;
            int versions;  ///< 1: ES 1.00, 2: ES 3.00
        };
        const Type vec4 = make(Base::Float, 4), vec2 = make(Base::Float, 2);
        const Known kKnown[] = {{"gl_Position", vec4, 1, true, 3},   {"gl_PointSize", kFloat, 1, true, 3},    {"gl_VertexID", kInt, 1, false, 2},
                                {"gl_InstanceID", kInt, 1, false, 2}, {"gl_FragCoord", vec4, 2, false, 3},     {"gl_FrontFacing", kBool, 2, false, 3},
                                {"gl_PointCoord", vec2, 2, false, 3}, {"gl_FragColor", vec4, 2, true, 1},      {"gl_FragDepth", kFloat, 2, true, 2},
                                {"gl_FragDepthEXT", kFloat, 2, true, 1}};
        Expr e;
        for (const Known& k : kKnown)
            if (t.text == k.name && (k.stages & (options_.vertex ? 1 : 2)) && (k.versions & (es3_ ? 2 : 1))) {
                if (t.text == "gl_FragDepthEXT" && !extension("GL_EXT_frag_depth"))
                    fail(t.line, t.text, "the extension GL_EXT_frag_depth is not on");
                e.type = k.type;
                e.lvalue = k.lvalue;
                e.global = true;
                e.text = t.text == "gl_FragDepthEXT" ? "gl_FragDepth" : t.text;
                out_.builtins.insert(e.text);
                return e;
            }
        if (t.text == "gl_FragData" && !options_.vertex && !es3_) {
            e.type = vec4;
            e.type.array = extension("GL_EXT_draw_buffers") ? options_.maxDrawBuffers : 1;
            e.lvalue = e.global = true;
            e.text = t.text;
            out_.builtins.insert(t.text);
            return e;
        }
        if (t.text == "gl_DepthRange") {
            expect(".");
            out_.builtins.insert(t.text);
            const std::string name = next().text;
            if (name != "near" && name != "far" && name != "diff")
                error(name, "no such member");
            e.type = kFloat;
            e.text = name == "near" ? "_driverDepth.x" : name == "far" ? "_driverDepth.y" : "(_driverDepth.y - _driverDepth.x)";
            return e;
        }
        const std::pair<const char*, int> kLimits[] = {
            {"gl_MaxVertexAttribs", kMaxAttributes}, {"gl_MaxVertexUniformVectors", 1024}, {"gl_MaxVaryingVectors", kMaxVaryings},
            {"gl_MaxVertexTextureImageUnits", kMaxSamplers}, {"gl_MaxCombinedTextureImageUnits", 2 * kMaxSamplers},
            {"gl_MaxTextureImageUnits", kMaxSamplers}, {"gl_MaxFragmentUniformVectors", 1024},
            {"gl_MaxDrawBuffers", es3_ || extension("GL_EXT_draw_buffers") ? options_.maxDrawBuffers : 1}, {"gl_MaxVertexOutputVectors", kMaxVaryings + 1},
            {"gl_MaxFragmentInputVectors", kMaxVaryings}, {"gl_MinProgramTexelOffset", -8}, {"gl_MaxProgramTexelOffset", 7}};
        for (const auto& [name, value] : kLimits)
            if (t.text == name) {
                e.type = kInt;
                e.value = value;
                e.text = "(" + std::to_string(value) + ")";
                return e;
            }
        fail(t.line, t.text, "undeclared identifier");
    }

    std::vector<Expr> arguments()
    {
        std::vector<Expr> out;
        if (is("void") && peek(1).text == ")")
            next();
        if (accept(")"))
            return out;
        do
            out.push_back(assignment());
        while (accept(","));
        expect(")");
        return out;
    }

    Expr constructor()
    {
        Type t = typeSpecifier(false);
        const std::string name = glslName(t);
        expect("(");
        const std::vector<Expr> a = arguments();
        Expr r;
        r.type = t;
        for (const Expr& e : a)
            r.effects = r.effects || e.effects;
        if (t.array) {
            if (t.array == -1)
                r.type.array = t.array = int(a.size());
            Type element = t;
            element.array = 0;
            if (int(a.size()) != t.array)
                error(name, "wrong number of values");
            for (const Expr& e : a) {
                if (e.type != element)
                    error(name, "cannot convert from '" + glslName(e.type) + "'");
                r.list += (r.list.empty() ? "{ " : ", ") + e.text;
            }
            r.list += " }";
            // (Used as a value: a variable before the statement holds the array.)
            r.text = unique("array");
            pre_ += (scopes_.size() == 1 ? "static " : "") + hlslName(t) + " " + r.text + suffix(t) + " = " + r.list + ";\n";
            return r;
        }
        if (a.empty())
            error(name, "the constructor has no values");
        if (t.base == Base::Struct) {
            if (a.size() != t.st->fields.size())
                error(name, "wrong number of values");
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (a[i].type != t.st->fields[i].type)
                    error(name, "cannot convert from '" + glslName(a[i].type) + "' to '" + glslName(t.st->fields[i].type) + "'");
                r.text += (i ? ", " : "") + a[i].text;
            }
            r.text = t.st->hlsl + "_make(" + r.text + ")";
            return r;
        }
        if (!t.plain())
            error(name, "the type has no constructor");
        for (const Expr& e : a)
            if (!e.type.plain())
                error(name, "cannot convert from '" + glslName(e.type) + "'");
        const std::string h = hlslName(t);
        if (a.size() == 1) {
            const Expr& e = a[0];
            if (t.scalar()) {
                const std::string first = e.type.matrix() ? e.text + "[0][0]" : e.type.vector() ? e.text + ".x" : e.text;
                r.text = "(" + h + ")(" + first + ")";
                r.text = "(" + r.text + ")";
                if (e.value)
                    r.value = t.base == Base::Bool ? *e.value != 0 : t.base == Base::Float ? std::optional<long long>() : t.base == Base::UInt ? (long long)std::uint32_t(*e.value) : (long long)std::int32_t(*e.value);
                return r;
            }
            if (e.type.scalar()) {
                r.text = t.matrix() ? diagonal(t, e.text) : "((" + h + ")(" + e.text + "))";
                return r;
            }
            if (t.matrix() && e.type.matrix()) {
                r.text = t == e.type ? e.text : resize(t, e);
                return r;
            }
            if (t.vector() && e.type.vector()) {
                if (e.type.rows < t.rows)
                    error(name, "not enough values");
                r.text = "((" + h + ")(" + e.text + (e.type.rows > t.rows ? std::string(".") + std::string("xyzw").substr(0, std::size_t(t.rows)) : "") + "))";
                return r;
            }
        }
        int have = 0;
        const int need = t.components();
        for (std::size_t i = 0; i < a.size(); ++i) {
            const Expr& e = a[i];
            if (t.matrix() && e.type.matrix())
                error(name, "a matrix among other values");
            if (have >= need)
                error(name, "too many values");
            r.text += i ? ", " : "";
            int n = e.type.components();
            if (e.type.matrix()) {
                // (Its columns, as far as the vector needs them.)
                for (int c = 0; c < e.type.cols && have < need; ++c) {
                    const int take = std::min(e.type.rows, need - have);
                    r.text += (c ? ", " : "") + e.text + "[" + std::to_string(c) + "]." + std::string("xyzw").substr(0, std::size_t(take));
                    have += take;
                }
                continue;
            }
            if (have + n > need) {
                n = need - have;
                r.text += e.text + "." + std::string("xyzw").substr(0, std::size_t(n));
            } else {
                r.text += e.text;
            }
            have += n;
        }
        if (have < need)
            error(name, "not enough values");
        r.text = h + "(" + r.text + ")";
        return r;
    }
    std::string diagonal(const Type& t, const std::string& value)
    {
        const std::string name = "_diagonal" + std::to_string(t.cols) + std::to_string(t.rows), h = hlslName(t);
        std::string list;
        for (int c = 0; c < t.cols; ++c)
            for (int r = 0; r < t.rows; ++r)
                list += (list.empty() ? "" : ", ") + std::string(c == r ? "v" : "0.0");
        made_[name] = h + " " + name + "(float v) { return " + h + "(" + list + "); }\n";
        helpers_.insert(name);
        return name + "((float)(" + value + "))";
    }
    std::string resize(const Type& t, const Expr& e)
    {
        const std::string h = hlslName(t), from = hlslName(e.type), name = "_resize" + h + from;
        std::string list;
        for (int c = 0; c < t.cols; ++c)
            for (int r = 0; r < t.rows; ++r)
                list += (list.empty() ? "" : ", ") + (c < e.type.cols && r < e.type.rows ? "m[" + std::to_string(c) + "][" + std::to_string(r) + "]" : std::string(c == r ? "1.0" : "0.0"));
        made_[name] = h + " " + name + "(" + from + " m) { return " + h + "(" + list + "); }\n";
        helpers_.insert(name);
        return name + "(" + e.text + ")";
    }

    Expr call(const Token& name)
    {
        std::vector<Expr> a = arguments();
        const auto it = functions_.find(name.text);
        if (it != functions_.end()) {
            for (const auto& f : it->second) {
                if (f->parameters.size() != a.size())
                    continue;
                bool same = true;
                for (std::size_t i = 0; i < a.size(); ++i)
                    same = same && f->parameters[i].type == a[i].type;
                if (!same)
                    continue;
                if (f.get() == current_)
                    fail(name.line, name.text, "recursion is not possible");
                Expr r;
                r.type = f->result;
                r.text = f->hlsl + "(";
                // (A function whose body comes later: it can do all.)
                r.effects = f->effects || !f->defined;
                if (r.effects && current_)
                    current_->effects = true;
                std::vector<std::pair<const Expr*, std::string>> after;
                for (std::size_t i = 0; i < a.size(); ++i) {
                    r.effects = r.effects || a[i].effects;
                    const std::string& q = f->parameters[i].qualifier;
                    if ((q == "out" || q == "inout") && !a[i].lvalue)
                        fail(name.line, name.text, "the argument of an out parameter cannot change");
                    std::string argument = a[i].text;
                    if ((q == "out" || q == "inout") && a[i].base) {
                        argument = kept(a[i].type, a[i].text);
                        after.emplace_back(&a[i], argument);
                    }
                    if (q == "out" || q == "inout")
                        changes(a[i]);
                    r.text += (i ? ", " : "") + argument + (a[i].state.empty() ? "" : ", " + a[i].state);
                    if (a[i].type.st && a[i].type.st->samplers)
                        for (const auto& [part, type] : samplerParts(a[i].type, a[i].path)) {
                            const auto known = samplers_.find(part);
                            if (known == samplers_.end())
                                fail(name.line, name.text, "the index of a struct with a sampler must be constant");
                            r.text += ", " + known->second + ", " + known->second + "_state";
                        }
                }
                if (f->result.array) {
                    const std::string id = unique("array");
                    pre_ += hlslName(r.type) + " " + id + suffix(r.type) + ";\n" + r.text + (a.empty() ? "" : ", ") + id + ");\n";
                    r.text = id;
                    r.effects = false;
                } else {
                    r.text += ")";
                    if (!after.empty()) {
                        if (r.type.base == Base::Void)
                            pre_ += r.text + ";\n", r.text = "0";
                        else
                            r.text = kept(r.type, r.text);
                        r.effects = false;
                    }
                }
                for (const auto& [target, id] : after)
                    store(*target, id);
                return r;
            }
        }
        Expr r;
        if (builtin(name.text, a, r)) {
            for (const Expr& e : a)
                r.effects = r.effects || e.effects;
            return r;
        }
        std::string types;
        for (const Expr& e : a)
            types += (types.empty() ? "" : ", ") + glslName(e.type);
        fail(name.line, name.text, "no function for (" + types + ")");
    }

    // --- the functions of the language ---
    bool builtin(const std::string& n, std::vector<Expr>& a, Expr& r)
    {
        const std::size_t count = a.size();
        const auto isFloat = [&](std::size_t i) { return i < count && a[i].type.plain() && a[i].type.base == Base::Float && a[i].type.cols == 1; };
        const auto same = [&](std::size_t i, std::size_t k) { return i < count && k < count && a[i].type == a[k].type; };
        const auto list = [&](const std::string& f) {
            std::string s = f + "(";
            for (std::size_t i = 0; i < count; ++i)
                s += (i ? ", " : "") + a[i].text;
            return s + ")";
        };
        const auto give = [&](const Type& t, const std::string& text) {
            r.type = t;
            r.text = text;
            return true;
        };
        // One vector of floats in, the same out.
        static const std::map<std::string, std::string> kOne = {
            {"radians", "radians"}, {"degrees", "degrees"}, {"sin", "sin"}, {"cos", "cos"}, {"tan", "tan"}, {"asin", "asin"}, {"acos", "acos"},
            {"atan", "atan"}, {"exp", "exp"}, {"log", "log"}, {"exp2", "exp2"}, {"log2", "log2"}, {"sqrt", "sqrt"}, {"inversesqrt", "rsqrt"},
            {"floor", "floor"}, {"ceil", "ceil"}, {"fract", "frac"}, {"normalize", "normalize"}};
        static const std::map<std::string, std::string> kOne3 = {{"sinh", "sinh"}, {"cosh", "cosh"}, {"tanh", "tanh"}, {"asinh", "_asinh"},
                                                                 {"acosh", "_acosh"}, {"atanh", "_atanh"}, {"trunc", "trunc"}, {"round", "round"},
                                                                 {"roundEven", "round"}};
        if (count == 1 && isFloat(0)) {
            auto it = kOne.find(n);
            bool found = it != kOne.end();
            if (!found && es3_)
                it = kOne3.find(n), found = it != kOne3.end();
            if (found) {
                if (it->second[0] == '_')
                    helpers_.insert(it->second);
                return give(a[0].type, n == "normalize" && a[0].type.scalar() ? "((float)sign(" + a[0].text + "))" : list(it->second));
            }
        }
        if ((n == "abs" || n == "sign") && count == 1 && (isFloat(0) || (es3_ && a[0].type.integer() && a[0].type.base == Base::Int)))
            return give(a[0].type, n == "abs" ? list("abs") : "((" + hlslName(a[0].type) + ")" + list("sign") + ")");
        if (n == "atan" && count == 2 && isFloat(0) && same(0, 1))
            return give(a[0].type, list("atan2"));
        if (n == "pow" && count == 2 && isFloat(0) && same(0, 1))
            return give(a[0].type, list("pow"));
        if (n == "mod" && count == 2 && isFloat(0) && (same(0, 1) || a[1].type == kFloat)) {
            helpers_.insert("_mod");
            return give(a[0].type, "_mod(" + a[0].text + ", (" + hlslName(a[0].type) + ")(" + a[1].text + "))");
        }
        if ((n == "min" || n == "max") && count == 2 && a[0].type.numeric() && a[0].type.cols == 1 && (isFloat(0) || es3_) &&
            (same(0, 1) || (a[1].type.scalar() && a[1].type.base == a[0].type.base)))
            return give(a[0].type, list(n));
        if (n == "clamp" && count == 3 && a[0].type.numeric() && a[0].type.cols == 1 && (isFloat(0) || es3_) && same(1, 2) &&
            (same(0, 1) || (a[1].type.scalar() && a[1].type.base == a[0].type.base)))
            return give(a[0].type, list("clamp"));
        if (n == "mix" && count == 3 && isFloat(0) && same(0, 1)) {
            if (a[2].type == a[0].type || a[2].type == kFloat)
                return give(a[0].type, list("lerp"));
            if (es3_ && a[2].type.base == Base::Bool && a[2].type.rows == a[0].type.rows && !a[2].type.array)
                return give(a[0].type, "(" + a[2].text + " ? " + a[1].text + " : " + a[0].text + ")");
        }
        if (n == "step" && count == 2 && isFloat(1) && (same(0, 1) || a[0].type == kFloat))
            return give(a[1].type, "step((" + hlslName(a[1].type) + ")(" + a[0].text + "), " + a[1].text + ")");
        if (n == "smoothstep" && count == 3 && isFloat(2) && same(0, 1) && (same(0, 2) || a[0].type == kFloat)) {
            const std::string h = hlslName(a[2].type);
            return give(a[2].type, "smoothstep((" + h + ")(" + a[0].text + "), (" + h + ")(" + a[1].text + "), " + a[2].text + ")");
        }
        if (n == "length" && count == 1 && isFloat(0))
            return give(kFloat, list("length"));
        if ((n == "distance" || n == "dot") && count == 2 && isFloat(0) && same(0, 1))
            return give(kFloat, list(n));
        if (n == "cross" && count == 2 && isFloat(0) && a[0].type.rows == 3 && same(0, 1))
            return give(a[0].type, list("cross"));
        if (n == "faceforward" && count == 3 && isFloat(0) && same(0, 1) && same(0, 2))
            return give(a[0].type, "(dot(" + a[2].text + ", " + a[1].text + ") < 0.0 ? " + a[0].text + " : -" + a[0].text + ")");
        if (n == "reflect" && count == 2 && isFloat(0) && same(0, 1))
            return give(a[0].type, "(" + a[0].text + " - 2.0 * dot(" + a[1].text + ", " + a[0].text + ") * " + a[1].text + ")");
        if (n == "refract" && count == 3 && isFloat(0) && same(0, 1) && a[2].type == kFloat) {
            const std::string h = hlslName(a[0].type), f = "_refract" + h;
            made_[f] = h + " " + f + "(" + h + " i, " + h + " n, float eta) { float d = dot(n, i), k = 1.0 - eta * eta * (1.0 - d * d); return k < 0.0 ? (" +
                       h + ")0.0 : eta * i - (eta * d + sqrt(max(k, 0.0))) * n; }\n";
            helpers_.insert(f);
            return give(a[0].type, list(f));
        }
        if (n == "matrixCompMult" && count == 2 && a[0].type.matrix() && same(0, 1))
            return give(a[0].type, "(" + a[0].text + " * " + a[1].text + ")");
        if (es3_ && count == 1 && a[0].type.matrix()) {
            if (n == "transpose")
                return give(make(Base::Float, a[0].type.cols, a[0].type.rows), list("transpose"));
            if (n == "determinant" && a[0].type.cols == a[0].type.rows)
                return give(kFloat, list("determinant"));
            if (n == "inverse" && a[0].type.cols == a[0].type.rows) {
                helpers_.insert("_inverse");
                return give(a[0].type, list("_inverse"));
            }
        }
        if (es3_ && n == "outerProduct" && count == 2 && isFloat(0) && isFloat(1) && a[0].type.vector() && a[1].type.vector()) {
            const Type t = make(Base::Float, a[0].type.rows, a[1].type.rows);
            const std::string h = hlslName(t), f = "_outer" + h;
            std::string rows;
            for (int c = 0; c < t.cols; ++c)
                rows += (c ? ", " : "") + ("a * b[" + std::to_string(c) + "]");
            made_[f] = h + " " + f + "(" + hlslName(a[0].type) + " a, " + hlslName(a[1].type) + " b) { return " + h + "(" + rows + "); }\n";
            helpers_.insert(f);
            return give(t, list(f));
        }
        static const std::map<std::string, const char*> kCompare = {{"lessThan", "<"}, {"lessThanEqual", "<="}, {"greaterThan", ">"},
                                                                    {"greaterThanEqual", ">="}, {"equal", "=="}, {"notEqual", "!="}};
        if (const auto it = kCompare.find(n); it != kCompare.end() && count == 2 && same(0, 1) && a[0].type.vector() &&
                                              (a[0].type.base != Base::Bool || it->second[1] == '=' && it->second[0] != '<' && it->second[0] != '>'))
            return give(make(Base::Bool, a[0].type.rows), "(" + a[0].text + " " + it->second + " " + a[1].text + ")");
        if ((n == "any" || n == "all" || n == "not") && count == 1 && a[0].type.vector() && a[0].type.base == Base::Bool)
            return give(n == "not" ? a[0].type : kBool, n == "not" ? "(!" + a[0].text + ")" : list(n));
        if (!options_.vertex && (es3_ || extension("GL_OES_standard_derivatives")) && count == 1 && isFloat(0) && (n == "dFdx" || n == "dFdy" || n == "fwidth"))
            return give(a[0].type, list(n == "dFdx" ? "ddx" : n == "dFdy" ? "ddy" : "fwidth"));
        if (es3_) {
            if ((n == "isnan" || n == "isinf") && count == 1 && isFloat(0)) {
                out_.ieee = true;
                return give(make(Base::Bool, a[0].type.rows), list(n));
            }
            if (n == "modf" && count == 2 && isFloat(0) && same(0, 1) && a[1].lvalue) {
                changes(a[1]);
                const std::string whole = kept(a[0].type, "0"), part = kept(a[0].type, "modf(" + a[0].text + ", " + whole + ")");
                if (a[1].base)
                    store(a[1], whole);
                else
                    pre_ += a[1].text + " = " + whole + ";\n";
                return give(a[0].type, part);
            }
            const auto cast = [&](const char* from, Base in, Base outBase, const char* f) {
                if (n != from || count != 1 || a[0].type.base != in || !a[0].type.plain() || a[0].type.cols != 1)
                    return false;
                return give(make(outBase, a[0].type.rows), list(f));
            };
            if (cast("floatBitsToInt", Base::Float, Base::Int, "asint") || cast("floatBitsToUint", Base::Float, Base::UInt, "asuint") ||
                cast("intBitsToFloat", Base::Int, Base::Float, "asfloat") || cast("uintBitsToFloat", Base::UInt, Base::Float, "asfloat"))
                return true;
            for (const char* p : {"Snorm2x16", "Unorm2x16", "Half2x16"}) {
                if (n == std::string("pack") + p && count == 1 && a[0].type == make(Base::Float, 2)) {
                    helpers_.insert("_pack");
                    return give(kUInt, list("_" + n));
                }
                if (n == std::string("unpack") + p && count == 1 && a[0].type == kUInt) {
                    helpers_.insert("_pack");
                    return give(make(Base::Float, 2), list("_" + n));
                }
            }
        }
        if (count >= 2 && a[0].type.base == Base::Sampler && !a[0].type.array)
            return texture(n, a, r);
        return false;
    }

    bool texture(const std::string& n, const std::vector<Expr>& a, Expr& r)
    {
        const SamplerType& s = samplerType(a[0].type);
        const std::string t = a[0].text, state = a[0].state;
        const int dimensions = s.coordinates;
        const bool cube = std::strstr(s.name, "Cube") != nullptr, layers = std::strstr(s.name, "Array") != nullptr;
        const auto vec = [](int k) { return make(Base::Float, k); };
        r.type = make(s.result, s.shadow ? 1 : 4);
        std::size_t next = 1;

        // The coordinates, by the kind of the call.
        std::string name = n;
        bool lod = false, grad = false, proj = false, offset = false, fetch = false;
        if (!es3_) {
            const bool ext = name.size() > 3 && name.compare(name.size() - 3, 3, "EXT") == 0;
            if (ext)
                name.resize(name.size() - 3);
            const std::string base = cube ? "textureCube" : "texture2D";
            if (name.compare(0, base.size(), base) != 0)
                return false;
            const std::string rest = name.substr(base.size());
            if (rest == "Lod") lod = true;
            else if (rest == "Grad" && ext) grad = true;
            else if (rest == "Proj" && !cube) proj = true;
            else if (rest == "ProjLod" && !cube) proj = lod = true;
            else if (rest == "ProjGrad" && !cube && ext) proj = grad = true;
            else if (!rest.empty()) return false;
            if (ext && ((!lod && !grad) || !extension("GL_EXT_shader_texture_lod")))
                return false;
            if (lod && !ext && !options_.vertex)
                return false;
        } else {
            out_.fetches = out_.fetches || n == "textureSize" || n.compare(0, 10, "texelFetch") == 0;
            if (n == "textureSize") {
                if (a.size() < 2 || a[1].type != kInt)
                    return false;
                r.type = make(Base::Int, cube ? 2 : dimensions);
                const std::string f = std::string("_textureSize") + std::to_string(a[0].type.sampler);
                const std::string h = hlslName(r.type), parts = r.type.rows == 2 ? "x, y" : "x, y, z";
                made_[f] = h + " " + f + "(" + s.texture + " t, int l) { uint " + parts + ", n; t.GetDimensions(uint(l), " + parts + ", n); return " + h + "(" + parts + "); }\n";
                helpers_.insert(f);
                r.text = f + "(" + t + ", " + a[1].text + ")";
                return true;
            }
            if (n == "texelFetch" || n == "texelFetchOffset") {
                fetch = true;
                offset = n.size() > 10;
                if (cube || s.shadow || a.size() != (offset ? 4u : 3u) || a[1].type != make(Base::Int, dimensions) || a[2].type != kInt)
                    return false;
                r.text = t + ".Load(" + hlslName(make(Base::Int, dimensions + 1)) + "(" + a[1].text + ", " + a[2].text + ")" + (offset ? ", " + a[3].text : "") + ")";
                return true;
            }
            if (name.compare(0, 7, "texture") != 0)
                return false;
            std::string rest = name.substr(7);
            const auto eat = [&rest](const char* word) {
                const std::size_t k = std::strlen(word);
                if (rest.compare(0, k, word) != 0)
                    return false;
                rest.erase(0, k);
                return true;
            };
            proj = eat("Proj");
            lod = eat("Lod");
            grad = !lod && eat("Grad");
            offset = eat("Offset");
            if (!rest.empty() || (proj && (cube || layers)) || (offset && cube))
                return false;
        }
        std::string uv, reference;
        const Type given = a[1].type;
        if (given.base != Base::Float || !given.plain() || given.cols != 1)
            return false;
        const char* const kParts = "xyzw";
        if (proj) {
            const bool shadow = s.shadow;
            if (!(given.rows == 4 || (given.rows == dimensions + 1 && !shadow)))
                return false;
            const std::string w = "(" + a[1].text + ")." + std::string(1, kParts[given.rows - 1]);
            uv = "((" + a[1].text + ")." + std::string(kParts, std::size_t(dimensions)) + " / " + w + ")";
            if (shadow)
                reference = "((" + a[1].text + ").z / " + w + ")";
        } else if (s.shadow) {
            if (given.rows != dimensions + 1)
                return false;
            uv = "(" + a[1].text + ")." + std::string(kParts, std::size_t(dimensions));
            reference = "(" + a[1].text + ")." + std::string(1, kParts[dimensions]);
        } else {
            if (given != vec(dimensions))
                return false;
            uv = a[1].text;
        }
        if (layers)
            uv = "float3((" + uv + ").xy, round((" + uv + ").z))";
        next = 2;
        std::string level, dx, dy, bias, off;
        if (lod) {
            if (next >= a.size() || a[next].type != kFloat)
                return false;
            level = a[next++].text;
        }
        if (grad) {
            const Type want = vec(cube ? 3 : layers ? 2 : dimensions);
            if (next + 1 >= a.size() || a[next].type != want || a[next + 1].type != want)
                return false;
            dx = a[next++].text;
            dy = a[next++].text;
        }
        if (offset) {
            if (next >= a.size() || a[next].type != make(Base::Int, layers ? 2 : dimensions))
                return false;
            off = ", " + a[next++].text;
        }
        if (next < a.size() && !lod && !grad) {
            if (options_.vertex || a[next].type != kFloat)
                return false;
            bias = a[next++].text;
        }
        if (next != a.size())
            return false;
        // (The vertex stage has no derivatives: the first level. A loop with a limit that the shader computes has none
        // either: _SAMPLE is SampleLevel then, see the second try of the compiler.)
        if (s.shadow) {
            // (A comparison with another level than the first is rare; HLSL 5.0 has none.)
            const bool first = options_.vertex || lod || grad;
            r.text = t + (first ? ".SampleCmpLevelZero(" : "._SAMPLE_CMP(") + state + ", " + uv + ", " + reference + off + ")";
            return true;
        }
        if (s.result != Base::Float) {
            // Integers have no filter: the nearest texel.
            if (cube)
                error(n, "an integer cube is not supported");
            const std::string f = "_fetch" + std::to_string(a[0].type.sampler);
            const std::string d = layers ? "x, y, z" : dimensions == 2 ? "x, y" : "x, y, z";
            const std::string size = layers ? "float2(x, y)" : dimensions == 2 ? "float2(x, y)" : "float3(x, y, z)";
            const std::string at = layers ? "int4(int2(floor(u.xy * s)) & 0x7FFFFFFF, int(u.z), 0)" : dimensions == 2 ? "int3(clamp(int2(floor(u * s)), 0, int2(s) - 1), 0)" : "int4(clamp(int3(floor(u * s)), 0, int3(s) - 1), 0)";
            made_[f] = hlslName(r.type) + " " + f + "(" + s.texture + " t, " + hlslName(vec(dimensions)) + " u) { uint " + d + ", n; t.GetDimensions(0, " + d + ", n); " +
                       hlslName(vec(layers ? 2 : dimensions)) + " s = " + size + "; return t.Load(" + at + "); }\n";
            helpers_.insert(f);
            r.text = f + "(" + t + ", " + uv + ")";
            return true;
        }
        if (grad)
            r.text = t + ".SampleGrad(" + state + ", " + uv + ", " + dx + ", " + dy + off + ")";
        else if (lod || options_.vertex)
            r.text = t + ".SampleLevel(" + state + ", " + uv + ", " + (lod ? level : "0.0") + off + ")";
        else if (!bias.empty())
            r.text = t + "._SAMPLE_BIAS(" + state + ", " + uv + ", " + bias + off + ")";
        else
            r.text = t + (off.empty() ? "._SAMPLE(" : "._SAMPLE_OFFSET(") + state + ", " + uv + off + ")";
        return true;
    }

    struct Scope
    {
        std::map<std::string, Symbol> variables;
        std::map<std::string, const Struct*> structs;
        bool floats = false;  ///< it has a "precision ... float"
        std::set<unsigned> samplers;  ///< those with a precision
    };

    std::vector<Token> tokens_;
    std::size_t at_ = 0;
    const ShaderOptions& options_;
    ShaderCode& out_;
    bool es3_;
    std::vector<Scope> scopes_;
    std::vector<std::unique_ptr<Struct>> structs_;
    std::map<std::string, std::vector<std::unique_ptr<Function>>> functions_;
    std::vector<std::unique_ptr<ShaderVariable>> inputs_, outputs_;
    std::vector<std::unique_ptr<Uniform>> uniforms_;
    std::vector<std::unique_ptr<ShaderBlock>> blocks_;
    std::vector<std::unique_ptr<std::vector<Field>>> blockFields_;
    std::set<std::string> helpers_;
    std::map<std::string, std::string> made_;
    std::string structText_, code_, pre_;
    Layout layout_;
    Function* current_ = nullptr;
    bool returned_ = false, defaultRowMajor_ = false;
    bool precise_ = false;  ///< a precision was read, for the type that comes
    bool step_ = false;     ///< in the third part of a for
    std::set<std::string> sampling_;  ///< the functions that have a second form, see firstLevels()
    bool leaves_ = false;             ///< the loop has an end that depends on what it computes
    std::set<std::string> compared_;  ///< see same()
    std::string result_;              ///< the parameter for the array that the function returns
    std::string* hoist_ = nullptr;    ///< in a switch: its declarations, which all its cases see
    std::size_t hoistDepth_ = 0;
    std::map<std::string, std::string> samplers_;  ///< the samplers in uniform structs: from the name for the page to that in HLSL
    int names_ = 0, depth_ = 0, loops_ = 0, switches_ = 0;
};

/// How many registers (attribute or varying locations) a variable has.
int registersOf(const ShaderVariable& v)
{
    int cols = 1;
    if (v.type == 0x8B5A || v.type == 0x8B65 || v.type == 0x8B66) cols = 2;
    if (v.type == 0x8B67 || v.type == 0x8B5B || v.type == 0x8B68) cols = 3;
    if (v.type == 0x8B69 || v.type == 0x8B6A || v.type == 0x8B5C) cols = 4;
    return cols * v.size;
}

/// The packing of appendix A of GLSL ES 1.00: do the variables have a place in `rows` rows of four numbers?
bool packs(const std::vector<ShaderVariable>& variables, int rows)
{
    int wide = 0, three = 0;
    std::vector<int> two, one;
    for (const ShaderVariable& v : variables) {
        if (!v.used)
            continue;
        const int n = registersOf(v);
        switch (v.type) {
        case 0x8B51: case 0x8B54: case 0x8B58: case 0x8DC7: case 0x8B5B: case 0x8B65: case 0x8B6A: three += n; break;
        case 0x8B50: case 0x8B53: case 0x8B57: case 0x8DC6: two.push_back(n); break;
        case 0x1406: case 0x1404: case 0x1405: case 0x8B56: one.push_back(n); break;
        default: wide += n; break;
        }
    }
    int left[4] = {rows - wide - three, rows - wide - three, rows - wide - three, rows - wide};
    if (left[0] < 0)
        return false;
    std::sort(two.rbegin(), two.rend());
    std::sort(one.rbegin(), one.rend());
    for (const int n : two) {
        const int at = left[0] >= n ? 0 : 2;
        if (std::min(left[at], left[at + 1]) < n)
            return false;
        left[at] -= n, left[at + 1] -= n;
    }
    for (const int n : one) {
        int* best = nullptr;
        for (int& l : left)
            if (l >= n && (!best || l < *best))
                best = &l;
        if (!best)
            return false;
        *best -= n;
    }
    return true;
}

const char kDriver[] =
    "#pragma pack_matrix(row_major)\n"
    "#ifdef _NO_GRADIENTS\n"
    "#define _SAMPLE(s, u) SampleLevel(s, u, 0.0)\n"
    "#define _SAMPLE_OFFSET(s, u, o) SampleLevel(s, u, 0.0, o)\n"
    "#define _SAMPLE_BIAS(s, u, b) SampleLevel(s, u, 0.0)\n"
    "#define _SAMPLE_CMP SampleCmpLevelZero\n"
    "#else\n"
    "#define _SAMPLE Sample\n"
    "#define _SAMPLE_OFFSET Sample\n"
    "#define _SAMPLE_BIAS SampleBias\n"
    "#define _SAMPLE_CMP SampleCmp\n"
    "#endif\n"
    "#define _FIRST(s, u) SampleLevel(s, u, 0.0)\n"
    "#define _FIRST_OFFSET(s, u, o) SampleLevel(s, u, 0.0, o)\n"
    "#define _FIRST_BIAS(s, u, b) SampleLevel(s, u, 0.0)\n"
    "#define _FIRST_CMP SampleCmpLevelZero\n"
    "cbuffer _Driver : register(b13) { float4 _driverView; float4 _driverDepth; int _driverFirst; int3 _driverRest; };\n";

/// The buffers, the textures and the code of a stage, without its entry point.
std::string stageText(const ShaderCode& code, LinkedShaders& out, int stage)
{
    std::string s = kDriver + code.structs;
    if (!code.uniformText.empty())
        s += "cbuffer _Uniforms : register(b0) {\n" + code.uniformText + "};\n";
    int slot = 1;
    for (const ShaderBlock& b : code.blocks) {
        s += "cbuffer " + b.hlsl + " : register(b" + std::to_string(slot) + ") {\n" + b.text + "};\n";
        if (b.used)
            out.blockSlot[stage][b.name] = slot;
        if (++slot > 12)
            throw Failure{"too many uniform blocks\n"};
    }
    int& textures = out.samplerSlots[stage];
    for (const ShaderVariable& v : code.samplers) {
        const std::string at = std::to_string(textures), array = v.array ? "[" + std::to_string(v.size) + "]" : std::string();
        const bool shadow = v.type == 0x8B62 || v.type == 0x8DC5 || v.type == 0x8DC4;
        s += v.hlslType + " " + v.hlsl + array + " : register(t" + at + ");\n";
        s += std::string(shadow ? "SamplerComparisonState " : "SamplerState ") + v.hlsl + "_state" + array + " : register(s" + at + ");\n";
        out.samplerSlot[stage][v.name] = textures;
        textures += v.size;
        if (textures > kMaxSamplers)
            throw Failure{"too many samplers in a shader\n"};
    }
    return s;
}

}  // namespace

ShaderCode translateShader(const std::string& source, const ShaderOptions& options)
{
    ShaderCode out;
    out.vertex = options.vertex;
    try {
        Preprocessor preprocessor(options, out.version);
        std::vector<Token> tokens = preprocessor.run(source);
        ShaderOptions used = options;
        used.extensions.assign(preprocessor.enabled().begin(), preprocessor.enabled().end());
        Parser(std::move(tokens), used, out).run();
        out.broadcast = out.version == 100 && preprocessor.enabled().count("GL_EXT_draw_buffers") != 0;
        out.ok = true;
    } catch (const Failure& f) {
        out.log = f.message;
    }
    return out;
}

LinkedShaders linkShaders(const ShaderCode& vertex, const ShaderCode& fragment, const std::map<std::string, int>& bound, const std::vector<std::string>& feedback)
{
    LinkedShaders out;
    try {
        if (vertex.version != fragment.version)
            throw Failure{"the versions of the shaders are not the same\n"};
        // Uniforms with one name must be the same in both shaders.
        for (const ShaderVariable& a : vertex.uniforms)
            for (const ShaderVariable& b : fragment.uniforms)
                if (a.name == b.name && (a.type != b.type || a.size != b.size))
                    throw Failure{"the types of the uniform '" + a.name + "' are not the same\n"};
        for (const ShaderBlock& a : vertex.blocks)
            for (const ShaderBlock& b : fragment.blocks)
                if (a.name == b.name && a.text != b.text)
                    throw Failure{"the uniform blocks '" + a.name + "' are not the same\n"};

        // The attributes: those with a place first.
        bool taken[kMaxAttributes] = {};
        std::string vertexIn, loads;
        for (const bool placed : {true, false})
            for (const ShaderVariable& v : vertex.inputs) {
                const auto given = bound.find(v.name);
                int at = v.location >= 0 ? v.location : given != bound.end() ? given->second : -1;
                if ((at >= 0) != placed || !v.used)
                    continue;
                const int n = registersOf(v);
                if (at < 0)
                    for (int i = 0; i + n <= kMaxAttributes && at < 0; ++i)
                        if (std::none_of(taken + i, taken + i + n, [](bool b) { return b; }))
                            at = i;
                if (at < 0 || at + n > kMaxAttributes)
                    throw Failure{"too many attributes\n"};
                for (int i = at; i < at + n; ++i) {
                    if (taken[i])
                        throw Failure{"two attributes have one location\n"};
                    taken[i] = true;
                }
                out.attributes.push_back({v.name, v.type, at, n});
                std::string one = v.hlslType;
                if (const std::size_t x = one.find('x'); x != std::string::npos)
                    one = "float" + one.substr(x + 1);
                for (int i = 0; i < n; ++i) {
                    const std::string id = v.name + "_" + std::to_string(i);
                    vertexIn += " " + one + " a_" + id + " : A" + std::to_string(at + i) + ";\n";
                    loads += " " + v.hlsl + (n > 1 ? "[" + std::to_string(i) + "]" : "") + " = i.a_" + id + ";\n";
                }
            }

        // The uniforms and the varyings have a place in the rows of four numbers that the limits count.
        for (const ShaderCode* code : {&vertex, &fragment})
            if (!packs(code->uniforms, 1024))
                throw Failure{"too many uniforms\n"};

        // The varyings, in the order of the vertex shader. Both stages have the same struct.
        std::string between, writes, reads, pass;
        int registers = 0;
        for (const ShaderVariable& f : fragment.inputs) {
            const auto v = std::find_if(vertex.outputs.begin(), vertex.outputs.end(), [&](const ShaderVariable& o) { return o.name == f.name; });
            if (v == vertex.outputs.end()) {
                if (f.used)
                    throw Failure{"the vertex shader has no varying '" + f.name + "'\n"};
                continue;
            }
            if (v->type != f.type || v->size != f.size)
                throw Failure{"the types of the varying '" + f.name + "' are not the same\n"};
            if (f.invariant && !v->invariant && vertex.version == 100)
                throw Failure{"the varying '" + f.name + "' is invariant in one shader only\n"};
            if (!f.used)
                continue;
            const std::string array = f.array ? "[" + std::to_string(f.size) + "]" : std::string(), id = "v" + std::to_string(registers);
            between += std::string(f.flat ? " nointerpolation " : " ") + f.hlslType + " " + id + array + " : V" + std::to_string(registers) + ";\n";
            writes += " o." + id + " = " + v->hlsl + ";\n";
            reads += " " + f.hlsl + " = i." + id + ";\n";
            registers += registersOf(f);
        }
        if (registers > kMaxVaryings)
            throw Failure{"too many varyings\n"};
        const bool pointCoord = fragment.builtins.count("gl_PointCoord") != 0;
        const std::string link = "struct _Link {\n float4 p : SV_Position;\n" + between + (pointCoord ? " float2 c : POINT;\n" : "") + "};\n";
        const std::string linkVertex = "struct _Vertex {\n _Link l;\n float s : SIZE;\n};\n";

        const auto entry = [&](bool points) {
            return std::string("static float4 gl_Position = float4(0, 0, 0, 0); static float gl_PointSize = 1.0; static int gl_VertexID = 0, gl_InstanceID = 0;\n") + "\x01" + link +
                   linkVertex + "struct _Input {\n" + vertexIn + " uint v : SV_VertexID;\n uint n : SV_InstanceID;\n};\n" + (points ? "_Vertex" : "_Vertex") +
                   " main(_Input i) {\n gl_VertexID = int(i.v) + _driverFirst;\n gl_InstanceID = int(i.n);\n" + loads +
                   " _main();\n _Link o = (_Link)0;\n"
                   " o.p = float4(gl_Position.x, -gl_Position.y, (gl_Position.z + gl_Position.w) * 0.5, gl_Position.w);\n" +
                   writes + " _Vertex r;\n r.l = o;\n r.s = gl_PointSize;\n return r;\n}\n";
        };
        const std::string vertexEntry = entry(false);
        const std::size_t cut = vertexEntry.find('\x01');
        const std::string vertexStage = stageText(vertex, out, 0);
        out.vertex = vertexStage + vertexEntry.substr(0, cut) + vertex.body + vertexEntry.substr(cut + 1);

        if (!feedback.empty()) {
            // Transform feedback: a vertex shader of its own, whose results are the numbers for the buffers.
            std::string members, copies;
            int index = 0;
            for (const std::string& name : feedback) {
                LinkedShaders::Feedback f;
                f.name = name;
                std::string from = name, type = "float4";
                f.type = 0x8B52;
                if (name == "gl_PointSize") {
                    type = "float", f.type = 0x1406;
                } else if (name != "gl_Position") {
                    const auto v = std::find_if(vertex.outputs.begin(), vertex.outputs.end(), [&](const ShaderVariable& o) { return o.name == name; });
                    if (v == vertex.outputs.end())
                        throw Failure{"the vertex shader has no varying '" + name + "' for the transform feedback\n"};
                    from = v->hlsl, type = v->hlslType, f.type = v->type, f.size = v->size;
                    f.array = v->array;
                }
                if (std::any_of(out.feedback.begin(), out.feedback.end(), [&](const LinkedShaders::Feedback& o) { return o.name == name; }))
                    throw Failure{"the transform feedback has '" + name + "' two times\n"};
                int columns = 1;
                if (const std::size_t x = type.find('x'); x != std::string::npos)
                    columns = type[x - 1] - '0', type = "float" + type.substr(x + 1);
                const int rows = std::isdigit(static_cast<unsigned char>(type.back())) ? type.back() - '0' : 1;
                for (int i = 0; i < f.size; ++i)
                    for (int c = 0; c < columns; ++c, ++index) {
                        const std::string id = "f" + std::to_string(index);
                        members += " " + type + " " + id + " : F" + std::to_string(index) + ";\n";
                        copies += " o." + id + " = " + from + (f.array ? "[" + std::to_string(i) + "]" : "") + (columns > 1 ? "[" + std::to_string(c) + "]" : "") + ";\n";
                        out.feedbackParts.push_back(rows);
                        f.components += rows;
                    }
                out.feedback.push_back(f);
            }
            out.feedbackVertex = vertexStage + vertexEntry.substr(0, cut) + vertex.body + "struct _Input {\n" + vertexIn + " uint v : SV_VertexID;\n uint n : SV_InstanceID;\n};\nstruct _Feedback {\n" +
                                 members + "};\n_Feedback main(_Input i) {\n gl_VertexID = int(i.v) + _driverFirst;\n gl_InstanceID = int(i.n);\n" + loads +
                                 " _main();\n _Feedback o = (_Feedback)0;\n" + copies + " return o;\n}\n";
        }

        out.geometry = kDriver + link + linkVertex +
                       "[maxvertexcount(4)] void main(point _Vertex i[1], inout TriangleStream<_Link> o) {\n _Link v = i[0].l;\n"
                       " float2 h = clamp(i[0].s, 0.0, 1024.0) * _driverView.xy * i[0].l.p.w;\n"
                       " [unroll] for (int k = 0; k < 4; ++k) {\n  float2 c = float2(k & 1, k >> 1);\n"
                       "  v.p = i[0].l.p + float4((c * 2.0 - 1.0) * h, 0.0, 0.0);\n" +
                       (pointCoord ? "  v.c = c;\n" : "") + "  o.Append(v);\n }\n}\n";

        // The colors.
        std::string results, copies;
        const auto color = [&](const std::string& type, int location, const std::string& from) {
            results += " " + type + " c" + std::to_string(location) + " : SV_Target" + std::to_string(location) + ";\n";
            copies += " o.c" + std::to_string(location) + " = " + from + ";\n";
        };
        std::string pixelGlobals = "static float4 gl_FragCoord = float4(0, 0, 0, 0); static bool gl_FrontFacing = true; static float2 gl_PointCoord = float2(0, 0);\n";
        const auto uses = [&](const char* name) { return fragment.builtins.count(name) != 0; };
        if (uses("gl_FragColor") && uses("gl_FragData"))
            throw Failure{"the shader writes gl_FragColor and gl_FragData\n"};
        if (uses("gl_FragColor")) {
            pixelGlobals += "static float4 gl_FragColor = float4(0, 0, 0, 0);\n";
            for (int i = 0; i < (fragment.broadcast ? 8 : 1); ++i) {
                color("float4", i, "gl_FragColor");
                out.outputType[i] = 0x8B52;
            }
        }
        if (uses("gl_FragData")) {
            pixelGlobals += "static float4 gl_FragData[8] = { (float4)0, (float4)0, (float4)0, (float4)0, (float4)0, (float4)0, (float4)0, (float4)0 };\n";
            for (int i = 0; i < 8; ++i) {
                color("float4", i, "gl_FragData[" + std::to_string(i) + "]");
                out.outputType[i] = 0x8B52;
            }
        }
        if (uses("gl_FragDepth")) {
            pixelGlobals += "static float gl_FragDepth = 0.0;\n";
            results += " float d : SV_Depth;\n";
            copies += " o.d = saturate(gl_FragDepth);\n";
        }
        std::set<int> locations;
        for (const ShaderVariable& v : fragment.outputs) {
            if (v.location < 0 && fragment.outputs.size() > 1)
                throw Failure{"the output '" + v.name + "' has no location\n"};
            const int first = std::max(v.location, 0);
            out.outputLocation[v.name] = first;
            for (int i = 0; i < v.size; ++i) {
                if (first + i >= 8 || !locations.insert(first + i).second)
                    throw Failure{"the location of the output '" + v.name + "' is not valid\n"};
                color(v.hlslType, first + i, v.hlsl + (v.array ? "[" + std::to_string(i) + "]" : ""));
                out.outputType[first + i] = v.type;
            }
        }
        out.pixel = stageText(fragment, out, 1) + pixelGlobals + fragment.body + link + (results.empty() ? "" : "struct _Output {\n" + results + "};\n") +
                    (results.empty() ? "void" : "_Output") + " main(_Link i" + (uses("gl_FrontFacing") ? ", bool front : SV_IsFrontFace" : "") + ") {\n" +
                    " gl_FragCoord = float4(i.p.xyz, 1.0 / i.p.w);\n" + (uses("gl_FrontFacing") ? " gl_FrontFacing = front;\n" : "") +
                    (pointCoord ? " gl_PointCoord = i.c;\n" : "") + reads + " _main();\n" +
                    (results.empty() ? "" : " _Output o;\n" + copies + " return o;\n") + "}\n";
        out.ok = true;
    } catch (const Failure& f) {
        out = LinkedShaders();
        out.log = f.message;
    }
    return out;
}

}  // namespace webkit::webgl
