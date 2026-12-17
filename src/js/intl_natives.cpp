// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Intl on the system's ICU (intl_icu.hpp), for intl.js, which does the options and the locale negotiation of
// ECMA-402 and calls these with tags and ICU skeletons. A formatter is a native object (a handle) that owns its ICU
// object. "Fields" are a flat array [category, field, begin, end, ...] of the positions ICU reports in a result.
//   available() -> whether ICU loaded; version()
//   canonicalize(tag) -> the canonical tag or undefined; likely(tag, maximize) -> the tag with likely subtags added or
//     removed; locales(collator) -> the tags ICU has data for
//   keywordValues(key, tag, common) -> the values of "ca" or "co" in the locale's order (only the common ones); numberingSystem(tag) -> its default;
//     hourCycle(tag) -> "h11".."h24"; weekInfo(tag) -> [firstDay, minimalDays, weekend days...]; rtl(tag) -> bool;
//     regionZones(region) -> the zones of a region; supportedValues(key) -> every value ICU has for an Intl key
//   zone(name) -> the zone's ID in ICU's letter case, or undefined; canonicalZone(id); hostZone(); ianaZone(id) -> the
//     IANA name (ICU 74 and later)
//   bestPattern(tag, skeleton), stylePattern(tag, dateStyle, timeStyle, zone), skeleton(pattern)
//   dtf(tag, pattern, zone) -> handle; dtfFormat(h, time, parts) -> text, or [text, fields] when parts is true
//   dtfRange(h, tag, skeleton, zone, x, y) -> [text, fields], or undefined when the two show the same
//   nf(tag, skeleton) -> handle; nfFormat(h, number or decimal string, parts); nfRange(h, tag, skeleton, x, y, parts)
//   pr(tag, type, skeleton) -> handle; prSelect(h, x); prRange(h, tag, skeleton, x, y); prCategories(h)
//   coll(tag, strength, caseFirst, numeric, shifted) -> handle; collCompare(h, a, b)
//   rtf(tag, style) -> handle; rtfFormat(h, value, unit, always numeric, parts)
//   lf(tag, type, width) -> handle; lfFormat(h, strings, parts)
//   segment(tag, granularity, text) -> [boundaries, rule statuses]
//   dn(tag, style, dialect) -> handle; dnOf(h, tag, kind, style, code) -> the name or undefined
//   upper(text, tag), lower(text, tag), normalize(text, form), currencyDigits(code)
// This file and intl.js come from pechka (src/native/natives_intl.cpp, js/web/intl.js).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "js/intl_icu.hpp"
#include "script/context.hpp"

namespace webkit {

namespace icu {

namespace {

Api load()
{
    Api a;
#if defined(_WIN32)
    const HMODULE dll = ::LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll)
        return a;
    const auto find = [dll](const char* name) { return reinterpret_cast<void*>(::GetProcAddress(dll, name)); };
#else
#if defined(__APPLE__)
    void* uc = ::dlopen("/usr/lib/libicucore.dylib", RTLD_LAZY | RTLD_LOCAL);
    void* i18n = uc;
    const std::string suffix;
#else
    // The libraries carry their major version in the file name and, unless ICU was built without renaming, in each
    // symbol (ucol_open_74).
    void* uc = nullptr;
    void* i18n = nullptr;
    std::string suffix;
    for (int major = 99; major >= 60 && !i18n; --major) {
        const std::string v = std::to_string(major);
        uc = ::dlopen(("libicuuc.so." + v).c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!uc)
            continue;
        i18n = ::dlopen(("libicui18n.so." + v).c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!i18n) {
            ::dlclose(uc);
            uc = nullptr;
            continue;
        }
        suffix = "_" + v;
    }
#endif
    if (!uc || !i18n)
        return a;
    const auto find = [uc, i18n, &suffix](const char* name) {
        for (void* lib : {i18n, uc}) {
            if (void* f = ::dlsym(lib, (name + suffix).c_str()))
                return f;
            if (void* f = ::dlsym(lib, name))
                return f;
        }
        return static_cast<void*>(nullptr);
    };
#endif
    bool all = true;
#define PECHKA_ICU_LOAD(ret, name, params) \
    a.name = reinterpret_cast<ret(*) params>(find(#name)); \
    all = all && a.name != nullptr;
    PECHKA_ICU_FUNCTIONS(PECHKA_ICU_LOAD)
#undef PECHKA_ICU_LOAD
#define PECHKA_ICU_LOAD_OPTIONAL(ret, name, params) a.name = reinterpret_cast<ret(*) params>(find(#name));
    PECHKA_ICU_OPTIONAL(PECHKA_ICU_LOAD_OPTIONAL)
#undef PECHKA_ICU_LOAD_OPTIONAL
    if (!all)
        return Api();
#if defined(_WIN32)
    // ICU's default locale is the user's locale. icu.dll of Windows adds the user's settings to it (en_US@calendar=...;
    // hours=h12;...) at the first call that needs it, which takes about 7 ms. The natives do not use them.
    wchar_t user[LOCALE_NAME_MAX_LENGTH];
    if (const int n = ::GetUserDefaultLocaleName(user, LOCALE_NAME_MAX_LENGTH); n > 1) {
        const std::string tag(user, user + n - 1);  // ("de-DE_phoneb": the tag ends at the sort order)
        char id[160] = {};
        std::int32_t parsed = 0;
        UErrorCode st = U_ZERO_ERROR;
        a.uloc_forLanguageTag(tag.c_str(), id, std::int32_t(sizeof id - 1), &parsed, &st);
        if (!failed(st) && id[0])
            a.uloc_setDefault(id, &st);
    }
#endif
    std::uint8_t v[4] = {};
    a.u_getVersion(v);
    a.version = std::to_string(v[0]) + "." + std::to_string(v[1]);
    a.loaded = v[0] >= 68;
    return a;
}

}  // namespace

const Api& api()
{
    static const Api functions = load();
    return functions;
}

}  // namespace icu

namespace {

using namespace icu;
using script::CallInfo;
using script::ErrorCode;
using script::Value;

#define ICU(name) api().name

/// The text an ICU function writes into a buffer of UTF-16 units: f(buffer, capacity, &status) returns the length.
template <class F>
std::u16string units16(F&& f, UErrorCode* out = nullptr)
{
    std::u16string s(64, u'\0');
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t n = f(reinterpret_cast<UChar*>(s.data()), std::int32_t(s.size()), &status);
    if (status == U_BUFFER_OVERFLOW_ERROR || n > std::int32_t(s.size())) {
        s.assign(std::size_t(n) + 1, u'\0');
        status = U_ZERO_ERROR;
        n = f(reinterpret_cast<UChar*>(s.data()), std::int32_t(s.size()), &status);
    }
    if (out)
        *out = status;
    if (failed(status))
        return std::u16string();
    s.resize(std::size_t(n));
    return s;
}

template <class F>
std::string chars(F&& f, UErrorCode* out = nullptr)
{
    std::string s(96, '\0');
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t n = f(s.data(), std::int32_t(s.size()), &status);
    if (status == U_BUFFER_OVERFLOW_ERROR || status == U_STRING_NOT_TERMINATED_WARNING || n >= std::int32_t(s.size())) {
        s.assign(std::size_t(n) + 1, '\0');
        status = U_ZERO_ERROR;
        n = f(s.data(), std::int32_t(s.size()), &status);
    }
    if (out)
        *out = status;
    if (failed(status))
        return std::string();
    s.resize(std::size_t(n));
    return s;
}

Value str16(script::Context& ctx, std::u16string_view s)
{
    return ctx.strFill(s.size(), [s](char16_t* out) {
        if (!s.empty())
            std::memcpy(out, s.data(), s.size() * sizeof(char16_t));
    });
}

std::u16string toU16(std::string_view ascii)
{
    return std::u16string(ascii.begin(), ascii.end());
}

std::string toAscii(std::u16string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (const char16_t c : s)
        out += c < 128 ? char(c) : '?';
    return out;
}

const UChar* p16(std::u16string_view s)
{
    return reinterpret_cast<const UChar*>(s.data());
}

/// ICU's locale ID ("de_DE@collation=phonebook") of a BCP 47 tag.
std::string localeId(const std::string& tag)
{
    std::int32_t parsed = 0;
    return chars([&](char* b, std::int32_t n, UErrorCode* st) { return ICU(uloc_forLanguageTag)(tag.c_str(), b, n, &parsed, st); });
}

std::string languageTag(const std::string& id)
{
    return chars([&](char* b, std::int32_t n, UErrorCode* st) { return ICU(uloc_toLanguageTag)(id.c_str(), b, n, 1, st); });
}

/// The tag of an id from ICU's list of locales. The plain ids (de, de_DE, zh_Hans_CN, es_419) need only their
/// underscores changed; ICU makes the others (en_US_POSIX). (The list has no deprecated codes.)
std::string availableTag(const std::string& id)
{
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::size_t i = 0;
    while (i < id.size() && lower(id[i]))
        ++i;
    bool plain = i == 2 || i == 3;
    if (plain && i + 5 <= id.size() && id[i] == '_' && upper(id[i + 1]) && lower(id[i + 2]) && lower(id[i + 3]) && lower(id[i + 4])
        && (i + 5 == id.size() || id[i + 5] == '_'))
        i += 5;
    if (plain && i < id.size()) {
        const std::size_t rest = id.size() - i;
        plain = id[i] == '_' && ((rest == 3 && upper(id[i + 1]) && upper(id[i + 2]))
                                 || (rest == 4 && digit(id[i + 1]) && digit(id[i + 2]) && digit(id[i + 3])));
    }
    if (!plain)
        return languageTag(id);
    std::string tag = id;
    std::replace(tag.begin(), tag.end(), '_', '-');
    return tag;
}

/// The BCP 47 type of a calendar or collation value from ICU. Most are BCP 47 already. (uloc_toUnicodeLocaleType
/// costs a one-time load of ICU's keyword tables, some milliseconds.)
std::string bcpType(const char* key, const std::string& value)
{
    static const char* const renamed[][3] = {
        {"ca", "gregorian", "gregory"}, {"ca", "ethiopic-amete-alem", "ethioaa"}, {"co", "phonebook", "phonebk"},
        {"co", "dictionary", "dict"},   {"co", "traditional", "trad"},          {"co", "gb2312han", "gb2312"},
        {"co", "private-unihan", "unihan"},
    };
    for (const auto& row : renamed)
        if (std::strcmp(key, row[0]) == 0 && value == row[1])
            return row[2];
    return value;
}

std::vector<std::string> strings(UEnumeration* e)
{
    std::vector<std::string> out;
    if (!e)
        return out;
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t n = 0;
    while (const char* s = ICU(uenum_next)(e, &n, &st)) {
        if (failed(st))
            break;
        out.emplace_back(s, std::size_t(n));
    }
    ICU(uenum_close)(e);
    return out;
}

std::vector<std::u16string> strings16(UEnumeration* e)
{
    std::vector<std::u16string> out;
    if (!e)
        return out;
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t n = 0;
    while (const UChar* s = ICU(uenum_unext)(e, &n, &st)) {
        if (failed(st))
            break;
        out.emplace_back(reinterpret_cast<const char16_t*>(s), std::size_t(n));
    }
    ICU(uenum_close)(e);
    return out;
}

Value array(script::Context& ctx, const std::vector<std::string>& items)
{
    Value out = ctx.array(items.size());
    for (const auto& s : items)
        out.push(ctx.str(s));
    return out;
}

/// The positions of a formatted value: [category, field, begin, end, ...].
Value fields(script::Context& ctx, const UFormattedValue* value)
{
    Value out = ctx.array();
    UErrorCode st = U_ZERO_ERROR;
    UConstrainedFieldPosition* pos = ICU(ucfpos_open)(&st);
    if (failed(st))
        return out;
    while (ICU(ufmtval_nextPosition)(value, pos, &st) && !failed(st)) {
        std::int32_t begin = 0, end = 0;
        ICU(ucfpos_getIndexes)(pos, &begin, &end, &st);
        out.push(Value(double(ICU(ucfpos_getCategory)(pos, &st))));
        out.push(Value(double(ICU(ucfpos_getField)(pos, &st))));
        out.push(Value(double(begin)));
        out.push(Value(double(end)));
    }
    ICU(ucfpos_close)(pos);
    return out;
}

/// The text of a formatted value, or [text, fields] when parts is true.
Value result(script::Context& ctx, const UFormattedValue* value, bool parts)
{
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t n = 0;
    const UChar* s = ICU(ufmtval_getString)(value, &n, &st);
    if (failed(st))
        return Value::undefined();
    const Value text = str16(ctx, std::u16string_view(reinterpret_cast<const char16_t*>(s), std::size_t(n)));
    if (!parts)
        return text;
    Value out = ctx.array(2);
    out.push(text);
    out.push(fields(ctx, value));
    return out;
}

[[noreturn]] void fail(CallInfo& ci, UErrorCode st, const char* what)
{
    ci.fail(ErrorCode::RangeError, std::string(what) + " failed (ICU error " + std::to_string(st) + ")");
}

// ---- the handles ----

template <class T>
struct Handle
{
    static const char key;
};
template <class T>
const char Handle<T>::key = 0;

template <class T>
Value wrap(script::Context& ctx, T* p)
{
    return ctx.native(&Handle<T>::key, p, [](void* o) { delete static_cast<T*>(o); });
}

template <class T>
T& need(CallInfo& ci, std::size_t i)
{
    T* p = ci.arg(i).isObject() ? static_cast<T*>(ci.arg(i).nativeHandle(&Handle<T>::key)) : nullptr;
    if (!p)
        ci.fail(ErrorCode::TypeError, "not an Intl object of the kind this takes");
    return *p;
}

struct DateFormat
{
    UDateFormat* df = nullptr;
    UDateIntervalFormat* range = nullptr;
    ~DateFormat()
    {
        if (df)
            ICU(udat_close)(df);
        if (range)
            ICU(udtitvfmt_close)(range);
    }
};

struct NumberFormat
{
    UNumberFormatter* nf = nullptr;
    UFormattedNumber* result = nullptr;
    UNumberRangeFormatter* range = nullptr;
    UFormattedNumberRange* rangeResult = nullptr;
    ~NumberFormat()
    {
        if (nf)
            ICU(unumf_close)(nf);
        if (result)
            ICU(unumf_closeResult)(result);
        if (range)
            ICU(unumrf_close)(range);
        if (rangeResult)
            ICU(unumrf_closeResult)(rangeResult);
    }
};

struct PluralRules
{
    UPluralRules* rules = nullptr;
    NumberFormat number;
    ~PluralRules()
    {
        if (rules)
            ICU(uplrules_close)(rules);
    }
};

/// The category of a range from the categories of its two ends, for an ICU with no uplrules_selectForRange: CLDR's
/// plural ranges of the language, read as ICU reads them. A pair that the data does not give is "other", as in ICU.
std::u16string pluralRange(const std::string& language, std::u16string_view first, std::u16string_view second)
{
    std::u16string result = u"other";
    if (!ICU(ures_openDirect))
        return result;
    UErrorCode st = U_ZERO_ERROR;
    UResourceBundle* data = ICU(ures_openDirect)(nullptr, "pluralRanges", &st);
    UResourceBundle* locales = ICU(ures_getByKey)(data, "locales", nullptr, &st);
    std::int32_t n = 0;
    const UChar* set = ICU(ures_getStringByKey)(locales, language.c_str(), &n, &st);
    UResourceBundle* rules = ICU(ures_getByKey)(data, "rules", nullptr, &st);
    UResourceBundle* pairs = failed(st) ? nullptr : ICU(ures_getByKey)(rules, std::string(set, set + n).c_str(), nullptr, &st);
    const std::int32_t count = failed(st) ? 0 : ICU(ures_getSize)(pairs);
    for (std::int32_t i = 0; i < count; ++i) {
        UResourceBundle* pair = ICU(ures_getByIndex)(pairs, i, nullptr, &st);
        std::int32_t n0 = 0, n1 = 0, n2 = 0;
        const UChar* from = ICU(ures_getStringByIndex)(pair, 0, &n0, &st);
        const UChar* to = ICU(ures_getStringByIndex)(pair, 1, &n1, &st);
        const UChar* range = ICU(ures_getStringByIndex)(pair, 2, &n2, &st);
        const bool found = !failed(st) && first == std::u16string_view(from, std::size_t(n0)) &&
                           second == std::u16string_view(to, std::size_t(n1));
        if (found)
            result.assign(range, std::size_t(n2));
        ICU(ures_close)(pair);
        if (found || failed(st))
            break;
    }
    for (UResourceBundle* r : {pairs, rules, locales, data})
        if (r)
            ICU(ures_close)(r);
    return result;
}

struct Collator
{
    UCollator* coll = nullptr;
    ~Collator()
    {
        if (coll)
            ICU(ucol_close)(coll);
    }
};

struct RelativeFormat
{
    URelativeDateTimeFormatter* f = nullptr;
    UFormattedRelativeDateTime* result = nullptr;
    ~RelativeFormat()
    {
        if (f)
            ICU(ureldatefmt_close)(f);
        if (result)
            ICU(ureldatefmt_closeResult)(result);
    }
};

struct ListFormat
{
    UListFormatter* f = nullptr;
    UFormattedList* result = nullptr;
    ~ListFormat()
    {
        if (f)
            ICU(ulistfmt_close)(f);
        if (result)
            ICU(ulistfmt_closeResult)(result);
    }
};

struct DisplayNames
{
    ULocaleDisplayNames* ldn = nullptr;
    UDateTimePatternGenerator* dtpg = nullptr;
    ~DisplayNames()
    {
        if (ldn)
            ICU(uldn_close)(ldn);
        if (dtpg)
            ICU(udatpg_close)(dtpg);
    }
};

/// Every zone ID ICU knows, for a look-up in any letter case.
const std::vector<std::u16string>& allZones()
{
    static const std::vector<std::u16string> zones = [] {
        UErrorCode st = U_ZERO_ERROR;
        return strings16(ICU(ucal_openTimeZoneIDEnumeration)(UCAL_ZONE_TYPE_ANY, nullptr, nullptr, &st));
    }();
    return zones;
}

std::u16string findZone(std::u16string_view name)
{
    const auto lower = [](char16_t c) { return c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c; };
    for (const auto& id : allZones()) {
        if (id.size() != name.size())
            continue;
        std::size_t i = 0;
        while (i < id.size() && lower(id[i]) == lower(name[i]))
            ++i;
        if (i == id.size())
            return id;
    }
    return std::u16string();
}

std::u16string canonicalZone(std::u16string_view id)
{
    UBool system = 0;
    return units16([&](UChar* b, std::int32_t n, UErrorCode* st) {
        return ICU(ucal_getCanonicalTimeZoneID)(p16(id), std::int32_t(id.size()), b, n, &system, st);
    });
}

/// The zone of the process: TZ when it names one, else the system's.
std::u16string hostZone()
{
    // The last answer for each thread, while TZ stays the same.
    thread_local std::string lastTz = "\x01";
    thread_local std::u16string lastId;
    const char* env = std::getenv("TZ");
    const std::string now = env ? std::string("=") + env : std::string();
    if (now == lastTz)
        return lastId;
    lastTz = now;
    lastId.clear();
    if (const char* tz = env; tz && *tz) {
        std::string name = tz[0] == ':' ? tz + 1 : tz;
        if (name.rfind("/usr/share/zoneinfo/", 0) == 0)
            name.erase(0, 20);
        lastId = findZone(toU16(name));
        if (!lastId.empty())
            return lastId;
    }
    lastId = units16([](UChar* b, std::int32_t n, UErrorCode* st) { return ICU(ucal_getHostTimeZone)(b, n, st); });
    return lastId;
}

// ---- the natives ----

template <class F>
void def(script::Context& ctx, Value& target, const char* name, F&& f, int arity)
{
    target.set(name, ctx.function(name, std::forward<F>(f), arity));
}

std::string argText(CallInfo& ci, std::size_t i)
{
    return ci.arg(i).toString();
}

/// A number for ICU's decimal functions: intl.js passes a decimal string, or a number that this writes exactly.
std::string decimal(const Value& v)
{
    if (v.isNumber()) {
        char buf[40];
        std::snprintf(buf, sizeof buf, "%.17g", v.toDouble());
        return buf;
    }
    return v.toString();
}

}  // namespace

void installIntlNatives(script::Context& ctx, Value& native)
{
    Value n = ctx.object();

    def(ctx, n, "available", [](CallInfo&) -> Value { return Value(api().loaded); }, 0);
    def(ctx, n, "version", [&ctx](CallInfo&) -> Value { return ctx.str(api().version); }, 0);

    // ---- locales ----
    def(ctx, n, "canonicalize", [&ctx](CallInfo& ci) -> Value {
        const std::string tag = argText(ci, 0);
        std::int32_t parsed = 0;
        UErrorCode st = U_ZERO_ERROR;
        const std::string id = chars([&](char* b, std::int32_t cap, UErrorCode* s) {
            return ICU(uloc_forLanguageTag)(tag.c_str(), b, cap, &parsed, s);
        }, &st);
        if (failed(st) || parsed != std::int32_t(tag.size()))
            return Value::undefined();
        const std::string canon = chars([&](char* b, std::int32_t cap, UErrorCode* s) { return ICU(uloc_canonicalize)(id.c_str(), b, cap, s); });
        const std::string out = languageTag(canon);
        return out.empty() ? Value::undefined() : ctx.str(out);
    }, 1);
    def(ctx, n, "likely", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const bool maximize = ci.arg(1).toBool();
        const std::string out = chars([&](char* b, std::int32_t cap, UErrorCode* s) {
            return maximize ? ICU(uloc_addLikelySubtags)(id.c_str(), b, cap, s) : ICU(uloc_minimizeSubtags)(id.c_str(), b, cap, s);
        });
        return ctx.str(languageTag(out));
    }, 2);
    def(ctx, n, "locales", [&ctx](CallInfo& ci) -> Value {
        const bool collator = ci.arg(0).toBool();
        std::vector<std::string> out;
        const std::int32_t count = collator ? ICU(ucol_countAvailable)() : ICU(uloc_countAvailable)();
        for (std::int32_t i = 0; i < count; ++i) {
            const char* id = collator ? ICU(ucol_getAvailable)(i) : ICU(uloc_getAvailable)(i);
            const std::string tag = availableTag(id);
            if (!tag.empty())
                out.push_back(tag);
        }
        return array(ctx, out);
    }, 1);
    def(ctx, n, "keywordValues", [&ctx](CallInfo& ci) -> Value {
        const std::string key = argText(ci, 0);
        const std::string id = localeId(argText(ci, 1));
        UErrorCode st = U_ZERO_ERROR;
        std::vector<std::string> values;
        const UBool common = ci.arg(2).toBool() ? 1 : 0;
        if (key == "ca")
            values = strings(ICU(ucal_getKeywordValuesForLocale)("calendar", id.c_str(), common, &st));
        else if (key == "co")
            values = strings(ICU(ucol_getKeywordValuesForLocale)("collation", id.c_str(), common, &st));
        std::vector<std::string> out;
        for (const auto& v : values)
            out.push_back(bcpType(key.c_str(), v));
        return array(ctx, out);
    }, 2);
    def(ctx, n, "numberingSystem", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        UErrorCode st = U_ZERO_ERROR;
        UNumberingSystem* ns = ICU(unumsys_open)(id.c_str(), &st);
        if (failed(st) || !ns)
            return ctx.str("latn");
        const Value out = ctx.str(ICU(unumsys_getName)(ns));
        ICU(unumsys_close)(ns);
        return out;
    }, 1);
    def(ctx, n, "hourCycle", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        UErrorCode st = U_ZERO_ERROR;
        UDateTimePatternGenerator* g = ICU(udatpg_open)(id.c_str(), &st);
        if (failed(st))
            return ctx.str("h23");
        const int hc = ICU(udatpg_getDefaultHourCycle)(g, &st);
        ICU(udatpg_close)(g);
        static const char* const names[] = {"h11", "h12", "h23", "h24"};
        return ctx.str(!failed(st) && hc >= 0 && hc < 4 ? names[hc] : "h23");
    }, 1);
    def(ctx, n, "weekInfo", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        UErrorCode st = U_ZERO_ERROR;
        UCalendar* cal = ICU(ucal_open)(nullptr, 0, id.c_str(), UCAL_GREGORIAN, &st);
        if (failed(st))
            fail(ci, st, "ucal_open");
        Value out = ctx.array();
        out.push(Value(double(ICU(ucal_getAttribute)(cal, UCAL_FIRST_DAY_OF_WEEK))));
        out.push(Value(double(ICU(ucal_getAttribute)(cal, UCAL_MINIMAL_DAYS_IN_FIRST_WEEK))));
        for (int day = 1; day <= 7; ++day) {
            const int type = ICU(ucal_getDayOfWeekType)(cal, day, &st);
            if (type == UCAL_WEEKEND || type == UCAL_WEEKEND_ONSET || type == UCAL_WEEKEND_CEASE)
                out.push(Value(double(day)));
        }
        ICU(ucal_close)(cal);
        return out;
    }, 1);
    def(ctx, n, "rtl", [](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        UErrorCode st = U_ZERO_ERROR;
        return Value(ICU(uloc_getCharacterOrientation)(id.c_str(), &st) == 1);  // ULOC_LAYOUT_RTL
    }, 1);
    def(ctx, n, "regionZones", [&ctx](CallInfo& ci) -> Value {
        const std::string region = argText(ci, 0);
        UErrorCode st = U_ZERO_ERROR;
        const auto zones = strings16(ICU(ucal_openTimeZoneIDEnumeration)(UCAL_ZONE_TYPE_CANONICAL_LOCATION, region.c_str(), nullptr, &st));
        Value out = ctx.array(zones.size());
        for (const auto& z : zones)
            out.push(str16(ctx, z));
        return out;
    }, 1);
    def(ctx, n, "supportedValues", [&ctx](CallInfo& ci) -> Value {
        const std::string key = argText(ci, 0);
        UErrorCode st = U_ZERO_ERROR;
        std::vector<std::string> out;
        if (key == "calendar") {
            for (const auto& v : strings(ICU(ucal_getKeywordValuesForLocale)("calendar", "", 0, &st)))
                out.push_back(bcpType("ca", v));
        } else if (key == "collation") {
            for (const auto& v : strings(ICU(ucol_getKeywordValues)("collation", &st)))
                out.push_back(bcpType("co", v));
        } else if (key == "currency") {
            out = strings(ICU(ucurr_openISOCurrencies)(UCURR_ALL, &st));
        } else if (key == "numberingSystem") {
            for (const auto& v : strings(ICU(unumsys_openAvailableNames)(&st))) {
                UErrorCode s2 = U_ZERO_ERROR;
                UNumberingSystem* ns = ICU(unumsys_openByName)(v.c_str(), &s2);
                if (!ns)
                    continue;
                if (!ICU(unumsys_isAlgorithmic)(ns))
                    out.push_back(v);
                ICU(unumsys_close)(ns);
            }
        } else if (key == "timeZone") {
            for (const auto& z : strings16(ICU(ucal_openTimeZoneIDEnumeration)(UCAL_ZONE_TYPE_CANONICAL, nullptr, nullptr, &st)))
                out.push_back(toAscii(z));
        }
        return array(ctx, out);
    }, 1);

    // ---- time zones ----
    def(ctx, n, "zone", [&ctx](CallInfo& ci) -> Value {
        const Value name = ci.arg(0);
        const std::u16string id = findZone(name.units());
        return id.empty() ? Value::undefined() : str16(ctx, id);
    }, 1);
    def(ctx, n, "canonicalZone", [&ctx](CallInfo& ci) -> Value {
        const Value name = ci.arg(0);
        const std::u16string id = canonicalZone(name.units());
        return id.empty() ? Value::undefined() : str16(ctx, id);
    }, 1);
    def(ctx, n, "hostZone", [&ctx](CallInfo&) -> Value { return str16(ctx, hostZone()); }, 0);
    def(ctx, n, "ianaZone", [&ctx](CallInfo& ci) -> Value {
        if (!ICU(ucal_getIanaTimeZoneID))
            return Value::undefined();
        const Value name = ci.arg(0);
        const std::u16string_view id = name.units();
        const std::u16string out = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
            return ICU(ucal_getIanaTimeZoneID)(p16(id), std::int32_t(id.size()), b, cap, s);
        });
        return out.empty() ? Value::undefined() : str16(ctx, out);
    }, 1);

    // ---- DateTimeFormat ----
    def(ctx, n, "bestPattern", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const Value arg = ci.arg(1);
        const std::u16string_view skeleton = arg.units();
        UErrorCode st = U_ZERO_ERROR;
        UDateTimePatternGenerator* g = ICU(udatpg_open)(id.c_str(), &st);
        if (failed(st))
            fail(ci, st, "udatpg_open");
        const std::u16string pattern = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
            return ICU(udatpg_getBestPatternWithOptions)(g, p16(skeleton), std::int32_t(skeleton.size()), UDATPG_MATCH_HOUR_FIELD_LENGTH, b, cap, s);
        });
        ICU(udatpg_close)(g);
        return str16(ctx, pattern);
    }, 2);
    def(ctx, n, "stylePattern", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const int dateStyle = int(ci.arg(1).toDouble()), timeStyle = int(ci.arg(2).toDouble());
        const Value arg = ci.arg(3);
        const std::u16string_view zone = arg.units();
        UErrorCode st = U_ZERO_ERROR;
        UDateFormat* df = ICU(udat_open)(timeStyle, dateStyle, id.c_str(), p16(zone), std::int32_t(zone.size()), nullptr, -1, &st);
        if (failed(st))
            fail(ci, st, "udat_open");
        const std::u16string pattern = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) { return ICU(udat_toPattern)(df, 0, b, cap, s); });
        ICU(udat_close)(df);
        return str16(ctx, pattern);
    }, 4);
    def(ctx, n, "skeleton", [&ctx](CallInfo& ci) -> Value {
        const Value arg = ci.arg(0);
        const std::u16string_view pattern = arg.units();
        return str16(ctx, units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
            return ICU(udatpg_getSkeleton)(nullptr, p16(pattern), std::int32_t(pattern.size()), b, cap, s);
        }));
    }, 1);
    def(ctx, n, "dtf", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const Value a1 = ci.arg(1), a2 = ci.arg(2);
        const std::u16string_view pattern = a1.units();
        const std::u16string_view zone = a2.units();
        auto f = std::make_unique<DateFormat>();
        UErrorCode st = U_ZERO_ERROR;
        f->df = ICU(udat_open)(UDAT_PATTERN, UDAT_PATTERN, id.c_str(), p16(zone), std::int32_t(zone.size()), p16(pattern),
                               std::int32_t(pattern.size()), &st);
        if (failed(st)) {
            f->df = nullptr;
            fail(ci, st, "udat_open");
        }
        // The proleptic Gregorian calendar of ECMAScript: no Julian dates before 1582.
        ICU(ucal_setGregorianChange)(const_cast<UCalendar*>(ICU(udat_getCalendar)(f->df)), -8.64e15, &st);
        return wrap(ctx, f.release());
    }, 3);
    def(ctx, n, "dtfFormat", [&ctx](CallInfo& ci) -> Value {
        DateFormat& f = need<DateFormat>(ci, 0);
        const double time = ci.arg(1).toDouble();
        const bool parts = ci.arg(2).toBool();
        UErrorCode st = U_ZERO_ERROR;
        UFieldPositionIterator* it = parts ? ICU(ufieldpositer_open)(&st) : nullptr;
        UErrorCode fst = U_ZERO_ERROR;
        const std::u16string text = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
            return ICU(udat_formatForFields)(f.df, time, b, cap, it, s);
        }, &fst);
        if (failed(fst)) {
            if (it)
                ICU(ufieldpositer_close)(it);
            fail(ci, fst, "udat_format");
        }
        if (!parts)
            return str16(ctx, text);
        Value list = ctx.array();
        std::int32_t begin = 0, end = 0, field = 0;
        while ((field = ICU(ufieldpositer_next)(it, &begin, &end)) >= 0) {
            list.push(Value(double(UFIELD_CATEGORY_DATE)));
            list.push(Value(double(field)));
            list.push(Value(double(begin)));
            list.push(Value(double(end)));
        }
        ICU(ufieldpositer_close)(it);
        Value out = ctx.array(2);
        out.push(str16(ctx, text));
        out.push(list);
        return out;
    }, 3);
    def(ctx, n, "dtfRange", [&ctx](CallInfo& ci) -> Value {
        DateFormat& f = need<DateFormat>(ci, 0);
        UErrorCode st = U_ZERO_ERROR;
        if (!f.range) {
            const std::string id = localeId(argText(ci, 1));
            const Value a2 = ci.arg(2), a3 = ci.arg(3);
            const std::u16string_view skeleton = a2.units();
            const std::u16string_view zone = a3.units();
            f.range = ICU(udtitvfmt_open)(id.c_str(), p16(skeleton), std::int32_t(skeleton.size()), p16(zone), std::int32_t(zone.size()), &st);
            if (failed(st)) {
                f.range = nullptr;
                fail(ci, st, "udtitvfmt_open");
            }
        }
        UFormattedDateInterval* r = ICU(udtitvfmt_openResult)(&st);
        ICU(udtitvfmt_formatToResult)(f.range, ci.arg(4).toDouble(), ci.arg(5).toDouble(), r, &st);
        if (failed(st)) {
            ICU(udtitvfmt_closeResult)(r);
            fail(ci, st, "udtitvfmt_format");
        }
        const UFormattedValue* v = ICU(udtitvfmt_resultAsValue)(r, &st);
        Value out = result(ctx, v, true);
        ICU(udtitvfmt_closeResult)(r);
        // No span: the two dates look the same.
        const Value list = out.get(1u);
        bool span = false;
        const std::uint32_t count = std::uint32_t(list.get("length").toDouble());
        for (std::uint32_t i = 0; i < count && !span; i += 4)
            span = int(list.get(i).toDouble()) == UFIELD_CATEGORY_DATE_INTERVAL_SPAN;
        return span ? out : Value::undefined();
    }, 6);

    // ---- NumberFormat and PluralRules ----
    struct Numbers
    {
        static void open(CallInfo& ci, NumberFormat& f, const std::string& id, std::u16string_view skeleton)
        {
            UErrorCode st = U_ZERO_ERROR;
            f.nf = ICU(unumf_openForSkeletonAndLocaleWithError)(p16(skeleton), std::int32_t(skeleton.size()), id.c_str(), nullptr, &st);
            if (failed(st)) {
                f.nf = nullptr;
                fail(ci, st, "unumf_open");
            }
            f.result = ICU(unumf_openResult)(&st);
        }
        static void format(CallInfo& ci, NumberFormat& f, const Value& x)
        {
            UErrorCode st = U_ZERO_ERROR;
            if (x.isNumber()) {
                ICU(unumf_formatDouble)(f.nf, x.toDouble(), f.result, &st);
            } else {
                const std::string d = x.toString();
                ICU(unumf_formatDecimal)(f.nf, d.c_str(), std::int32_t(d.size()), f.result, &st);
            }
            if (failed(st))
                fail(ci, st, "unumf_format");
        }
        static void openRange(CallInfo& ci, NumberFormat& f, const std::string& id, std::u16string_view skeleton)
        {
            if (f.range)
                return;
            UErrorCode st = U_ZERO_ERROR;
            f.range = ICU(unumrf_openForSkeletonWithCollapseAndIdentityFallback)(p16(skeleton), std::int32_t(skeleton.size()), UNUM_RANGE_COLLAPSE_AUTO,
                                                                                  UNUM_IDENTITY_FALLBACK_APPROXIMATELY, id.c_str(), nullptr, &st);
            if (failed(st)) {
                f.range = nullptr;
                fail(ci, st, "unumrf_open");
            }
            f.rangeResult = ICU(unumrf_openResult)(&st);
        }
        static void formatRange(CallInfo& ci, NumberFormat& f, const Value& x, const Value& y)
        {
            UErrorCode st = U_ZERO_ERROR;
            const std::string a = decimal(x), b = decimal(y);
            ICU(unumrf_formatDecimalRange)(f.range, a.c_str(), std::int32_t(a.size()), b.c_str(), std::int32_t(b.size()), f.rangeResult, &st);
            if (failed(st))
                fail(ci, st, "unumrf_format");
        }
    };
    def(ctx, n, "nf", [&ctx](CallInfo& ci) -> Value {
        auto f = std::make_unique<NumberFormat>();
        const Value skeleton = ci.arg(1);
        Numbers::open(ci, *f, localeId(argText(ci, 0)), skeleton.units());
        return wrap(ctx, f.release());
    }, 2);
    def(ctx, n, "nfFormat", [&ctx](CallInfo& ci) -> Value {
        NumberFormat& f = need<NumberFormat>(ci, 0);
        Numbers::format(ci, f, ci.arg(1));
        UErrorCode st = U_ZERO_ERROR;
        return result(ctx, ICU(unumf_resultAsValue)(f.result, &st), ci.arg(2).toBool());
    }, 3);
    def(ctx, n, "nfRange", [&ctx](CallInfo& ci) -> Value {
        NumberFormat& f = need<NumberFormat>(ci, 0);
        const Value skeleton = ci.arg(2);
        Numbers::openRange(ci, f, localeId(argText(ci, 1)), skeleton.units());
        Numbers::formatRange(ci, f, ci.arg(3), ci.arg(4));
        UErrorCode st = U_ZERO_ERROR;
        return result(ctx, ICU(unumrf_resultAsValue)(f.rangeResult, &st), ci.arg(5).toBool());
    }, 6);
    def(ctx, n, "pr", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        auto p = std::make_unique<PluralRules>();
        UErrorCode st = U_ZERO_ERROR;
        p->rules = ICU(uplrules_openForType)(id.c_str(), argText(ci, 1) == "ordinal" ? 1 : 0, &st);
        if (failed(st)) {
            p->rules = nullptr;
            fail(ci, st, "uplrules_open");
        }
        const Value skeleton = ci.arg(2);
        Numbers::open(ci, p->number, id, skeleton.units());
        return wrap(ctx, p.release());
    }, 3);
    def(ctx, n, "prSelect", [&ctx](CallInfo& ci) -> Value {
        PluralRules& p = need<PluralRules>(ci, 0);
        Numbers::format(ci, p.number, ci.arg(1));
        return str16(ctx, units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
            return ICU(uplrules_selectFormatted)(p.rules, p.number.result, b, cap, s);
        }));
    }, 2);
    def(ctx, n, "prRange", [&ctx](CallInfo& ci) -> Value {
        PluralRules& p = need<PluralRules>(ci, 0);
        if (!ICU(uplrules_selectForRange)) {
            std::u16string ends[2];
            for (int i = 0; i < 2; ++i) {
                Numbers::format(ci, p.number, ci.arg(std::size_t(3 + i)));
                ends[i] = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
                    return ICU(uplrules_selectFormatted)(p.rules, p.number.result, b, cap, s);
                });
            }
            const std::string id = localeId(argText(ci, 1));
            return str16(ctx, pluralRange(id.substr(0, id.find_first_of("_@")), ends[0], ends[1]));
        }
        const Value skeleton = ci.arg(2);
        Numbers::openRange(ci, p.number, localeId(argText(ci, 1)), skeleton.units());
        Numbers::formatRange(ci, p.number, ci.arg(3), ci.arg(4));
        return str16(ctx, units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
            return ICU(uplrules_selectForRange)(p.rules, p.number.rangeResult, b, cap, s);
        }));
    }, 5);
    def(ctx, n, "prCategories", [&ctx](CallInfo& ci) -> Value {
        PluralRules& p = need<PluralRules>(ci, 0);
        UErrorCode st = U_ZERO_ERROR;
        return array(ctx, strings(ICU(uplrules_getKeywords)(p.rules, &st)));
    }, 1);

    // ---- Collator ----
    def(ctx, n, "coll", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        auto c = std::make_unique<Collator>();
        UErrorCode st = U_ZERO_ERROR;
        c->coll = ICU(ucol_open)(id.c_str(), &st);
        if (failed(st)) {
            c->coll = nullptr;
            fail(ci, st, "ucol_open");
        }
        const std::string strength = argText(ci, 1);
        ICU(ucol_setAttribute)(c->coll, UCOL_STRENGTH,
                               strength == "base" || strength == "case" ? UCOL_PRIMARY : strength == "accent" ? UCOL_SECONDARY : UCOL_TERTIARY, &st);
        ICU(ucol_setAttribute)(c->coll, UCOL_CASE_LEVEL, strength == "case" ? UCOL_ON : UCOL_OFF, &st);
        const std::string caseFirst = argText(ci, 2);
        ICU(ucol_setAttribute)(c->coll, UCOL_CASE_FIRST, caseFirst == "upper" ? UCOL_UPPER_FIRST : caseFirst == "lower" ? UCOL_LOWER_FIRST : UCOL_OFF, &st);
        ICU(ucol_setAttribute)(c->coll, UCOL_NUMERIC_COLLATION, ci.arg(3).toBool() ? UCOL_ON : UCOL_OFF, &st);
        // (Thai ignores punctuation by default: set the handling either way.)
        ICU(ucol_setAttribute)(c->coll, UCOL_ALTERNATE_HANDLING, ci.arg(4).toBool() ? UCOL_SHIFTED : UCOL_NON_IGNORABLE, &st);
        ICU(ucol_setAttribute)(c->coll, UCOL_NORMALIZATION_MODE, UCOL_ON, &st);
        return wrap(ctx, c.release());
    }, 5);
    def(ctx, n, "collCompare", [](CallInfo& ci) -> Value {
        Collator& c = need<Collator>(ci, 0);
        const Value x = ci.arg(1), y = ci.arg(2);
        const std::u16string_view a = x.units(), b = y.units();
        return Value(ICU(ucol_strcoll)(c.coll, p16(a), std::int32_t(a.size()), p16(b), std::int32_t(b.size())));
    }, 3);

    // ---- RelativeTimeFormat ----
    def(ctx, n, "rtf", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const std::string style = argText(ci, 1);
        auto f = std::make_unique<RelativeFormat>();
        UErrorCode st = U_ZERO_ERROR;
        UNumberFormat* number = ICU(unum_open)(UNUM_DECIMAL, nullptr, 0, id.c_str(), nullptr, &st);
        // The locale's minimum grouping digits, as in NumberFormat ("1000" in Spanish).
        if (number)
            ICU(unum_setAttribute)(number, UNUM_MINIMUM_GROUPING_DIGITS, UNUM_MINIMUM_GROUPING_DIGITS_AUTO);
        f->f = ICU(ureldatefmt_open)(id.c_str(), number, style == "short" ? 1 : style == "narrow" ? 2 : 0,
                                     UDISPCTX_CAPITALIZATION_FOR_STANDALONE, &st);
        if (failed(st)) {
            f->f = nullptr;
            fail(ci, st, "ureldatefmt_open");
        }
        f->result = ICU(ureldatefmt_openResult)(&st);
        return wrap(ctx, f.release());
    }, 2);
    def(ctx, n, "rtfFormat", [&ctx](CallInfo& ci) -> Value {
        RelativeFormat& f = need<RelativeFormat>(ci, 0);
        UErrorCode st = U_ZERO_ERROR;
        (ci.arg(3).toBool() ? ICU(ureldatefmt_formatNumericToResult) : ICU(ureldatefmt_formatToResult))(
            f.f, ci.arg(1).toDouble(), int(ci.arg(2).toDouble()), f.result, &st);
        if (failed(st))
            fail(ci, st, "ureldatefmt_format");
        return result(ctx, ICU(ureldatefmt_resultAsValue)(f.result, &st), ci.arg(4).toBool());
    }, 5);

    // ---- ListFormat ----
    def(ctx, n, "lf", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const std::string type = argText(ci, 1), width = argText(ci, 2);
        auto f = std::make_unique<ListFormat>();
        UErrorCode st = U_ZERO_ERROR;
        f->f = ICU(ulistfmt_openForType)(id.c_str(), type == "disjunction" ? 1 : type == "unit" ? 2 : 0,
                                         width == "short" ? 1 : width == "narrow" ? 2 : 0, &st);
        if (failed(st)) {
            f->f = nullptr;
            fail(ci, st, "ulistfmt_open");
        }
        f->result = ICU(ulistfmt_openResult)(&st);
        return wrap(ctx, f.release());
    }, 3);
    def(ctx, n, "lfFormat", [&ctx](CallInfo& ci) -> Value {
        ListFormat& f = need<ListFormat>(ci, 0);
        const Value list = ci.arg(1);
        const std::uint32_t count = std::uint32_t(list.get("length").toDouble());
        std::vector<Value> keep;
        keep.reserve(count);
        std::vector<const UChar*> items;
        std::vector<std::int32_t> lengths;
        for (std::uint32_t i = 0; i < count; ++i) {
            keep.push_back(list.get(i));
            const std::u16string_view s = keep.back().units();
            items.push_back(p16(s));
            lengths.push_back(std::int32_t(s.size()));
        }
        UErrorCode st = U_ZERO_ERROR;
        ICU(ulistfmt_formatStringsToResult)(f.f, items.data(), lengths.data(), std::int32_t(count), f.result, &st);
        if (failed(st))
            fail(ci, st, "ulistfmt_format");
        return result(ctx, ICU(ulistfmt_resultAsValue)(f.result, &st), ci.arg(2).toBool());
    }, 3);

    // ---- Segmenter ----
    def(ctx, n, "segment", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const std::string granularity = argText(ci, 1);
        const Value text = ci.arg(2);
        const std::u16string_view s = text.units();
        UErrorCode st = U_ZERO_ERROR;
        const bool word = granularity == "word";
        UBreakIterator* it = ICU(ubrk_open)(word ? UBRK_WORD : granularity == "sentence" ? UBRK_SENTENCE : UBRK_CHARACTER, id.c_str(), p16(s),
                                            std::int32_t(s.size()), &st);
        if (failed(st))
            fail(ci, st, "ubrk_open");
        Value breaks = ctx.array(), statuses = ctx.array();
        breaks.push(Value(0));
        for (std::int32_t b = ICU(ubrk_next)(it); b >= 0; b = ICU(ubrk_next)(it)) {
            breaks.push(Value(double(b)));
            if (word)
                statuses.push(Value(double(ICU(ubrk_getRuleStatus)(it))));
        }
        ICU(ubrk_close)(it);
        Value out = ctx.array(2);
        out.push(breaks);
        out.push(statuses);
        return out;
    }, 3);

    // ---- DisplayNames ----
    def(ctx, n, "dn", [&ctx](CallInfo& ci) -> Value {
        const std::string id = localeId(argText(ci, 0));
        const std::string style = argText(ci, 1);
        auto d = std::make_unique<DisplayNames>();
        // (Names that stand alone are capitalized as the locale says, as JavaScriptCore does: "Кириллица" in Russian.)
        int contexts[] = {ci.arg(2).toBool() ? UDISPCTX_DIALECT_NAMES : UDISPCTX_STANDARD_NAMES,
                          style == "long" ? UDISPCTX_LENGTH_FULL : UDISPCTX_LENGTH_SHORT, UDISPCTX_NO_SUBSTITUTE,
                          UDISPCTX_CAPITALIZATION_FOR_STANDALONE};
        UErrorCode st = U_ZERO_ERROR;
        d->ldn = ICU(uldn_openForContext)(id.c_str(), contexts, 4, &st);
        if (failed(st)) {
            d->ldn = nullptr;
            fail(ci, st, "uldn_open");
        }
        return wrap(ctx, d.release());
    }, 3);
    def(ctx, n, "dnOf", [&ctx](CallInfo& ci) -> Value {
        DisplayNames& d = need<DisplayNames>(ci, 0);
        const std::string id = localeId(argText(ci, 1));
        const std::string kind = argText(ci, 2), style = argText(ci, 3), code = argText(ci, 4);
        UErrorCode st = U_ZERO_ERROR;
        std::u16string out;
        if (kind == "language") {
            const std::string target = localeId(code);
            out = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) { return ICU(uldn_localeDisplayName)(d.ldn, target.c_str(), b, cap, s); }, &st);
        } else if (kind == "region") {
            out = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) { return ICU(uldn_regionDisplayName)(d.ldn, code.c_str(), b, cap, s); }, &st);
        } else if (kind == "script") {
            out = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) { return ICU(uldn_scriptDisplayName)(d.ldn, code.c_str(), b, cap, s); }, &st);
        } else if (kind == "calendar") {
            const char* legacy = ICU(uloc_toLegacyType)("calendar", code.c_str());
            const std::string value = legacy ? legacy : code;
            out = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
                return ICU(uldn_keyValueDisplayName)(d.ldn, "calendar", value.c_str(), b, cap, s);
            }, &st);
        } else if (kind == "currency") {
            const std::u16string c = toU16(code);
            UBool choice = 0;
            std::int32_t length = 0;
            const int nameStyle = style == "long" ? UCURR_LONG_NAME : style == "narrow" ? UCURR_NARROW_SYMBOL_NAME : UCURR_SYMBOL_NAME;
            const UChar* name = ICU(ucurr_getName)(p16(c), id.c_str(), nameStyle, &choice, &length, &st);
            // (The narrow symbols come from the root locale.)
            if (name && !failed(st) && (st != U_USING_DEFAULT_WARNING || nameStyle == UCURR_NARROW_SYMBOL_NAME))
                out.assign(reinterpret_cast<const char16_t*>(name), std::size_t(length));
            if (out == c)
                out.clear();
        } else if (kind == "dateTimeField") {
            if (!d.dtpg) {
                d.dtpg = ICU(udatpg_open)(id.c_str(), &st);
                if (failed(st)) {
                    d.dtpg = nullptr;
                    fail(ci, st, "udatpg_open");
                }
            }
            static const char* const names[] = {"era", "year", "quarter", "month", "weekOfYear", "", "weekday", "", "", "day", "dayPeriod", "hour", "minute", "second", "", "timeZoneName"};
            int field = -1;
            for (int i = 0; i < 16; ++i)
                if (code == names[i])
                    field = i;
            if (field >= 0)
                out = units16([&](UChar* b, std::int32_t cap, UErrorCode* s) {
                    return ICU(udatpg_getFieldDisplayName)(d.dtpg, field, style == "long" ? 0 : style == "short" ? 1 : 2, b, cap, s);
                }, &st);
        }
        if (failed(st) || out.empty())
            return Value::undefined();
        return str16(ctx, out);
    }, 5);

    // ---- strings ----
    def(ctx, n, "upper", [&ctx](CallInfo& ci) -> Value {
        const Value text = ci.arg(0);
        const std::u16string_view s = text.units();
        const std::string id = localeId(argText(ci, 1));
        return str16(ctx, units16([&](UChar* b, std::int32_t cap, UErrorCode* st) {
            return ICU(u_strToUpper)(b, cap, p16(s), std::int32_t(s.size()), id.c_str(), st);
        }));
    }, 2);
    def(ctx, n, "lower", [&ctx](CallInfo& ci) -> Value {
        const Value text = ci.arg(0);
        const std::u16string_view s = text.units();
        const std::string id = localeId(argText(ci, 1));
        return str16(ctx, units16([&](UChar* b, std::int32_t cap, UErrorCode* st) {
            return ICU(u_strToLower)(b, cap, p16(s), std::int32_t(s.size()), id.c_str(), st);
        }));
    }, 2);
    def(ctx, n, "normalize", [&ctx](CallInfo& ci) -> Value {
        const Value text = ci.arg(0);
        const std::u16string_view s = text.units();
        const std::string form = argText(ci, 1);
        UErrorCode st = U_ZERO_ERROR;
        const UNormalizer2* norm = form == "NFD"    ? ICU(unorm2_getNFDInstance)(&st)
                                   : form == "NFKC" ? ICU(unorm2_getNFKCInstance)(&st)
                                   : form == "NFKD" ? ICU(unorm2_getNFKDInstance)(&st)
                                                    : ICU(unorm2_getNFCInstance)(&st);
        return str16(ctx, units16([&](UChar* b, std::int32_t cap, UErrorCode* s2) {
            return ICU(unorm2_normalize)(norm, p16(s), std::int32_t(s.size()), b, cap, s2);
        }));
    }, 2);
    def(ctx, n, "currencyDigits", [](CallInfo& ci) -> Value {
        const std::u16string c = toU16(ci.arg(0).toString());
        UErrorCode st = U_ZERO_ERROR;
        const std::int32_t digits = ICU(ucurr_getDefaultFractionDigitsForUsage)(p16(c), UCURR_USAGE_STANDARD, &st);
        return Value(failed(st) ? 2 : digits);
    }, 1);

    native.set("intl", n);
}

}  // namespace webkit
