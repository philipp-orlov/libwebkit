// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The system's ICU, loaded at the first use: libicuuc and libicui18n of any version from 68 on (Linux), libicucore
// (macOS), icu.dll (Windows). libwebkit links no ICU and needs no ICU headers: the C functions it calls are declared here.
// Intl (intl_natives.cpp) is on it. This file comes from pechka (src/native/icu.hpp). With no ICU on the system, api().loaded is false.
#pragma once

#include <cstdint>
#include <string>

namespace webkit::icu {

using UChar = char16_t;
using UErrorCode = int;
using UBool = std::int8_t;
using UDate = double;

constexpr UErrorCode U_ZERO_ERROR = 0;
constexpr UErrorCode U_BUFFER_OVERFLOW_ERROR = 15;
constexpr UErrorCode U_STRING_NOT_TERMINATED_WARNING = -124;
constexpr UErrorCode U_USING_DEFAULT_WARNING = -127;
inline bool failed(UErrorCode e) { return e > U_ZERO_ERROR; }

struct UEnumeration;
struct UCollator;
struct UDateFormat;
struct UCalendar;
struct UDateTimePatternGenerator;
struct UDateIntervalFormat;
struct UFormattedDateInterval;
struct UFieldPositionIterator;
struct UNumberFormatter;
struct UFormattedNumber;
struct UNumberRangeFormatter;
struct UFormattedNumberRange;
struct UFormattedValue;
struct UConstrainedFieldPosition;
struct UPluralRules;
struct URelativeDateTimeFormatter;
struct UFormattedRelativeDateTime;
struct UNumberFormat;
struct UListFormatter;
struct UFormattedList;
struct UBreakIterator;
struct ULocaleDisplayNames;
struct UNumberingSystem;
struct UNormalizer2;
struct UResourceBundle;

// The values of ICU's enumerations that the Intl natives pass.
enum : int {
    UDAT_FULL = 0, UDAT_NONE = -1, UDAT_PATTERN = -2,
    UCAL_GREGORIAN = 1,
    UCAL_STANDARD = 0, UCAL_DST = 2,
    UCAL_DST_OFFSET = 16,
    UCAL_ZONE_TYPE_ANY = 0, UCAL_ZONE_TYPE_CANONICAL = 1, UCAL_ZONE_TYPE_CANONICAL_LOCATION = 2,
    UCAL_FIRST_DAY_OF_WEEK = 1, UCAL_MINIMAL_DAYS_IN_FIRST_WEEK = 2,
    UCAL_WEEKDAY = 0, UCAL_WEEKEND = 1, UCAL_WEEKEND_ONSET = 2, UCAL_WEEKEND_CEASE = 3,
    UDATPG_MATCH_HOUR_FIELD_LENGTH = 1 << 11,
    UCOL_ALTERNATE_HANDLING = 1, UCOL_CASE_FIRST = 2, UCOL_CASE_LEVEL = 3, UCOL_NORMALIZATION_MODE = 4, UCOL_STRENGTH = 5,
    UCOL_NUMERIC_COLLATION = 7,
    UCOL_PRIMARY = 0, UCOL_SECONDARY = 1, UCOL_TERTIARY = 2, UCOL_OFF = 16, UCOL_ON = 17, UCOL_SHIFTED = 20, UCOL_NON_IGNORABLE = 21,
    UCOL_LOWER_FIRST = 24, UCOL_UPPER_FIRST = 25,
    UNUM_DECIMAL = 1,
    UNUM_MINIMUM_GROUPING_DIGITS = 22, UNUM_MINIMUM_GROUPING_DIGITS_AUTO = -2,
    UFIELD_CATEGORY_DATE = 1, UFIELD_CATEGORY_NUMBER = 2, UFIELD_CATEGORY_LIST = 3,
    UFIELD_CATEGORY_DATE_INTERVAL_SPAN = 0x1005, UFIELD_CATEGORY_NUMBER_RANGE_SPAN = 0x1002,
    UNUM_RANGE_COLLAPSE_AUTO = 0, UNUM_IDENTITY_FALLBACK_APPROXIMATELY = 2,
    UBRK_CHARACTER = 0, UBRK_WORD = 1, UBRK_SENTENCE = 3,
    UDISPCTX_STANDARD_NAMES = 0, UDISPCTX_DIALECT_NAMES = 1, UDISPCTX_CAPITALIZATION_FOR_STANDALONE = (1 << 8) + 4,
    UDISPCTX_LENGTH_FULL = 2 << 8, UDISPCTX_LENGTH_SHORT = (2 << 8) + 1, UDISPCTX_NO_SUBSTITUTE = (3 << 8) + 1,
    UCURR_SYMBOL_NAME = 0, UCURR_LONG_NAME = 1, UCURR_NARROW_SYMBOL_NAME = 2,
    UCURR_ALL = 0x7fffffff, UCURR_USAGE_STANDARD = 0,
};

// Each function as X(return type, name, parameters).
#define PECHKA_ICU_FUNCTIONS(X) \
    X(void, u_getVersion, (std::uint8_t*)) \
    X(std::int32_t, uloc_forLanguageTag, (const char*, char*, std::int32_t, std::int32_t*, UErrorCode*)) \
    X(void, uloc_setDefault, (const char*, UErrorCode*)) \
    X(std::int32_t, uloc_toLanguageTag, (const char*, char*, std::int32_t, UBool, UErrorCode*)) \
    X(std::int32_t, uloc_canonicalize, (const char*, char*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uloc_addLikelySubtags, (const char*, char*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uloc_minimizeSubtags, (const char*, char*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uloc_countAvailable, ()) \
    X(const char*, uloc_getAvailable, (std::int32_t)) \
    X(int, uloc_getCharacterOrientation, (const char*, UErrorCode*)) \
    X(const char*, uloc_toLegacyType, (const char*, const char*)) \
    X(const char*, uenum_next, (UEnumeration*, std::int32_t*, UErrorCode*)) \
    X(const UChar*, uenum_unext, (UEnumeration*, std::int32_t*, UErrorCode*)) \
    X(void, uenum_close, (UEnumeration*)) \
    X(UCollator*, ucol_open, (const char*, UErrorCode*)) \
    X(void, ucol_close, (UCollator*)) \
    X(void, ucol_setAttribute, (UCollator*, int, int, UErrorCode*)) \
    X(int, ucol_strcoll, (const UCollator*, const UChar*, std::int32_t, const UChar*, std::int32_t)) \
    X(std::int32_t, ucol_countAvailable, ()) \
    X(const char*, ucol_getAvailable, (std::int32_t)) \
    X(UEnumeration*, ucol_getKeywordValuesForLocale, (const char*, const char*, UBool, UErrorCode*)) \
    X(UEnumeration*, ucol_getKeywordValues, (const char*, UErrorCode*)) \
    X(UDateFormat*, udat_open, (int, int, const char*, const UChar*, std::int32_t, const UChar*, std::int32_t, UErrorCode*)) \
    X(void, udat_close, (UDateFormat*)) \
    X(std::int32_t, udat_formatForFields, (const UDateFormat*, UDate, UChar*, std::int32_t, UFieldPositionIterator*, UErrorCode*)) \
    X(std::int32_t, udat_toPattern, (const UDateFormat*, UBool, UChar*, std::int32_t, UErrorCode*)) \
    X(const UCalendar*, udat_getCalendar, (const UDateFormat*)) \
    X(void, ucal_setGregorianChange, (UCalendar*, UDate, UErrorCode*)) \
    X(UDateTimePatternGenerator*, udatpg_open, (const char*, UErrorCode*)) \
    X(void, udatpg_close, (UDateTimePatternGenerator*)) \
    X(std::int32_t, udatpg_getBestPatternWithOptions, (UDateTimePatternGenerator*, const UChar*, std::int32_t, int, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, udatpg_getSkeleton, (UDateTimePatternGenerator*, const UChar*, std::int32_t, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, udatpg_getFieldDisplayName, (const UDateTimePatternGenerator*, int, int, UChar*, std::int32_t, UErrorCode*)) \
    X(int, udatpg_getDefaultHourCycle, (const UDateTimePatternGenerator*, UErrorCode*)) \
    X(UDateIntervalFormat*, udtitvfmt_open, (const char*, const UChar*, std::int32_t, const UChar*, std::int32_t, UErrorCode*)) \
    X(void, udtitvfmt_close, (UDateIntervalFormat*)) \
    X(UFormattedDateInterval*, udtitvfmt_openResult, (UErrorCode*)) \
    X(void, udtitvfmt_closeResult, (UFormattedDateInterval*)) \
    X(const UFormattedValue*, udtitvfmt_resultAsValue, (const UFormattedDateInterval*, UErrorCode*)) \
    X(void, udtitvfmt_formatToResult, (const UDateIntervalFormat*, UDate, UDate, UFormattedDateInterval*, UErrorCode*)) \
    X(UFieldPositionIterator*, ufieldpositer_open, (UErrorCode*)) \
    X(void, ufieldpositer_close, (UFieldPositionIterator*)) \
    X(std::int32_t, ufieldpositer_next, (UFieldPositionIterator*, std::int32_t*, std::int32_t*)) \
    X(UCalendar*, ucal_open, (const UChar*, std::int32_t, const char*, int, UErrorCode*)) \
    X(void, ucal_close, (UCalendar*)) \
    X(void, ucal_setMillis, (UCalendar*, UDate, UErrorCode*)) \
    X(std::int32_t, ucal_get, (const UCalendar*, int, UErrorCode*)) \
    X(std::int32_t, ucal_getAttribute, (const UCalendar*, int)) \
    X(int, ucal_getDayOfWeekType, (const UCalendar*, int, UErrorCode*)) \
    X(std::int32_t, ucal_getTimeZoneDisplayName, (const UCalendar*, int, const char*, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, ucal_getHostTimeZone, (UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, ucal_getCanonicalTimeZoneID, (const UChar*, std::int32_t, UChar*, std::int32_t, UBool*, UErrorCode*)) \
    X(UEnumeration*, ucal_openTimeZoneIDEnumeration, (int, const char*, const std::int32_t*, UErrorCode*)) \
    X(UEnumeration*, ucal_getKeywordValuesForLocale, (const char*, const char*, UBool, UErrorCode*)) \
    X(UNumberFormatter*, unumf_openForSkeletonAndLocaleWithError, (const UChar*, std::int32_t, const char*, void*, UErrorCode*)) \
    X(void, unumf_close, (UNumberFormatter*)) \
    X(UFormattedNumber*, unumf_openResult, (UErrorCode*)) \
    X(void, unumf_closeResult, (UFormattedNumber*)) \
    X(void, unumf_formatDouble, (const UNumberFormatter*, double, UFormattedNumber*, UErrorCode*)) \
    X(void, unumf_formatDecimal, (const UNumberFormatter*, const char*, std::int32_t, UFormattedNumber*, UErrorCode*)) \
    X(const UFormattedValue*, unumf_resultAsValue, (const UFormattedNumber*, UErrorCode*)) \
    X(UNumberRangeFormatter*, unumrf_openForSkeletonWithCollapseAndIdentityFallback, (const UChar*, std::int32_t, int, int, const char*, void*, UErrorCode*)) \
    X(void, unumrf_close, (UNumberRangeFormatter*)) \
    X(UFormattedNumberRange*, unumrf_openResult, (UErrorCode*)) \
    X(void, unumrf_closeResult, (UFormattedNumberRange*)) \
    X(void, unumrf_formatDecimalRange, (const UNumberRangeFormatter*, const char*, std::int32_t, const char*, std::int32_t, UFormattedNumberRange*, UErrorCode*)) \
    X(const UFormattedValue*, unumrf_resultAsValue, (const UFormattedNumberRange*, UErrorCode*)) \
    X(const UChar*, ufmtval_getString, (const UFormattedValue*, std::int32_t*, UErrorCode*)) \
    X(UBool, ufmtval_nextPosition, (const UFormattedValue*, UConstrainedFieldPosition*, UErrorCode*)) \
    X(UConstrainedFieldPosition*, ucfpos_open, (UErrorCode*)) \
    X(void, ucfpos_close, (UConstrainedFieldPosition*)) \
    X(int, ucfpos_getCategory, (const UConstrainedFieldPosition*, UErrorCode*)) \
    X(std::int32_t, ucfpos_getField, (const UConstrainedFieldPosition*, UErrorCode*)) \
    X(void, ucfpos_getIndexes, (const UConstrainedFieldPosition*, std::int32_t*, std::int32_t*, UErrorCode*)) \
    X(UPluralRules*, uplrules_openForType, (const char*, int, UErrorCode*)) \
    X(void, uplrules_close, (UPluralRules*)) \
    X(std::int32_t, uplrules_selectFormatted, (const UPluralRules*, const UFormattedNumber*, UChar*, std::int32_t, UErrorCode*)) \
    X(UEnumeration*, uplrules_getKeywords, (const UPluralRules*, UErrorCode*)) \
    X(UNumberFormat*, unum_open, (int, const UChar*, std::int32_t, const char*, void*, UErrorCode*)) \
    X(void, unum_setAttribute, (UNumberFormat*, int, std::int32_t)) \
    X(URelativeDateTimeFormatter*, ureldatefmt_open, (const char*, UNumberFormat*, int, int, UErrorCode*)) \
    X(void, ureldatefmt_close, (URelativeDateTimeFormatter*)) \
    X(UFormattedRelativeDateTime*, ureldatefmt_openResult, (UErrorCode*)) \
    X(void, ureldatefmt_closeResult, (UFormattedRelativeDateTime*)) \
    X(void, ureldatefmt_formatToResult, (const URelativeDateTimeFormatter*, double, int, UFormattedRelativeDateTime*, UErrorCode*)) \
    X(void, ureldatefmt_formatNumericToResult, (const URelativeDateTimeFormatter*, double, int, UFormattedRelativeDateTime*, UErrorCode*)) \
    X(const UFormattedValue*, ureldatefmt_resultAsValue, (const UFormattedRelativeDateTime*, UErrorCode*)) \
    X(UListFormatter*, ulistfmt_openForType, (const char*, int, int, UErrorCode*)) \
    X(void, ulistfmt_close, (UListFormatter*)) \
    X(UFormattedList*, ulistfmt_openResult, (UErrorCode*)) \
    X(void, ulistfmt_closeResult, (UFormattedList*)) \
    X(void, ulistfmt_formatStringsToResult, (const UListFormatter*, const UChar* const*, const std::int32_t*, std::int32_t, UFormattedList*, UErrorCode*)) \
    X(const UFormattedValue*, ulistfmt_resultAsValue, (const UFormattedList*, UErrorCode*)) \
    X(UBreakIterator*, ubrk_open, (int, const char*, const UChar*, std::int32_t, UErrorCode*)) \
    X(void, ubrk_close, (UBreakIterator*)) \
    X(std::int32_t, ubrk_next, (UBreakIterator*)) \
    X(std::int32_t, ubrk_getRuleStatus, (UBreakIterator*)) \
    X(ULocaleDisplayNames*, uldn_openForContext, (const char*, int*, std::int32_t, UErrorCode*)) \
    X(void, uldn_close, (ULocaleDisplayNames*)) \
    X(std::int32_t, uldn_localeDisplayName, (const ULocaleDisplayNames*, const char*, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uldn_regionDisplayName, (const ULocaleDisplayNames*, const char*, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uldn_scriptDisplayName, (const ULocaleDisplayNames*, const char*, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uldn_keyValueDisplayName, (const ULocaleDisplayNames*, const char*, const char*, UChar*, std::int32_t, UErrorCode*)) \
    X(const UChar*, ucurr_getName, (const UChar*, const char*, int, UBool*, std::int32_t*, UErrorCode*)) \
    X(UEnumeration*, ucurr_openISOCurrencies, (std::uint32_t, UErrorCode*)) \
    X(std::int32_t, ucurr_getDefaultFractionDigitsForUsage, (const UChar*, int, UErrorCode*)) \
    X(UNumberingSystem*, unumsys_open, (const char*, UErrorCode*)) \
    X(UNumberingSystem*, unumsys_openByName, (const char*, UErrorCode*)) \
    X(void, unumsys_close, (UNumberingSystem*)) \
    X(const char*, unumsys_getName, (const UNumberingSystem*)) \
    X(UBool, unumsys_isAlgorithmic, (const UNumberingSystem*)) \
    X(UEnumeration*, unumsys_openAvailableNames, (UErrorCode*)) \
    X(std::int32_t, u_strToUpper, (UChar*, std::int32_t, const UChar*, std::int32_t, const char*, UErrorCode*)) \
    X(std::int32_t, u_strToLower, (UChar*, std::int32_t, const UChar*, std::int32_t, const char*, UErrorCode*)) \
    X(const UNormalizer2*, unorm2_getNFCInstance, (UErrorCode*)) \
    X(const UNormalizer2*, unorm2_getNFDInstance, (UErrorCode*)) \
    X(const UNormalizer2*, unorm2_getNFKCInstance, (UErrorCode*)) \
    X(const UNormalizer2*, unorm2_getNFKDInstance, (UErrorCode*)) \
    X(std::int32_t, unorm2_normalize, (const UNormalizer2*, const UChar*, std::int32_t, UChar*, std::int32_t, UErrorCode*))

// Functions of later versions and functions that ICU calls draft: null when the system's ICU does not export them.
// icu.dll of Windows exports only the stable ones, so no uplrules_selectForRange; the ures_* functions read the plural
// ranges in its place.
#define PECHKA_ICU_OPTIONAL(X) \
    X(std::int32_t, ucal_getIanaTimeZoneID, (const UChar*, std::int32_t, UChar*, std::int32_t, UErrorCode*)) \
    X(std::int32_t, uplrules_selectForRange, (const UPluralRules*, const UFormattedNumberRange*, UChar*, std::int32_t, UErrorCode*)) \
    X(UResourceBundle*, ures_openDirect, (const char*, const char*, UErrorCode*)) \
    X(UResourceBundle*, ures_getByKey, (const UResourceBundle*, const char*, UResourceBundle*, UErrorCode*)) \
    X(UResourceBundle*, ures_getByIndex, (const UResourceBundle*, std::int32_t, UResourceBundle*, UErrorCode*)) \
    X(const UChar*, ures_getStringByKey, (const UResourceBundle*, const char*, std::int32_t*, UErrorCode*)) \
    X(const UChar*, ures_getStringByIndex, (const UResourceBundle*, std::int32_t, std::int32_t*, UErrorCode*)) \
    X(std::int32_t, ures_getSize, (const UResourceBundle*)) \
    X(void, ures_close, (UResourceBundle*))

struct Api
{
#define PECHKA_ICU_MEMBER(ret, name, params) ret(*name) params = nullptr;
    PECHKA_ICU_FUNCTIONS(PECHKA_ICU_MEMBER)
    PECHKA_ICU_OPTIONAL(PECHKA_ICU_MEMBER)
#undef PECHKA_ICU_MEMBER
    /// Every function was found.
    bool loaded = false;
    /// The version, as "74.2".
    std::string version;
};

/// The functions, loaded at the first call (from any thread).
const Api& api();

}  // namespace webkit::icu
