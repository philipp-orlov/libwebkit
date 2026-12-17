// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Intl (ECMA-402) on the system's ICU: src/js/intl_natives.cpp. It comes from pechka (js/web/intl.js), unchanged. This file
// does the options, the locale negotiation and the parts; ICU does the data and the formatting. The messages of the errors are JavaScriptCore's, as Bun gives
// them. With no ICU on the system, Intl is undefined and the toLocale methods keep the engine's en-US text.
'use strict';

const N = native.intl;
if (!N.available()) {
    module.exports = { Intl: undefined };
    return;
}

const DEFAULT_LOCALE = 'en-US';
const ObjectCreate = Object.create;
const defineProperty = Object.defineProperty;

// ---- language tags (UTS 35 unicode_locale_id, as ECMA-402 takes it) ----

// The subtag checks use no RegExp: a RegExp match changes the legacy RegExp statics (RegExp.lastMatch and the others),
// and the constructors must not change them.
const isAlpha = c => (c | 32) >= 97 && (c | 32) <= 122;
const isDigit = c => c >= 48 && c <= 57;
const isAlnum = c => isAlpha(c) || isDigit(c);
function sized(s, min, max, test) {
    if (s.length < min || s.length > max) return false;
    for (let i = 0; i < s.length; i++) if (!test(s.charCodeAt(i))) return false;
    return true;
}
const reLanguage = { test: s => sized(s, 2, 3, isAlpha) || sized(s, 5, 8, isAlpha) };
const reScript = { test: s => sized(s, 4, 4, isAlpha) };
const reRegion = { test: s => sized(s, 2, 2, isAlpha) || sized(s, 3, 3, isDigit) };
const reVariant = { test: s => sized(s, 5, 8, isAlnum) || (sized(s, 4, 4, isAlnum) && isDigit(s.charCodeAt(0))) };
const reAlnum38 = { test: s => sized(s, 3, 8, isAlnum) };
const reAlnum28 = { test: s => sized(s, 2, 8, isAlnum) };
const reAlnum18 = { test: s => sized(s, 1, 8, isAlnum) };
const reUKey = { test: s => s.length === 2 && isAlnum(s.charCodeAt(0)) && isAlpha(s.charCodeAt(1)) };
const reTKey = { test: s => s.length === 2 && isAlpha(s.charCodeAt(0)) && isDigit(s.charCodeAt(1)) };
const reType = { test: s => s.split('-').every(p => sized(p, 3, 8, isAlnum)) };

/// A record with no prototype, with the properties of o. (The program can put setters on Object.prototype.)
function nullRecord(o) {
    return Object.assign(ObjectCreate(null), o);
}

/// An ordinary object with the properties of record r, defined (not set) in their order.
function plainObject(r) {
    const o = {};
    for (const k of Object.keys(r)) defineProperty(o, k, { value: r[k], writable: true, enumerable: true, configurable: true });
    return o;
}

/// Add v at the end of array a. (Array.prototype.push can be changed by the program.)
function append(a, v) {
    defineProperty(a, a.length, { value: v, writable: true, enumerable: true, configurable: true });
}

/// The parts of a language tag, or null when it is not structurally valid. Index i of parts starts the rest.
function parseLanguageId(parts, i, out) {
    if (i >= parts.length || !reLanguage.test(parts[i])) return -1;
    out.language = parts[i++].toLowerCase();
    if (i < parts.length && reScript.test(parts[i])) out.script = parts[i++];
    if (i < parts.length && reRegion.test(parts[i])) out.region = parts[i++];
    const seen = new Set();
    out.variants = [];
    while (i < parts.length && reVariant.test(parts[i])) {
        const v = parts[i++].toLowerCase();
        if (seen.has(v)) return -1;
        seen.add(v);
        append(out.variants, v);
    }
    return i;
}

function parseTag(tag) {
    if (tag.length === 0) return null;
    const parts = tag.split('-');
    const out = {};
    let i = parseLanguageId(parts, 0, out);
    if (i < 0) return null;
    const singletons = new Set();
    while (i < parts.length) {
        const s = parts[i].toLowerCase();
        if (s.length !== 1) return null;
        if (s === 'x') {
            if (i + 1 >= parts.length) return null;
            for (let j = i + 1; j < parts.length; j++) if (!reAlnum18.test(parts[j])) return null;
            return out;
        }
        if (singletons.has(s)) return null;
        singletons.add(s);
        i++;
        const start = i;
        if (s === 'u') {
            while (i < parts.length && reAlnum38.test(parts[i])) i++;
            while (i < parts.length && reUKey.test(parts[i])) {
                i++;
                while (i < parts.length && reAlnum38.test(parts[i])) i++;
            }
        } else if (s === 't') {
            if (i < parts.length && reLanguage.test(parts[i])) {
                i = parseLanguageId(parts, i, {});
                if (i < 0) return null;
            }
            while (i < parts.length && reTKey.test(parts[i])) {
                i++;
                const v = i;
                while (i < parts.length && reAlnum38.test(parts[i])) i++;
                if (i === v) return null;
            }
        } else {
            while (i < parts.length && reAlnum28.test(parts[i])) i++;
        }
        if (i === start) return null;
    }
    return out;
}

const canonicalCache = new Map();
/// The canonical form of a tag, or a RangeError.
function canonicalizeTag(tag) {
    let c = canonicalCache.get(tag);
    if (c !== undefined) return c;
    if (parseTag(tag) === null || (c = N.canonicalize(tag)) === undefined) throw new RangeError('invalid language tag: ' + tag);
    if (canonicalCache.size > 1000) canonicalCache.clear();
    canonicalCache.set(tag, c);
    return c;
}

function isLocaleObject(v) {
    return v !== null && typeof v === 'object' && localeSlots.has(v);
}

function canonicalizeLocaleList(locales) {
    if (locales === undefined) return [];
    if (locales === null) throw new TypeError('null is not an object');
    const seen = [];
    let O;
    if (typeof locales === 'string' || isLocaleObject(locales)) O = [locales];
    else O = Object(locales);
    const len = toLength(O.length);
    for (let k = 0; k < len; k++) {
        if (!(k in O)) continue;
        const v = O[k];
        if (typeof v !== 'string' && (typeof v !== 'object' || v === null)) throw new TypeError('locale value must be a string or object');
        const tag = isLocaleObject(v) ? localeSlots.get(v).locale : `${v}`;
        const c = canonicalizeTag(tag);
        if (!seen.includes(c)) append(seen, c);
    }
    return seen;
}

function toLength(v) {
    const n = Math.trunc(Number(v));
    if (!(n > 0)) return 0;
    return Math.min(n, Number.MAX_SAFE_INTEGER);
}

/// The tag without its -u- extension, and that extension's keywords.
function splitUnicodeExtension(tag) {
    const x = tag.indexOf('-x-');
    const head = x < 0 ? tag : tag.slice(0, x);
    const tail = x < 0 ? '' : tag.slice(x);
    const u = head.indexOf('-u-');
    if (u < 0) return { base: tag, keywords: null };
    // The extension ends at the next singleton.
    let end = head.length;
    for (let i = u + 2; i + 2 < head.length; i++) {
        if (head[i] === '-' && head[i + 2] === '-') {
            end = i;
            break;
        }
    }
    const ext = head.slice(u + 3, end).split('-');
    const keywords = new Map();
    let i = 0;
    while (i < ext.length && ext[i].length !== 2) i++;  // attributes
    while (i < ext.length) {
        const key = ext[i++];
        let value = '';
        while (i < ext.length && ext[i].length !== 2) value += (value === '' ? '' : '-') + ext[i++];
        if (!keywords.has(key)) keywords.set(key, value);
    }
    return { base: head.slice(0, u) + head.slice(end) + tail, keywords };
}

let availableSet = null;
let collatorSet = null;
function addTags(set, list) {
    for (const tag of list) {
        set.add(tag);
        // zh-Hans-CN is there as zh-CN too, as in JavaScriptCore.
        const p = tag.split('-');
        if (p.length === 3 && p[1].length === 4 && p[2].length <= 3) set.add(p[0] + '-' + p[2]);
    }
    return set;
}
function availableLocales(kind) {
    if (kind === 'collator') {
        if (collatorSet === null) collatorSet = addTags(new Set(), N.locales(true));
        return collatorSet;
    }
    if (availableSet === null) availableSet = addTags(new Set(), N.locales(false));
    return availableSet;
}

function bestAvailableLocale(set, locale) {
    let candidate = locale;
    for (;;) {
        if (set.has(candidate)) return candidate;
        let pos = candidate.lastIndexOf('-');
        if (pos < 0) return undefined;
        if (pos >= 2 && candidate[pos - 2] === '-') pos -= 2;
        candidate = candidate.slice(0, pos);
    }
}

// The values each Unicode extension key takes in a locale; the first is the default.
const allNumberingSystems = () => numberingSystems || (numberingSystems = N.supportedValues('numberingSystem'));
let numberingSystems = null;
function keyLocaleData(key, locale) {
    switch (key) {
        case 'nu': return [N.numberingSystem(locale), ...allNumberingSystems()];
        case 'ca': return N.keywordValues('ca', locale).filter(c => c !== 'islamic' && c !== 'islamic-rgsa');
        case 'co': return [null, ...N.keywordValues('co', locale).filter(c => c !== 'standard' && c !== 'search')];
        case 'kn': return ['false', 'true'];
        case 'kf': return ['false', 'lower', 'upper'];
        case 'hc': return [null, 'h11', 'h12', 'h23', 'h24'];
    }
    return [null];
}

/// The ICU locale of dataLocale with numbering system nu and calendar ca, when they are not the locale's own. (A -u-
/// extension costs ICU a one-time load of its keyword tables, some milliseconds.)
function icuLocaleOf(dataLocale, nu, ca) {
    let ext = '';
    if (ca !== undefined && ca !== keyLocaleData('ca', dataLocale)[0]) ext += '-ca-' + ca;
    if (nu !== N.numberingSystem(dataLocale)) ext += '-nu-' + nu;
    return ext === '' ? dataLocale : dataLocale + '-u' + ext;
}

// The calendar types that CLDR gives as aliases.
const calendarAliases = { islamicc: 'islamic-civil', 'ethiopic-amete-alem': 'ethioaa', gregorian: 'gregory' };

function resolveLocale(kind, requested, options, keys) {
    const set = availableLocales(kind);
    let found, keywords = null;
    for (const locale of requested) {
        const split = splitUnicodeExtension(locale);
        const best = bestAvailableLocale(set, split.base);
        if (best !== undefined) {
            found = best;
            keywords = split.keywords;
            break;
        }
    }
    if (found === undefined) found = DEFAULT_LOCALE;
    const result = ObjectCreate(null);
    result.locale = result.dataLocale = found;
    let addition = '';
    for (const key of keys) {
        const data = keyLocaleData(key, found);
        let value = data[0];
        let ext = '';
        if (keywords !== null && keywords.has(key)) {
            let requestedValue = keywords.get(key);
            if (key === 'ca') requestedValue = calendarAliases[requestedValue] || requestedValue;
            if (requestedValue !== '') {
                if (data.includes(requestedValue)) {
                    value = requestedValue;
                    ext = '-' + key + '-' + value;
                }
            } else if (data.includes('true')) {
                value = 'true';
                ext = '-' + key;
            }
        }
        if (options !== undefined && options[key] !== undefined) {
            let optionsValue = options[key];
            if (typeof optionsValue === 'string') {
                optionsValue = optionsValue.toLowerCase();
                if (optionsValue === '') optionsValue = 'true';
                if (key === 'ca') optionsValue = calendarAliases[optionsValue] || optionsValue;
            }
            if (data.includes(optionsValue) && optionsValue !== value) {
                value = optionsValue;
                ext = '';
            }
        }
        result[key] = value;
        addition += ext;
    }
    if (addition !== '') result.locale = found + '-u' + addition;
    return result;
}

function supportedLocales(kind, requested, options) {
    options = coerceOptions(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const set = availableLocales(kind);
    const out = [];
    for (const locale of requested)
        if (bestAvailableLocale(set, splitUnicodeExtension(locale).base) !== undefined) append(out, locale);
    return out;
}

// ---- options ----

function coerceOptions(options) {
    if (options === null) throw new TypeError('null is not an object');
    return options === undefined ? ObjectCreate(null) : Object(options);
}

function getOptionsObject(options) {
    if (options === undefined) return ObjectCreate(null);
    if (typeof options === 'object' && options !== null) return options;
    throw new TypeError('options argument is not an object or undefined');
}

function listOf(values) {
    const q = values.map(v => '"' + v + '"');
    if (q.length === 2) return q[0] + ' or ' + q[1];
    return q.slice(0, -1).join(', ') + ', or ' + q[q.length - 1];
}

function getOption(options, property, type, values, fallback) {
    let value = options[property];
    if (value === undefined) return fallback;
    if (type === 'boolean') return Boolean(value);
    value = `${value}`;
    if (values !== undefined && !values.includes(value)) throw new RangeError(property + ' must be either ' + listOf(values));
    return value;
}

function defaultNumberOption(value, minimum, maximum, fallback, property) {
    if (value === undefined) return fallback;
    value = Number(value);
    if (Number.isNaN(value) || value < minimum || value > maximum) throw new RangeError(property + ' is out of range');
    return Math.floor(value);
}

function getNumberOption(options, property, minimum, maximum, fallback) {
    return defaultNumberOption(options[property], minimum, maximum, fallback, property);
}

/// A value of a Unicode extension type (calendar, numberingSystem): 3 to 8 letters and digits, in parts.
function checkType(value, property) {
    if (value !== undefined && !reType.test(value)) throw new RangeError(property + ' is not a well-formed ' + property + ' value');
    return value;
}

// ---- the brand of each object ----

const localeSlots = new WeakMap();

function slotsOf(map, self, name, method) {
    const s = typeof self === 'object' && self !== null ? map.get(self) : undefined;
    if (s === undefined) throw new TypeError('Intl.' + name + '.prototype.' + method + " called on value that's not a" + (/^[AEIOU]/.test(name) ? 'n ' : ' ') + name);
    return s;
}

function setFunctionName(fn, name) {
    defineProperty(fn, 'name', { value: name, configurable: true });
    return fn;
}

/// Methods and getters of a class prototype, all non-enumerable as built-ins are.
function methods(proto, table) {
    for (const key of Reflect.ownKeys(table)) {
        const d = Object.getOwnPropertyDescriptor(table, key);
        d.enumerable = false;
        defineProperty(proto, key, d);
    }
}

function toStringTag(proto, tag) {
    defineProperty(proto, Symbol.toStringTag, { value: tag, configurable: true });
}

/// Make a constructor's prototype property read-only, as for built-ins.
function finishClass(C, length) {
    defineProperty(C, 'length', { value: length, configurable: true });
    defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
}

// ---- the legacy constructors (ECMA-402 4.3): Intl.NumberFormat.call(obj) keeps the formatter on obj ----

const FallbackSymbol = Symbol('IntlLegacyConstructedSymbol');

function protoFromCtor(newTarget, fallback) {
    const p = newTarget.prototype;
    return (typeof p === 'object' && p !== null) || typeof p === 'function' ? p : fallback;
}

function needNew(newTarget, name) {
    if (newTarget === undefined) throw new TypeError('calling ' + name + ' constructor without new is invalid');
}

// ---- Collator ----

const collatorSlots = new WeakMap();
let defaultCollator = null;

function Collator(locales, options) {
    const c = ObjectCreate(protoFromCtor(new.target === undefined ? Collator : new.target, Collator.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = coerceOptions(options);
    const usage = getOption(options, 'usage', 'string', ['sort', 'search'], 'sort');
    const localeMatcher = getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const collation = checkType(getOption(options, 'collation', 'string', undefined, undefined), 'collation');
    let numeric = getOption(options, 'numeric', 'boolean', undefined, undefined);
    if (numeric !== undefined) numeric = `${numeric}`;
    const caseFirst = getOption(options, 'caseFirst', 'string', ['upper', 'lower', 'false'], undefined);
    void localeMatcher;
    // A search collator takes no collation type (as in JSC).
    const r = usage === 'search'
        ? resolveLocale('collator', requested, { kn: numeric, kf: caseFirst }, ['kf', 'kn'])
        : resolveLocale('collator', requested, { co: collation, kn: numeric, kf: caseFirst }, ['co', 'kf', 'kn']);
    const s = nullRecord({
        locale: r.locale,
        usage,
        sensitivity: getOption(options, 'sensitivity', 'string', ['base', 'accent', 'case', 'variant'], 'variant'),
        ignorePunctuation: getOption(options, 'ignorePunctuation', 'boolean', undefined, undefined),
        collation: r.co == null ? 'default' : r.co,
        numeric: r.kn === 'true',
        caseFirst: r.kf,
        handle: null,
        compare: undefined,
    });
    if (s.ignorePunctuation === undefined) s.ignorePunctuation = r.dataLocale.split('-')[0] === 'th';
    const co = s.collation !== 'default' ? '-u-co-' + s.collation : usage === 'search' ? '-u-co-search' : '';
    s.handle = N.coll(r.dataLocale + co, s.sensitivity, s.caseFirst, s.numeric, s.ignorePunctuation);
    collatorSlots.set(c, s);
    return c;
}
finishClass(Collator, 0);
methods(Collator, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('collator', canonicalizeLocaleList(locales), options); },
});
methods(Collator.prototype, {
    get compare() {
        const s = slotsOf(collatorSlots, this, 'Collator', 'compare');
        if (s.compare === undefined) {
            const h = s.handle;
            s.compare = setFunctionName((x, y) => N.collCompare(h, `${x}`, `${y}`), '');
        }
        return s.compare;
    },
    resolvedOptions() {
        const s = slotsOf(collatorSlots, this, 'Collator', 'resolvedOptions');
        return {
            locale: s.locale, usage: s.usage, sensitivity: s.sensitivity, ignorePunctuation: s.ignorePunctuation,
            collation: s.collation, numeric: s.numeric, caseFirst: s.caseFirst,
        };
    },
});
toStringTag(Collator.prototype, 'Intl.Collator');

function localeCompare(a, b, locales, options) {
    if (locales === undefined && options === undefined) {
        if (defaultCollator === null) defaultCollator = collatorSlots.get(new Collator()).handle;
        return N.collCompare(defaultCollator, a, b);
    }
    return N.collCompare(collatorSlots.get(new Collator(locales, options)).handle, a, b);
}

// ---- number options (SetNumberFormatDigitOptions) and ICU skeletons ----

const roundingIncrements = [1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000];
const roundingModes = ['ceil', 'floor', 'expand', 'trunc', 'halfCeil', 'halfFloor', 'halfExpand', 'halfTrunc', 'halfEven'];

function setDigitOptions(s, options, mnfdDefault, mxfdDefault, notation) {
    const mnid = getNumberOption(options, 'minimumIntegerDigits', 1, 21, 1);
    let mnfd = options.minimumFractionDigits;
    let mxfd = options.maximumFractionDigits;
    let mnsd = options.minimumSignificantDigits;
    let mxsd = options.maximumSignificantDigits;
    s.minimumIntegerDigits = mnid;
    const roundingIncrement = getNumberOption(options, 'roundingIncrement', 1, 5000, 1);
    if (!roundingIncrements.includes(roundingIncrement))
        throw new RangeError('roundingIncrement must be one of 1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000');
    const roundingMode = getOption(options, 'roundingMode', 'string', roundingModes, 'halfExpand');
    const roundingPriority = getOption(options, 'roundingPriority', 'string', ['auto', 'morePrecision', 'lessPrecision'], 'auto');
    const trailingZeroDisplay = getOption(options, 'trailingZeroDisplay', 'string', ['auto', 'stripIfInteger'], 'auto');
    if (roundingIncrement !== 1) mxfdDefault = mnfdDefault;
    s.roundingIncrement = roundingIncrement;
    s.roundingMode = roundingMode;
    s.trailingZeroDisplay = trailingZeroDisplay;
    const hasSd = mnsd !== undefined || mxsd !== undefined;
    const hasFd = mnfd !== undefined || mxfd !== undefined;
    let needSd = true, needFd = true;
    if (roundingPriority === 'auto') {
        needSd = hasSd;
        if (needSd || (!hasFd && notation === 'compact')) needFd = false;
    }
    if (needSd) {
        if (hasSd) {
            mnsd = defaultNumberOption(mnsd, 1, 21, 1, 'minimumSignificantDigits');
            mxsd = defaultNumberOption(mxsd, mnsd, 21, 21, 'maximumSignificantDigits');
            s.minimumSignificantDigits = mnsd;
            s.maximumSignificantDigits = mxsd;
        } else {
            s.minimumSignificantDigits = 1;
            s.maximumSignificantDigits = 21;
        }
    }
    if (needFd) {
        if (hasFd) {
            mnfd = defaultNumberOption(mnfd, 0, 100, undefined, 'minimumFractionDigits');
            mxfd = defaultNumberOption(mxfd, 0, 100, undefined, 'maximumFractionDigits');
            if (mnfd === undefined) mnfd = Math.min(mnfdDefault, mxfd);
            else if (mxfd === undefined) mxfd = Math.max(mxfdDefault, mnfd);
            else if (mnfd > mxfd) throw new RangeError('Computed minimumFractionDigits is larger than maximumFractionDigits');
            s.minimumFractionDigits = mnfd;
            s.maximumFractionDigits = mxfd;
        } else {
            s.minimumFractionDigits = mnfdDefault;
            s.maximumFractionDigits = mxfdDefault;
        }
    }
    if (!needSd && !needFd) {
        s.minimumFractionDigits = 0;
        s.maximumFractionDigits = 0;
        s.minimumSignificantDigits = 1;
        s.maximumSignificantDigits = 2;
        s.roundingType = 'morePrecision';
        s.roundingPriority = 'morePrecision';
        s.compactRounding = true;
    } else if (roundingPriority === 'auto') {
        s.roundingType = hasSd ? 'significantDigits' : 'fractionDigits';
        s.roundingPriority = 'auto';
    } else {
        s.roundingType = roundingPriority;
        s.roundingPriority = roundingPriority;
    }
    if (roundingIncrement !== 1) {
        if (s.roundingType !== 'fractionDigits') throw new TypeError('rounding type is not fraction-digits while roundingIncrement is specified');
        if (s.maximumFractionDigits !== s.minimumFractionDigits) throw new RangeError('maximum and minimum fraction-digits are not equal while roundingIncrement is specified');
    }
}

const icuRoundingModes = {
    ceil: 'ceiling', floor: 'floor', expand: 'up', trunc: 'down', halfCeil: 'half-ceiling', halfFloor: 'half-floor',
    halfExpand: 'half-up', halfTrunc: 'half-down', halfEven: 'half-even',
};

function digitSkeleton(s) {
    let out = ' integer-width/*' + '0'.repeat(s.minimumIntegerDigits);
    let precision = '';
    if (s.roundingIncrement !== 1) {
        const digits = String(s.roundingIncrement);
        const mxfd = s.maximumFractionDigits;
        let inc;
        if (mxfd >= digits.length) inc = '0.' + '0'.repeat(mxfd - digits.length) + digits;
        else if (mxfd > 0) inc = digits.slice(0, digits.length - mxfd) + '.' + digits.slice(digits.length - mxfd);
        else inc = digits;
        precision = 'precision-increment/' + inc;
    } else {
        const fd = '.' + '0'.repeat(s.minimumFractionDigits) + '#'.repeat(s.maximumFractionDigits - s.minimumFractionDigits);
        const sd = '@'.repeat(s.minimumSignificantDigits) + '#'.repeat(s.maximumSignificantDigits - s.minimumSignificantDigits);
        if (s.roundingType === 'fractionDigits') precision = fd;
        else if (s.roundingType === 'significantDigits') precision = sd;
        else if (!s.compactRounding) precision = fd + '/' + sd + (s.roundingType === 'morePrecision' ? 'r' : 's');
    }
    if (s.trailingZeroDisplay === 'stripIfInteger') precision = (precision === '' ? 'precision-unlimited' : precision) + '/w';
    if (precision !== '') out += ' ' + precision;
    out += ' rounding-mode-' + icuRoundingModes[s.roundingMode];
    return out;
}

/// A value for ICU: a number, or an exact decimal string (a bigint, a numeric string).
function toIntlMathematicalValue(value) {
    let p = value;
    if (typeof p === 'object' && p !== null || typeof p === 'function') p = toPrimitiveNumber(p);
    if (typeof p === 'bigint') return p.toString();
    if (typeof p === 'string') return stringToDecimal(p);
    return Number(p);
}

function toPrimitiveNumber(o) {
    const exotic = o[Symbol.toPrimitive];
    if (exotic !== undefined && exotic !== null) {
        const r = exotic.call(o, 'number');
        if (typeof r !== 'object' || r === null) return r;
        throw new TypeError('Symbol.toPrimitive returned an object');
    }
    for (const name of ['valueOf', 'toString']) {
        const f = o[name];
        if (typeof f === 'function') {
            const r = f.call(o);
            if (typeof r !== 'object' && typeof r !== 'function' || r === null) return r;
        }
    }
    throw new TypeError('No default value');
}

const reDecimal = /^[+-]?(?:[0-9]+\.?[0-9]*|\.[0-9]+)(?:[eE][+-]?[0-9]+)?$/;
const reNonDecimal = /^0[xX][0-9a-fA-F]+$|^0[oO][0-7]+$|^0[bB][01]+$/;
function stringToDecimal(s) {
    s = s.trim();
    if (s === '') return 0;
    if (s === 'Infinity' || s === '+Infinity') return Infinity;
    if (s === '-Infinity') return -Infinity;
    if (reNonDecimal.test(s)) return BigInt(s).toString();
    if (!reDecimal.test(s)) return NaN;
    // A value past the double range is an infinity (StringToIntlMathematicalValue).
    const n = Number(s);
    if (!Number.isFinite(n)) return n;
    if (s[0] === '+') s = s.slice(1);
    if (s[0] === '.') s = '0' + s;
    else if (s.startsWith('-.')) s = '-0' + s.slice(1);
    return s.replace(/\.(?=[eE]|$)/, '');
}

function isNaNValue(x) {
    return typeof x === 'number' ? Number.isNaN(x) : false;
}

function decimalString(x) {
    if (typeof x === 'string') return x;
    if (Object.is(x, -0)) return '-0';
    return String(x);
}

const numberFieldTypes = ['integer', 'fraction', 'decimal', 'exponentSeparator', 'exponentMinusSign', 'exponentInteger', 'group',
    'currency', 'percentSign', 'percentSign', 'minusSign', 'unit', 'compact', 'approximatelySign'];

/// The parts of a formatted number from ICU's fields (category 2), with the source of each in a range (0x1002).
function numberParts(text, fields, x, withSource, unit, unitOnLiterals) {
    const n = text.length;
    const type = new Array(n).fill('literal');
    const source = withSource ? new Array(n).fill('shared') : null;
    const list = [];
    for (let i = 0; i < fields.length; i += 4) {
        const cat = fields[i], f = fields[i + 1], b = fields[i + 2], e = fields[i + 3];
        if (cat === 2) list.push([f, b, e]);
        else if (cat === 0x1002 && source !== null) for (let k = b; k < e; k++) source[k] = f === 0 ? 'startRange' : 'endRange';
    }
    list.sort((p, q) => p[1] - q[1] || (q[2] - q[1]) - (p[2] - p[1]));
    const special = typeof x === 'number' ? (Number.isNaN(x) ? 'nan' : !Number.isFinite(x) ? 'infinity' : null) : null;
    for (const [f, b, e] of list) {
        let t = numberFieldTypes[f] || 'literal';
        if (f === 10) t = text[b] === '+' ? 'plusSign' : 'minusSign';
        else if (f === 0 && special !== null) t = special;
        for (let k = b; k < e; k++) type[k] = t;
    }
    const out = [];
    let start = 0;
    for (let k = 1; k <= n; k++) {
        if (k < n && type[k] === type[start] && (source === null || source[k] === source[start])) continue;
        const part = { type: type[start], value: text.slice(start, k) };
        if (source !== null) part.source = source[start];
        if (unit !== undefined && (unitOnLiterals || type[start] !== 'literal')) part.unit = unit;
        out.push(part);
        start = k;
    }
    return out;
}

// ---- NumberFormat ----

/// A range of numbers. ICU 74 scales the single value of an approximate percent range twice: give it the values
/// already scaled.
function nfRange(s, x, y, parts) {
    let skeleton = s.skeleton;
    x = decimalString(x);
    y = decimalString(y);
    if (s.style === 'percent') {
        skeleton = skeleton.replace(' scale/100', '');
        x = times100(x);
        y = times100(y);
    }
    return N.nfRange(s.handle, s.icuLocale, skeleton, x, y, parts);
}

/// The percent sign of the unit "percent" is a unit part.
function unitPercent(s, parts) {
    if (s.style === 'unit') for (const p of parts) if (p.type === 'percentSign') p.type = 'unit';
    return parts;
}

function times100(d) {
    const m = /^(-?[0-9.]+)(?:[eE]([+-]?[0-9]+))?$/.exec(d);
    return m === null ? d : m[1] + 'E' + (Number(m[2] || 0) + 2);
}

const sanctionedUnits = ['acre', 'bit', 'byte', 'celsius', 'centimeter', 'day', 'degree', 'fahrenheit', 'fluid-ounce', 'foot', 'gallon',
    'gigabit', 'gigabyte', 'gram', 'hectare', 'hour', 'inch', 'kilobit', 'kilobyte', 'kilogram', 'kilometer', 'liter', 'megabit',
    'megabyte', 'meter', 'microsecond', 'mile', 'mile-scandinavian', 'milliliter', 'millimeter', 'millisecond', 'minute', 'month',
    'nanosecond', 'ounce', 'percent', 'petabyte', 'pound', 'second', 'stone', 'terabit', 'terabyte', 'week', 'yard', 'year'];

function isWellFormedUnit(unit) {
    if (sanctionedUnits.includes(unit)) return true;
    const i = unit.indexOf('-per-');
    if (i < 0) return false;
    return sanctionedUnits.includes(unit.slice(0, i)) && sanctionedUnits.includes(unit.slice(i + 5));
}

const nfSlots = new WeakMap();

function initializeNumberFormat(nf, locales, options) {
    const requested = canonicalizeLocaleList(locales);
    options = coerceOptions(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const numberingSystem = checkType(getOption(options, 'numberingSystem', 'string', undefined, undefined), 'numberingSystem');
    const r = resolveLocale('number', requested, { nu: numberingSystem }, ['nu']);
    const s = nullRecord({ locale: r.locale, dataLocale: r.dataLocale, numberingSystem: r.nu });
    // SetNumberFormatUnitOptions
    const style = getOption(options, 'style', 'string', ['decimal', 'percent', 'currency', 'unit'], 'decimal');
    s.style = style;
    let currency = getOption(options, 'currency', 'string', undefined, undefined);
    if (currency !== undefined && !sized(currency, 3, 3, isAlpha)) throw new RangeError('currency is not a well-formed currency code');
    if (style === 'currency' && currency === undefined) throw new TypeError('currency must be a string');
    const currencyDisplay = getOption(options, 'currencyDisplay', 'string', ['code', 'symbol', 'narrowSymbol', 'name'], 'symbol');
    const currencySign = getOption(options, 'currencySign', 'string', ['standard', 'accounting'], 'standard');
    const unit = getOption(options, 'unit', 'string', undefined, undefined);
    if (unit !== undefined && !isWellFormedUnit(unit)) throw new RangeError('unit is not a well-formed unit identifier');
    if (style === 'unit' && unit === undefined) throw new TypeError('unit must be a string');
    const unitDisplay = getOption(options, 'unitDisplay', 'string', ['short', 'narrow', 'long'], 'short');
    if (style === 'currency') {
        s.currency = currency.toUpperCase();
        s.currencyDisplay = currencyDisplay;
        s.currencySign = currencySign;
    }
    if (style === 'unit') {
        s.unit = unit;
        s.unitDisplay = unitDisplay;
    }
    const notation = getOption(options, 'notation', 'string', ['standard', 'scientific', 'engineering', 'compact'], 'standard');
    s.notation = notation;
    let mnfdDefault, mxfdDefault;
    if (style === 'currency' && notation === 'standard') {
        mnfdDefault = mxfdDefault = N.currencyDigits(s.currency);
    } else {
        mnfdDefault = 0;
        mxfdDefault = style === 'percent' ? 0 : 3;
    }
    setDigitOptions(s, options, mnfdDefault, mxfdDefault, notation);
    const compactDisplay = getOption(options, 'compactDisplay', 'string', ['short', 'long'], 'short');
    if (notation === 'compact') s.compactDisplay = compactDisplay;
    const defaultUseGrouping = notation === 'compact' ? 'min2' : 'auto';
    let useGrouping = options.useGrouping;
    if (useGrouping === undefined) useGrouping = defaultUseGrouping;
    else if (useGrouping === true) useGrouping = 'always';
    else if (!useGrouping) useGrouping = false;
    else {
        useGrouping = `${useGrouping}`;
        if (useGrouping === 'true' || useGrouping === 'false') useGrouping = defaultUseGrouping;
        else if (!['min2', 'auto', 'always'].includes(useGrouping)) throw new RangeError('useGrouping must be either true, false, "min2", "auto", or "always"');
    }
    s.useGrouping = useGrouping;
    s.signDisplay = getOption(options, 'signDisplay', 'string', ['auto', 'never', 'always', 'exceptZero', 'negative'], 'auto');
    s.icuLocale = icuLocaleOf(s.dataLocale, s.numberingSystem);
    s.skeleton = numberSkeleton(s);
    s.handle = N.nf(s.icuLocale, s.skeleton);
    s.boundFormat = undefined;
    nfSlots.set(nf, s);
    return nf;
}

function numberSkeleton(s) {
    let out = '';
    if (s.style === 'currency') {
        out += 'currency/' + s.currency;
        if (s.currencyDisplay === 'code') out += ' unit-width-iso-code';
        else if (s.currencyDisplay === 'narrowSymbol') out += ' unit-width-narrow';
        else if (s.currencyDisplay === 'name') out += ' unit-width-full-name';
    } else if (s.style === 'percent') {
        out += 'percent scale/100';
    } else if (s.style === 'unit') {
        out += 'unit/' + s.unit;
        out += s.unitDisplay === 'narrow' ? ' unit-width-narrow' : s.unitDisplay === 'long' ? ' unit-width-full-name' : ' unit-width-short';
    }
    out += digitSkeleton(s);
    if (s.notation === 'scientific') out += ' scientific';
    else if (s.notation === 'engineering') out += ' engineering';
    else if (s.notation === 'compact') out += s.compactDisplay === 'long' ? ' compact-long' : ' compact-short';
    const accounting = s.style === 'currency' && s.currencySign === 'accounting';
    switch (s.signDisplay) {
        case 'auto': if (accounting) out += ' sign-accounting'; break;
        case 'never': out += ' sign-never'; break;
        case 'always': out += accounting ? ' sign-accounting-always' : ' sign-always'; break;
        case 'exceptZero': out += accounting ? ' sign-accounting-except-zero' : ' sign-except-zero'; break;
        case 'negative': out += accounting ? ' sign-accounting-negative' : ' sign-negative'; break;
    }
    if (s.useGrouping === false) out += ' group-off';
    else if (s.useGrouping === 'min2') out += ' group-min2';
    else if (s.useGrouping === 'always') out += ' group-on-aligned';
    else out += ' group-auto';
    return out.trim();
}

function NumberFormat(locales, options) {
    const nf = ObjectCreate(protoFromCtor(new.target === undefined ? NumberFormat : new.target, NumberFormat.prototype));
    initializeNumberFormat(nf, locales, options);
    if (new.target === undefined && this !== undefined && this !== null && Object.prototype.isPrototypeOf.call(NumberFormat.prototype, Object(this))) {
        defineProperty(this, FallbackSymbol, { value: nf, writable: false, enumerable: false, configurable: false });
        return this;
    }
    return nf;
}
finishClass(NumberFormat, 0);

function unwrapNumberFormat(self, method) {
    if (typeof self === 'object' && self !== null && !nfSlots.has(self) && Object.prototype.isPrototypeOf.call(NumberFormat.prototype, self))
        self = self[FallbackSymbol];
    return slotsOf(nfSlots, self, 'NumberFormat', method);
}

function formatNumberValue(s, x) {
    return N.nfFormat(s.handle, x, false);
}

function rangeValues(start, end) {
    if (start === undefined || end === undefined) throw new TypeError('start or end is undefined');
    const x = toIntlMathematicalValue(start), y = toIntlMathematicalValue(end);
    if (isNaNValue(x) || isNaNValue(y)) throw new RangeError('Passed numbers are out of range');
    return [x, y];
}

methods(NumberFormat, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('number', canonicalizeLocaleList(locales), options); },
});
methods(NumberFormat.prototype, {
    get format() {
        const s = unwrapNumberFormat(this, 'format');
        if (s.boundFormat === undefined) s.boundFormat = setFunctionName(value => formatNumberValue(s, toIntlMathematicalValue(value)), '');
        return s.boundFormat;
    },
    formatToParts(value) {
        const s = unwrapNumberFormat(this, 'formatToParts');
        const x = toIntlMathematicalValue(value);
        const [text, fields] = N.nfFormat(s.handle, x, true);
        return unitPercent(s, numberParts(text, fields, x, false));
    },
    formatRange(start, end) {
        const s = slotsOf(nfSlots, this, 'NumberFormat', 'formatRange');
        const [x, y] = rangeValues(start, end);
        return nfRange(s, x, y, false);
    },
    formatRangeToParts(start, end) {
        const s = slotsOf(nfSlots, this, 'NumberFormat', 'formatRangeToParts');
        const [x, y] = rangeValues(start, end);
        const [text, fields] = nfRange(s, x, y, true);
        return unitPercent(s, numberParts(text, fields, 0, true));
    },
    resolvedOptions() {
        const s = unwrapNumberFormat(this, 'resolvedOptions');
        const o = nullRecord({ locale: s.locale, numberingSystem: s.numberingSystem, style: s.style });
        if (s.style === 'currency') {
            o.currency = s.currency;
            o.currencyDisplay = s.currencyDisplay;
            o.currencySign = s.currencySign;
        }
        if (s.style === 'unit') {
            o.unit = s.unit;
            o.unitDisplay = s.unitDisplay;
        }
        digitResolvedOptions(s, o);
        o.useGrouping = s.useGrouping;
        o.notation = s.notation;
        if (s.notation === 'compact') o.compactDisplay = s.compactDisplay;
        o.signDisplay = s.signDisplay;
        o.roundingIncrement = s.roundingIncrement;
        o.roundingMode = s.roundingMode;
        o.roundingPriority = s.roundingPriority;
        o.trailingZeroDisplay = s.trailingZeroDisplay;
        return plainObject(o);
    },
});
toStringTag(NumberFormat.prototype, 'Intl.NumberFormat');

function digitResolvedOptions(s, o) {
    o.minimumIntegerDigits = s.minimumIntegerDigits;
    if (s.roundingType !== 'significantDigits') {
        o.minimumFractionDigits = s.minimumFractionDigits;
        o.maximumFractionDigits = s.maximumFractionDigits;
    }
    if (s.roundingType !== 'fractionDigits') {
        o.minimumSignificantDigits = s.minimumSignificantDigits;
        o.maximumSignificantDigits = s.maximumSignificantDigits;
    }
}

let defaultNumberFormat = null;
function numberToLocaleString(x, locales, options) {
    if (locales === undefined && options === undefined) {
        if (defaultNumberFormat === null) defaultNumberFormat = nfSlots.get(new NumberFormat());
        return formatNumberValue(defaultNumberFormat, x);
    }
    return formatNumberValue(nfSlots.get(new NumberFormat(locales, options)), x);
}

// ---- PluralRules ----

const prSlots = new WeakMap();
const pluralOrder = ['zero', 'one', 'two', 'few', 'many', 'other'];

function PluralRules(locales, options) {
    needNew(new.target, 'PluralRules');
    const pr = ObjectCreate(protoFromCtor(new.target, PluralRules.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = coerceOptions(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const type = getOption(options, 'type', 'string', ['cardinal', 'ordinal'], 'cardinal');
    const notation = getOption(options, 'notation', 'string', ['standard', 'scientific', 'engineering', 'compact'], 'standard');
    const compactDisplay = getOption(options, 'compactDisplay', 'string', ['short', 'long'], 'short');
    const s = nullRecord({ type, notation });
    if (notation === 'compact') s.compactDisplay = compactDisplay;
    setDigitOptions(s, options, 0, 3, notation);
    const r = resolveLocale('plural', requested, undefined, []);
    s.locale = r.locale;
    s.icuLocale = r.dataLocale;
    let skeleton = digitSkeleton(s);
    if (notation === 'scientific') skeleton += ' scientific';
    else if (notation === 'engineering') skeleton += ' engineering';
    else if (notation === 'compact') skeleton += compactDisplay === 'long' ? ' compact-long' : ' compact-short';
    s.skeleton = skeleton.trim();
    s.handle = N.pr(s.icuLocale, type, s.skeleton);
    prSlots.set(pr, s);
    return pr;
}
finishClass(PluralRules, 0);
methods(PluralRules, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('plural', canonicalizeLocaleList(locales), options); },
});
methods(PluralRules.prototype, {
    select(value) {
        const s = slotsOf(prSlots, this, 'PluralRules', 'select');
        return N.prSelect(s.handle, Number(value));
    },
    selectRange(start, end) {
        const s = slotsOf(prSlots, this, 'PluralRules', 'selectRange');
        if (start === undefined || end === undefined) throw new TypeError('start or end is undefined');
        const x = Number(start), y = Number(end);
        if (Number.isNaN(x) || Number.isNaN(y)) throw new RangeError('Passed numbers are out of range');
        return N.prRange(s.handle, s.icuLocale, s.skeleton, decimalString(x), decimalString(y));
    },
    resolvedOptions() {
        const s = slotsOf(prSlots, this, 'PluralRules', 'resolvedOptions');
        const o = nullRecord({ locale: s.locale, type: s.type, notation: s.notation });
        if (s.compactDisplay !== undefined) o.compactDisplay = s.compactDisplay;
        digitResolvedOptions(s, o);
        const categories = N.prCategories(s.handle);
        o.pluralCategories = pluralOrder.filter(c => categories.includes(c));
        o.roundingIncrement = s.roundingIncrement;
        o.roundingMode = s.roundingMode;
        o.roundingPriority = s.roundingPriority;
        o.trailingZeroDisplay = s.trailingZeroDisplay;
        return plainObject(o);
    },
});
toStringTag(PluralRules.prototype, 'Intl.PluralRules');

// ---- DateTimeFormat ----

const dtfSlots = new WeakMap();
const dateFields = ['weekday', 'era', 'year', 'month', 'day', 'dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits', 'timeZoneName'];
const fieldValues = {
    weekday: ['narrow', 'short', 'long'],
    era: ['narrow', 'short', 'long'],
    year: ['2-digit', 'numeric'],
    month: ['2-digit', 'numeric', 'narrow', 'short', 'long'],
    day: ['2-digit', 'numeric'],
    dayPeriod: ['narrow', 'short', 'long'],
    hour: ['2-digit', 'numeric'],
    minute: ['2-digit', 'numeric'],
    second: ['2-digit', 'numeric'],
    timeZoneName: ['short', 'long', 'shortOffset', 'longOffset', 'shortGeneric', 'longGeneric'],
};
const styleNumbers = { full: 0, long: 1, medium: 2, short: 3 };
const hourChars = { h11: 'K', h12: 'h', h23: 'H', h24: 'k' };
const hourCycleOf = { K: 'h11', h: 'h12', H: 'h23', k: 'h24' };

/// "+01:00" for an offset time zone ("+01", "+0100", "-05:30"), or undefined.
function offsetZone(name) {
    if (name[0] !== '+' && name[0] !== '-') return undefined;
    const m = /^([+-])([01][0-9]|2[0-3])(?::?([0-5][0-9]))?$/.exec(name);
    if (m === null) return undefined;
    return (m[1] === '-' && m[2] === '00' && (m[3] === undefined || m[3] === '00') ? '+' : m[1]) + m[2] + ':' + (m[3] || '00');
}

// The links that ICU adds to the IANA names (icu4c/source/tools/tzcode/icuzones).
const icuOnlyZones = new Set(['ACT', 'AET', 'AGT', 'ART', 'AST', 'BET', 'BST', 'CAT', 'CNT', 'CST', 'CTT', 'EAT', 'ECT', 'IET',
    'IST', 'JST', 'MIT', 'NET', 'NST', 'PLT', 'PNT', 'PRT', 'PST', 'SST', 'VST']);

function defaultTimeZone() {
    const id = N.hostZone();
    return id === 'Etc/UTC' || id === 'Etc/GMT' || id === 'GMT' ? 'UTC' : id;
}

function resolveTimeZone(value) {
    if (value === undefined) return defaultTimeZone();
    const name = `${value}`;
    const offset = offsetZone(name);
    if (offset !== undefined) return offset;
    if (name.toLowerCase() === 'utc') return 'UTC';
    const id = N.zone(name);
    if (id === undefined || id === 'Factory' || id === 'Etc/Unknown' || icuOnlyZones.has(id)) throw new RangeError('invalid time zone: ' + name);
    return id;
}

function icuZone(timeZone) {
    return timeZone[0] === '+' || timeZone[0] === '-' ? 'GMT' + timeZone : timeZone;
}

/// Replace each hour field of a pattern (outside quotes) with the letter of the hour cycle hc.
function replaceHourCycle(pattern, hc) {
    const c = hourChars[hc];
    let out = '', quoted = false;
    for (const ch of pattern) {
        if (ch === "'") quoted = !quoted;
        out += !quoted && (ch === 'h' || ch === 'H' || ch === 'k' || ch === 'K') ? c : ch;
    }
    return out;
}

/// Replace the AM/PM field of a pattern (outside quotes) with field.
function replaceAmPm(pattern, field) {
    let out = '', quoted = false;
    for (let i = 0; i < pattern.length; i++) {
        const ch = pattern[i];
        if (ch === "'") quoted = !quoted;
        if (quoted || ch !== 'a') { out += ch; continue; }
        while (pattern[i + 1] === 'a') i++;
        out += field;
    }
    return out;
}

/// The letter and length of each field of a pattern, outside quotes.
function patternFields(pattern) {
    const out = [];
    let quoted = false;
    for (let i = 0; i < pattern.length; i++) {
        const ch = pattern[i];
        if (ch === "'") {
            quoted = !quoted;
            continue;
        }
        if (quoted || !isAlpha(ch.charCodeAt(0))) continue;
        let j = i + 1;
        while (j < pattern.length && pattern[j] === ch) j++;
        append(out, [ch, j - i]);
        i = j - 1;
    }
    return out;
}

function hourCycleOfLocale(locale, twelve) {
    // The locale's own 12-hour or 24-hour cycle: the hour letter of its pattern for that skeleton.
    const p = N.bestPattern(locale, twelve ? 'h' : 'H');
    for (const [ch] of patternFields(p)) if (hourCycleOf[ch]) return hourCycleOf[ch];
    return twelve ? 'h12' : 'h23';
}

function createDateTimeFormat(newTarget, locales, options, required, defaults) {
    const dtf = ObjectCreate(protoFromCtor(newTarget, DateTimeFormat.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = coerceOptions(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const calendar = checkType(getOption(options, 'calendar', 'string', undefined, undefined), 'calendar');
    const numberingSystem = checkType(getOption(options, 'numberingSystem', 'string', undefined, undefined), 'numberingSystem');
    const hour12 = getOption(options, 'hour12', 'boolean', undefined, undefined);
    let hourCycle = getOption(options, 'hourCycle', 'string', ['h11', 'h12', 'h23', 'h24'], undefined);
    if (hour12 !== undefined) hourCycle = null;
    const r = resolveLocale('date', requested, { ca: calendar, nu: numberingSystem, hc: hourCycle }, ['ca', 'hc', 'nu']);
    // (Records have no prototype: the program can put setters on Object.prototype.)
    const s = ObjectCreate(null);
    s.locale = r.locale;
    s.calendar = r.ca;
    s.numberingSystem = r.nu;
    s.timeZone = resolveTimeZone(options.timeZone);
    const opt = ObjectCreate(null);
    let explicit = false;
    for (const field of dateFields) {
        let value;
        if (field === 'fractionalSecondDigits') value = getNumberOption(options, field, 1, 3, undefined);
        else value = getOption(options, field, 'string', fieldValues[field], undefined);
        opt[field] = value;
        if (value !== undefined) explicit = true;
    }
    getOption(options, 'formatMatcher', 'string', ['basic', 'best fit'], 'best fit');
    const dateStyle = getOption(options, 'dateStyle', 'string', ['full', 'long', 'medium', 'short'], undefined);
    const timeStyle = getOption(options, 'timeStyle', 'string', ['full', 'long', 'medium', 'short'], undefined);
    const icuLocale = icuLocaleOf(r.dataLocale, s.numberingSystem, s.calendar);
    s.icuLocale = icuLocale;
    // The hour cycle asked for, if any: hour12 takes the locale's own cycle of 12 or 24 hours.
    let hc = r.hc;
    if (hour12 === true) hc = hourCycleOfLocale(icuLocale, true);
    else if (hour12 === false) hc = hourCycleOfLocale(icuLocale, false);
    let pattern;
    if (dateStyle !== undefined || timeStyle !== undefined) {
        if (explicit) throw new TypeError('dateStyle and timeStyle may not be used with other DateTimeFormat options');
        if (required === 'date' && timeStyle !== undefined) throw new TypeError('timeStyle is not allowed in toLocaleDateString');
        if (required === 'time' && dateStyle !== undefined) throw new TypeError('dateStyle is not allowed in toLocaleTimeString');
        s.dateStyle = dateStyle;
        s.timeStyle = timeStyle;
        pattern = N.stylePattern(icuLocale, dateStyle === undefined ? -1 : styleNumbers[dateStyle], timeStyle === undefined ? -1 : styleNumbers[timeStyle], icuZone(s.timeZone));
        if (hc != null && timeStyle !== undefined) {
            let skeleton = '';
            for (const ch of N.skeleton(pattern)) skeleton += 'hHkKjJC'.includes(ch) ? hourChars[hc] : ch;
            pattern = replaceHourCycle(N.bestPattern(icuLocale, skeleton), hc);
        }
    } else {
        let needDefaults = true;
        if (required === 'date' || required === 'any')
            for (const f of ['weekday', 'year', 'month', 'day']) if (opt[f] !== undefined) needDefaults = false;
        if (required === 'time' || required === 'any')
            for (const f of ['dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits']) if (opt[f] !== undefined) needDefaults = false;
        if (needDefaults && (defaults === 'date' || defaults === 'all')) opt.year = opt.month = opt.day = 'numeric';
        if (needDefaults && (defaults === 'time' || defaults === 'all')) opt.hour = opt.minute = opt.second = 'numeric';
        let skeleton = '';
        const pick = (v, map) => (v === undefined ? '' : map[v]);
        skeleton += pick(opt.weekday, { narrow: 'EEEEE', short: 'EEE', long: 'EEEE' });
        skeleton += pick(opt.era, { narrow: 'GGGGG', short: 'GGG', long: 'GGGG' });
        skeleton += pick(opt.year, { '2-digit': 'yy', numeric: 'y' });
        skeleton += pick(opt.month, { '2-digit': 'MM', numeric: 'M', narrow: 'MMMMM', short: 'MMM', long: 'MMMM' });
        skeleton += pick(opt.day, { '2-digit': 'dd', numeric: 'd' });
        skeleton += pick(opt.dayPeriod, { narrow: 'BBBBB', short: 'B', long: 'BBBB' });
        if (opt.hour !== undefined) {
            const c = hc != null ? hourChars[hc] : 'j';
            skeleton += opt.hour === '2-digit' ? c + c : c;
        }
        skeleton += pick(opt.minute, { '2-digit': 'mm', numeric: 'm' });
        skeleton += pick(opt.second, { '2-digit': 'ss', numeric: 's' });
        if (opt.fractionalSecondDigits !== undefined) skeleton += 'S'.repeat(opt.fractionalSecondDigits);
        skeleton += pick(opt.timeZoneName, { short: 'z', long: 'zzzz', shortOffset: 'O', longOffset: 'OOOO', shortGeneric: 'v', longGeneric: 'vvvv' });
        pattern = N.bestPattern(icuLocale, skeleton);
        if (hc != null) pattern = replaceHourCycle(pattern, hc);
        // With an hour, ICU gives AM and PM: show the day period that was asked for in their place.
        if (opt.dayPeriod !== undefined) pattern = replaceAmPm(pattern, pick(opt.dayPeriod, { narrow: 'BBBBB', short: 'B', long: 'BBBB' }));
    }
    s.pattern = pattern;
    // What the pattern shows, for resolvedOptions.
    for (const [ch, n] of patternFields(pattern)) {
        switch (ch) {
            case 'G': s.era = n <= 3 ? 'short' : n === 4 ? 'long' : 'narrow'; break;
            case 'y': case 'Y': case 'u': case 'U': case 'r': s.year = n === 2 ? '2-digit' : 'numeric'; break;
            case 'M': case 'L': s.month = ['numeric', '2-digit', 'short', 'long', 'narrow'][Math.min(n, 5) - 1]; break;
            case 'E': s.weekday = n <= 3 ? 'short' : n === 4 ? 'long' : n === 5 ? 'narrow' : 'short'; break;
            case 'c': case 'e': if (n >= 3) s.weekday = n === 3 ? 'short' : n === 4 ? 'long' : n === 5 ? 'narrow' : 'short'; break;
            case 'd': s.day = n === 2 ? '2-digit' : 'numeric'; break;
            case 'b': case 'B': if (opt.dayPeriod !== undefined) s.dayPeriod = n <= 3 ? 'short' : n === 4 ? 'long' : 'narrow'; break;
            case 'h': case 'H': case 'k': case 'K':
                s.hour = n === 2 ? '2-digit' : 'numeric';
                s.hourCycle = hourCycleOf[ch];
                break;
            case 'm': s.minute = n === 2 ? '2-digit' : 'numeric'; break;
            case 's': s.second = n === 2 ? '2-digit' : 'numeric'; break;
            case 'S': s.fractionalSecondDigits = n; break;
            case 'z': s.timeZoneName = n <= 3 ? 'short' : 'long'; break;
            case 'O': s.timeZoneName = n === 1 ? 'shortOffset' : 'longOffset'; break;
            case 'v': s.timeZoneName = n === 1 ? 'shortGeneric' : 'longGeneric'; break;
        }
    }
    s.handle = N.dtf(icuLocale, pattern, icuZone(s.timeZone));
    s.boundFormat = undefined;
    dtfSlots.set(dtf, s);
    return dtf;
}

function DateTimeFormat(locales, options) {
    const dtf = createDateTimeFormat(new.target === undefined ? DateTimeFormat : new.target, locales, options, 'any', 'date');
    if (new.target === undefined && this !== undefined && this !== null && Object.prototype.isPrototypeOf.call(DateTimeFormat.prototype, Object(this))) {
        defineProperty(this, FallbackSymbol, { value: dtf, writable: false, enumerable: false, configurable: false });
        return this;
    }
    return dtf;
}
finishClass(DateTimeFormat, 0);

function unwrapDateTimeFormat(self, method) {
    if (typeof self === 'object' && self !== null && !dtfSlots.has(self) && Object.prototype.isPrototypeOf.call(DateTimeFormat.prototype, self))
        self = self[FallbackSymbol];
    return slotsOf(dtfSlots, self, 'DateTimeFormat', method);
}

function timeClip(t) {
    if (!Number.isFinite(t) || Math.abs(t) > 8.64e15) return NaN;
    return Math.trunc(t) + 0;
}

function dateValue(date, what) {
    const x = date === undefined ? Date.now() : timeClip(Number(date));
    if (Number.isNaN(x)) throw new RangeError('date value is not finite in DateTimeFormat ' + what + '()');
    return x;
}

const dateFieldTypes = [];
{
    const set = (type, ...ids) => { for (const id of ids) dateFieldTypes[id] = type; };
    set('era', 0);
    set('year', 1, 20);
    set('month', 2, 26);
    set('day', 3);
    set('hour', 4, 5, 15, 16);
    set('minute', 6);
    set('second', 7);
    set('fractionalSecond', 8);
    set('weekday', 9, 11, 19, 25);
    set('dayPeriod', 14, 35, 36);
    set('timeZoneName', 17, 23, 24, 29, 31, 32, 33);
    set('yearName', 30);
    set('relatedYear', 34);
}

/// The parts of a formatted date from ICU's fields (category 1), with the source of each in a range (0x1005).
function dateParts(text, fields, withSource) {
    const list = [];
    const spans = [];
    for (let i = 0; i < fields.length; i += 4) {
        if (fields[i] === 1) list.push([fields[i + 1], fields[i + 2], fields[i + 3]]);
        else if (fields[i] === 0x1005) spans.push([fields[i + 1], fields[i + 2], fields[i + 3]]);
    }
    list.sort((p, q) => p[1] - q[1]);
    const sourceAt = k => {
        for (const [f, b, e] of spans) if (k >= b && k < e) return f === 0 ? 'startRange' : 'endRange';
        return 'shared';
    };
    const out = [];
    const push = (type, b, e) => {
        if (e <= b) return;
        if (!withSource) {
            out.push({ type, value: text.slice(b, e) });
            return;
        }
        // A literal may cross the edge of a span: split it there.
        let start = b;
        for (let k = b + 1; k <= e; k++) {
            if (k < e && sourceAt(k) === sourceAt(start)) continue;
            out.push({ type, value: text.slice(start, k), source: sourceAt(start) });
            start = k;
        }
    };
    let at = 0;
    for (const [f, b, e] of list) {
        if (b < at) continue;
        push('literal', at, b);
        push(dateFieldTypes[f] || 'literal', b, e);
        at = e;
    }
    push('literal', at, text.length);
    // Adjacent literals become one.
    const merged = [];
    for (const p of out) {
        const last = merged[merged.length - 1];
        if (last !== undefined && last.type === 'literal' && p.type === 'literal' && last.source === p.source) last.value += p.value;
        else merged.push(p);
    }
    return merged;
}

function formatDate(s, x) {
    return plainSpaces(N.dtfFormat(s.handle, x, false));
}

/// JSC shows the narrow no-break space and the thin space of ICU's date patterns as plain spaces.
const reNarrowSpace = /[\u202f\u2009]/g;
function plainSpaces(r) {
    if (r === undefined) return r;
    if (typeof r === 'string') return r.replace(reNarrowSpace, ' ');
    r[0] = r[0].replace(reNarrowSpace, ' ');
    return r;
}

function rangeDates(s, startDate, endDate, what) {
    if (startDate === undefined || endDate === undefined) throw new TypeError('startDate or endDate is undefined');
    const x = timeClip(Number(startDate)), y = timeClip(Number(endDate));
    if (Number.isNaN(x) || Number.isNaN(y)) throw new RangeError('date value is not finite in DateTimeFormat ' + what + '()');
    return plainSpaces(N.dtfRange(s.handle, s.icuLocale, N.skeleton(s.pattern), icuZone(s.timeZone), x, y));
}

methods(DateTimeFormat, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('date', canonicalizeLocaleList(locales), options); },
});
methods(DateTimeFormat.prototype, {
    get format() {
        const s = unwrapDateTimeFormat(this, 'format');
        if (s.boundFormat === undefined) s.boundFormat = setFunctionName(date => formatDate(s, dateValue(date, 'format')), '');
        return s.boundFormat;
    },
    formatToParts(date) {
        const s = unwrapDateTimeFormat(this, 'formatToParts');
        const [text, fields] = plainSpaces(N.dtfFormat(s.handle, dateValue(date, 'formatToParts'), true));
        return dateParts(text, fields, false);
    },
    formatRange(startDate, endDate) {
        const s = slotsOf(dtfSlots, this, 'DateTimeFormat', 'formatRange');
        const r = rangeDates(s, startDate, endDate, 'formatRange');
        return r === undefined ? formatDate(s, timeClip(Number(startDate))) : r[0];
    },
    formatRangeToParts(startDate, endDate) {
        const s = slotsOf(dtfSlots, this, 'DateTimeFormat', 'formatRangeToParts');
        const r = rangeDates(s, startDate, endDate, 'formatRangeToParts');
        if (r === undefined) {
            const [text, fields] = plainSpaces(N.dtfFormat(s.handle, timeClip(Number(startDate)), true));
            return dateParts(text, fields, false).map(p => ({ type: p.type, value: p.value, source: 'shared' }));
        }
        return dateParts(r[0], r[1], true);
    },
    resolvedOptions() {
        const s = unwrapDateTimeFormat(this, 'resolvedOptions');
        const o = nullRecord({ locale: s.locale, calendar: s.calendar, numberingSystem: s.numberingSystem, timeZone: s.timeZone });
        if (s.hourCycle !== undefined) {
            o.hourCycle = s.hourCycle;
            o.hour12 = s.hourCycle === 'h11' || s.hourCycle === 'h12';
        }
        if (s.dateStyle !== undefined || s.timeStyle !== undefined) {
            if (s.dateStyle !== undefined) o.dateStyle = s.dateStyle;
            if (s.timeStyle !== undefined) o.timeStyle = s.timeStyle;
            return plainObject(o);
        }
        for (const f of dateFields) if (s[f] !== undefined) o[f] = s[f];
        return plainObject(o);
    },
});
toStringTag(DateTimeFormat.prototype, 'Intl.DateTimeFormat');

const defaultDateFormats = {};
function dateToLocaleString(t, locales, options, required, defaults) {
    if (Number.isNaN(t)) return 'Invalid Date';
    if (locales === undefined && options === undefined) {
        const key = required + defaults;
        let s = defaultDateFormats[key];
        if (s === undefined) s = defaultDateFormats[key] = dtfSlots.get(createDateTimeFormat(DateTimeFormat, undefined, undefined, required, defaults));
        // A program that sets TZ moves the default zone.
        if (s.timeZone !== defaultTimeZone()) {
            s = defaultDateFormats[key] = dtfSlots.get(createDateTimeFormat(DateTimeFormat, undefined, undefined, required, defaults));
        }
        return formatDate(s, t);
    }
    return formatDate(dtfSlots.get(createDateTimeFormat(DateTimeFormat, locales, options, required, defaults)), t);
}

// ---- RelativeTimeFormat ----

const rtfSlots = new WeakMap();
const relativeUnits = { second: 7, minute: 6, hour: 5, day: 4, week: 3, month: 2, quarter: 1, year: 0 };

function RelativeTimeFormat(locales, options) {
    needNew(new.target, 'RelativeTimeFormat');
    const rtf = ObjectCreate(protoFromCtor(new.target, RelativeTimeFormat.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = coerceOptions(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const numberingSystem = checkType(getOption(options, 'numberingSystem', 'string', undefined, undefined), 'numberingSystem');
    const r = resolveLocale('relative', requested, { nu: numberingSystem }, ['nu']);
    const s = nullRecord({
        locale: r.locale,
        style: getOption(options, 'style', 'string', ['long', 'short', 'narrow'], 'long'),
        numeric: getOption(options, 'numeric', 'string', ['always', 'auto'], 'always'),
        numberingSystem: r.nu,
    });
    s.handle = N.rtf(icuLocaleOf(r.dataLocale, s.numberingSystem), s.style);
    rtfSlots.set(rtf, s);
    return rtf;
}
finishClass(RelativeTimeFormat, 0);

function relativeArgs(value, unit) {
    const v = Number(value);
    let u = `${unit}`;
    if (!Number.isFinite(v)) throw new RangeError('number argument must be finite');
    if (u.endsWith('s')) u = u.slice(0, -1);
    if (!Object.prototype.hasOwnProperty.call(relativeUnits, u)) throw new RangeError('unit argument is not a recognized unit type');
    return [v, u];
}

methods(RelativeTimeFormat, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('relative', canonicalizeLocaleList(locales), options); },
});
methods(RelativeTimeFormat.prototype, {
    format(value, unit) {
        const s = slotsOf(rtfSlots, this, 'RelativeTimeFormat', 'format');
        const [v, u] = relativeArgs(value, unit);
        return N.rtfFormat(s.handle, v, relativeUnits[u], s.numeric === 'always', false);
    },
    formatToParts(value, unit) {
        const s = slotsOf(rtfSlots, this, 'RelativeTimeFormat', 'formatToParts');
        const [v, u] = relativeArgs(value, unit);
        const [text, fields] = N.rtfFormat(s.handle, v, relativeUnits[u], s.numeric === 'always', true);
        return numberParts(text, fields, v, false, u);
    },
    resolvedOptions() {
        const s = slotsOf(rtfSlots, this, 'RelativeTimeFormat', 'resolvedOptions');
        return { locale: s.locale, style: s.style, numeric: s.numeric, numberingSystem: s.numberingSystem };
    },
});
toStringTag(RelativeTimeFormat.prototype, 'Intl.RelativeTimeFormat');

// ---- ListFormat ----

const lfSlots = new WeakMap();

function ListFormat(locales, options) {
    needNew(new.target, 'ListFormat');
    const lf = ObjectCreate(protoFromCtor(new.target, ListFormat.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = getOptionsObject(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const r = resolveLocale('list', requested, undefined, []);
    const s = nullRecord({
        locale: r.locale,
        type: getOption(options, 'type', 'string', ['conjunction', 'disjunction', 'unit'], 'conjunction'),
        style: getOption(options, 'style', 'string', ['long', 'short', 'narrow'], 'long'),
    });
    s.handle = N.lf(r.dataLocale, s.type, s.style);
    lfSlots.set(lf, s);
    return lf;
}
finishClass(ListFormat, 0);

function stringList(iterable) {
    if (iterable === undefined) return [];
    const out = [];
    for (const v of iterable) {
        if (typeof v !== 'string') throw new TypeError('Iterable passed to ListFormat includes non String');
        out.push(v);
    }
    return out;
}

function listParts(text, fields) {
    const elements = [];
    for (let i = 0; i < fields.length; i += 4) if (fields[i] === 3 && fields[i + 1] === 1) elements.push([fields[i + 2], fields[i + 3]]);
    elements.sort((p, q) => p[0] - q[0]);
    const out = [];
    let at = 0;
    for (const [b, e] of elements) {
        if (b > at) out.push({ type: 'literal', value: text.slice(at, b) });
        out.push({ type: 'element', value: text.slice(b, e) });
        at = e;
    }
    if (at < text.length) out.push({ type: 'literal', value: text.slice(at) });
    return out;
}

methods(ListFormat, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('list', canonicalizeLocaleList(locales), options); },
});
methods(ListFormat.prototype, {
    format(list) {
        const s = slotsOf(lfSlots, this, 'ListFormat', 'format');
        return N.lfFormat(s.handle, stringList(list), false);
    },
    formatToParts(list) {
        const s = slotsOf(lfSlots, this, 'ListFormat', 'formatToParts');
        const [text, fields] = N.lfFormat(s.handle, stringList(list), true);
        return listParts(text, fields);
    },
    resolvedOptions() {
        const s = slotsOf(lfSlots, this, 'ListFormat', 'resolvedOptions');
        return { locale: s.locale, type: s.type, style: s.style };
    },
});
toStringTag(ListFormat.prototype, 'Intl.ListFormat');

// ---- Segmenter ----

const segmenterSlots = new WeakMap();
const segmentsSlots = new WeakMap();
const segmentIteratorSlots = new WeakMap();

function Segmenter(locales, options) {
    needNew(new.target, 'Segmenter');
    const seg = ObjectCreate(protoFromCtor(new.target, Segmenter.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = getOptionsObject(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const r = resolveLocale('segmenter', requested, undefined, []);
    const s = nullRecord({
        locale: r.locale,
        dataLocale: r.dataLocale,
        granularity: getOption(options, 'granularity', 'string', ['grapheme', 'word', 'sentence'], 'grapheme'),
    });
    segmenterSlots.set(seg, s);
    return seg;
}
finishClass(Segmenter, 0);

function segmentData(seg, string, breaks, statuses, i) {
    const start = breaks[i], end = breaks[i + 1];
    const o = { segment: string.slice(start, end), index: start, input: string };
    if (seg.granularity === 'word') o.isWordLike = !(statuses[i] >= 0 && statuses[i] < 100);
    return o;
}

const SegmentsPrototype = {};
const SegmentIteratorPrototype = ObjectCreate(Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]())));
methods(SegmentsPrototype, {
    containing(index) {
        const s = segmentsSlots.get(this);
        if (s === undefined) throw new TypeError('%Segments.prototype%.containing called on value that\'s not a Segments');
        let n = Math.trunc(+index);
        if (Number.isNaN(n)) n = 0;
        if (n < 0 || n >= s.string.length) return undefined;
        const b = s.breaks;
        let lo = 0, hi = b.length - 2;
        while (lo < hi) {
            const mid = (lo + hi + 1) >> 1;
            if (b[mid] <= n) lo = mid;
            else hi = mid - 1;
        }
        return segmentData(s.segmenter, s.string, b, s.statuses, lo);
    },
    [Symbol.iterator]() {
        const s = segmentsSlots.get(this);
        if (s === undefined) throw new TypeError('%Segments.prototype%[@@iterator] called on value that\'s not a Segments');
        const it = ObjectCreate(SegmentIteratorPrototype);
        segmentIteratorSlots.set(it, { segments: s, i: 0 });
        return it;
    },
});
methods(SegmentIteratorPrototype, {
    next() {
        const st = segmentIteratorSlots.get(this);
        if (st === undefined) throw new TypeError('%SegmentIterator.prototype%.next called on value that\'s not a SegmentIterator');
        const s = st.segments;
        if (st.i >= s.breaks.length - 1) return { value: undefined, done: true };
        return { value: segmentData(s.segmenter, s.string, s.breaks, s.statuses, st.i++), done: false };
    },
});
toStringTag(SegmentIteratorPrototype, 'Segmenter String Iterator');

methods(Segmenter, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('segmenter', canonicalizeLocaleList(locales), options); },
});
methods(Segmenter.prototype, {
    segment(string) {
        const s = slotsOf(segmenterSlots, this, 'Segmenter', 'segment');
        const text = `${string}`;
        const [breaks, statuses] = N.segment(s.dataLocale, s.granularity, text);
        const segments = ObjectCreate(SegmentsPrototype);
        segmentsSlots.set(segments, { segmenter: s, string: text, breaks, statuses });
        return segments;
    },
    resolvedOptions() {
        const s = slotsOf(segmenterSlots, this, 'Segmenter', 'resolvedOptions');
        return { locale: s.locale, granularity: s.granularity };
    },
});
toStringTag(Segmenter.prototype, 'Intl.Segmenter');

// ---- DisplayNames ----

const dnSlots = new WeakMap();
const dateTimeFields = ['era', 'year', 'quarter', 'month', 'weekOfYear', 'weekday', 'day', 'dayPeriod', 'hour', 'minute', 'second', 'timeZoneName'];

function DisplayNames(locales, options) {
    needNew(new.target, 'DisplayNames');
    const dn = ObjectCreate(protoFromCtor(new.target, DisplayNames.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = getOptionsObject(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const r = resolveLocale('display', requested, undefined, []);
    const style = getOption(options, 'style', 'string', ['narrow', 'short', 'long'], 'long');
    const type = getOption(options, 'type', 'string', ['language', 'region', 'script', 'currency', 'calendar', 'dateTimeField'], undefined);
    if (type === undefined) throw new TypeError('type must not be undefined');
    const fallback = getOption(options, 'fallback', 'string', ['code', 'none'], 'code');
    const languageDisplay = getOption(options, 'languageDisplay', 'string', ['dialect', 'standard'], 'dialect');
    const s = nullRecord({ locale: r.locale, dataLocale: r.dataLocale, style, type, fallback });
    if (type === 'language') s.languageDisplay = languageDisplay;
    s.handle = N.dn(r.dataLocale, style, languageDisplay === 'dialect');
    dnSlots.set(dn, s);
    return dn;
}
finishClass(DisplayNames, 2);

methods(DisplayNames, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('display', canonicalizeLocaleList(locales), options); },
});
methods(DisplayNames.prototype, {
    of(code) {
        const s = slotsOf(dnSlots, this, 'DisplayNames', 'of');
        code = `${code}`;
        switch (s.type) {
            case 'language': {
                const p = parseTag(code);
                if (p === null || code.includes('-u-') || code.includes('-t-') || code.includes('-x-') || /-[a-z0-9]-/i.test(code))
                    throw new RangeError('argument is not a language id');
                code = canonicalizeTag(code);
                break;
            }
            case 'region':
                if (!reRegion.test(code)) throw new RangeError('argument is not a region subtag');
                code = code.toUpperCase();
                break;
            case 'script':
                if (!reScript.test(code)) throw new RangeError('argument is not a script subtag');
                code = code[0].toUpperCase() + code.slice(1).toLowerCase();
                break;
            case 'calendar':
                if (!reType.test(code)) throw new RangeError('argument is not a calendar code');
                code = code.toLowerCase();
                break;
            case 'dateTimeField':
                if (!dateTimeFields.includes(code)) throw new RangeError('argument is not a dateTimeField code');
                break;
            case 'currency':
                if (!/^[A-Za-z]{3}$/.test(code)) throw new RangeError('argument is not a well-formed currency code');
                code = code.toUpperCase();
                break;
        }
        const name = N.dnOf(s.handle, s.dataLocale, s.type, s.style, code);
        if (name !== undefined) return name;
        return s.fallback === 'code' ? code : undefined;
    },
    resolvedOptions() {
        const s = slotsOf(dnSlots, this, 'DisplayNames', 'resolvedOptions');
        const o = nullRecord({ locale: s.locale, style: s.style, type: s.type, fallback: s.fallback });
        if (s.languageDisplay !== undefined) o.languageDisplay = s.languageDisplay;
        return plainObject(o);
    },
});
toStringTag(DisplayNames.prototype, 'Intl.DisplayNames');

// ---- Locale ----

function Locale(tag, options) {
    if (new.target === undefined) throw new TypeError('calling Locale constructor without new is invalid');
    const loc = ObjectCreate(protoFromCtor(new.target, Locale.prototype));
    if (typeof tag !== 'string' && (typeof tag !== 'object' || tag === null)) throw new TypeError('First argument to Intl.Locale must be a string or an object');
    tag = isLocaleObject(tag) ? localeSlots.get(tag).locale : `${tag}`;
    options = coerceOptions(options);
    if (parseTag(tag) === null) throw new RangeError('invalid language tag');
    const language = getOption(options, 'language', 'string', undefined, undefined);
    if (language !== undefined && !reLanguage.test(language)) throw new RangeError('language is not a well-formed language value');
    const script = getOption(options, 'script', 'string', undefined, undefined);
    if (script !== undefined && !reScript.test(script)) throw new RangeError('script is not a well-formed script value');
    const region = getOption(options, 'region', 'string', undefined, undefined);
    if (region !== undefined && !reRegion.test(region)) throw new RangeError('region is not a well-formed region value');
    const variants = getOption(options, 'variants', 'string', undefined, undefined);
    if (variants !== undefined) {
        const list = variants.toLowerCase().split('-');
        if (!list.every(v => reVariant.test(v)) || new Set(list).size !== list.length)
            throw new RangeError('variants is not a well-formed variants value');
    }
    tag = canonicalizeTag(tag);
    if (language !== undefined || script !== undefined || region !== undefined || variants !== undefined) {
        const split = splitRest(tag);
        const p = {};
        parseLanguageId(split.id.split('-'), 0, p);
        if (language !== undefined) p.language = language;
        if (script !== undefined) p.script = script;
        if (region !== undefined) p.region = region;
        if (variants !== undefined) p.variants = variants.toLowerCase().split('-');
        tag = canonicalizeTag([p.language, p.script, p.region, ...p.variants].filter(x => x !== undefined).join('-') + split.rest);
    }
    const keys = [];
    const calendar = getOption(options, 'calendar', 'string', undefined, undefined);
    if (calendar !== undefined && !reType.test(calendar)) throw new RangeError('calendar is not a well-formed calendar value');
    keys.push(['ca', calendar]);
    const collation = getOption(options, 'collation', 'string', undefined, undefined);
    if (collation !== undefined && !reType.test(collation)) throw new RangeError('collation is not a well-formed collation value');
    keys.push(['co', collation]);
    let fw = getOption(options, 'firstDayOfWeek', 'string', undefined, undefined);
    if (fw !== undefined) {
        fw = { 0: 'sun', 1: 'mon', 2: 'tue', 3: 'wed', 4: 'thu', 5: 'fri', 6: 'sat', 7: 'sun' }[fw] || fw;
        if (!reType.test(fw)) throw new RangeError('firstDayOfWeek is not a well-formed firstDayOfWeek value');
    }
    keys.push(['fw', fw]);
    keys.push(['hc', getOption(options, 'hourCycle', 'string', ['h11', 'h12', 'h23', 'h24'], undefined)]);
    keys.push(['kf', getOption(options, 'caseFirst', 'string', ['upper', 'lower', 'false'], undefined)]);
    let kn = getOption(options, 'numeric', 'boolean', undefined, undefined);
    if (kn !== undefined) kn = `${kn}`;
    keys.push(['kn', kn]);
    const nu = getOption(options, 'numberingSystem', 'string', undefined, undefined);
    if (nu !== undefined && !reType.test(nu)) throw new RangeError('numberingSystem is not a well-formed numberingSystem value');
    keys.push(['nu', nu]);
    if (keys.some(k => k[1] !== undefined)) {
        const { base, keywords } = splitUnicodeExtension(tag);
        const map = keywords || new Map();
        const attributes = unicodeAttributes(tag);
        for (const [k, v] of keys) if (v !== undefined) map.set(k, v);
        const u = '-u' + attributes.map(a => '-' + a).join('') + [...map].map(([k, v]) => '-' + k + (v === '' ? '' : '-' + v)).join('');
        tag = canonicalizeTag(insertExtension(base, u));
    }
    localeSlots.set(loc, { locale: tag });
    return loc;
}
finishClass(Locale, 1);

/// Add or remove the likely subtags of the language id of tag; the rest of the tag stays. With no data, the id stays.
function likelySubtags(tag, maximize) {
    const { id, rest } = splitRest(tag);
    let out = N.likely(id, maximize);
    if (!out || (out.split('-')[0] === 'und' && id.split('-')[0] !== 'und')) out = id;
    return out + rest;
}

/// The language id of tag with the region of its -u-rg- or -u-sd- key (as "fa-IN" for "fa-u-sd-inka"), for the
/// region data. Without these keys, tag.
function regionalTag(tag) {
    const { keywords } = splitUnicodeExtension(tag);
    if (keywords === null) return tag;
    const p = {};
    parseLanguageId(splitRest(tag).id.split('-'), 0, p);
    // The rg key comes first, then the region subtag, then the sd key.
    for (const key of ['rg', 'sd']) {
        if (key === 'sd' && p.region !== undefined) break;
        const v = keywords.get(key);
        if (v === undefined || v.length < 3 || v.length > 7) continue;
        const region = isDigit(v.charCodeAt(0)) ? v.slice(0, 3) : v.slice(0, 2).toUpperCase();
        return [p.language, p.script, region, ...p.variants].filter(x => x !== undefined).join('-');
    }
    return tag;
}

/// The language id of a tag ("en-Latn-US") and what follows it ("-u-ca-gregory").
function splitRest(tag) {
    const parts = tag.split('-');
    const i = parseLanguageId(parts, 0, {});
    return { id: parts.slice(0, i).join('-'), rest: i < parts.length ? '-' + parts.slice(i).join('-') : '' };
}

function unicodeAttributes(tag) {
    const m = /-u((?:-[a-z0-9]{3,8})*)/i.exec(tag.split('-x-')[0]);
    return m && m[1] ? m[1].slice(1).split('-') : [];
}

/// The tag with a -u- extension in the place of its singletons' order.
function insertExtension(base, u) {
    const x = base.indexOf('-x-');
    const head = x < 0 ? base : base.slice(0, x);
    const tail = x < 0 ? '' : base.slice(x);
    return head + u + tail;
}

function localeOf(self, method) {
    return slotsOf(localeSlots, self, 'Locale', method).locale;
}

function localeKeyword(self, key, method) {
    const { keywords } = splitUnicodeExtension(localeOf(self, method));
    return keywords !== null && keywords.has(key) ? keywords.get(key) : undefined;
}

function languageIdOf(tag) {
    const p = {};
    parseLanguageId(splitRest(tag).id.split('-'), 0, p);
    return p;
}

const weekdays = ['', 'sun', 'mon', 'tue', 'wed', 'thu', 'fri', 'sat'];
const isoDay = d => (d === 1 ? 7 : d - 1);

methods(Locale.prototype, {
    maximize() { return new Locale(likelySubtags(localeOf(this, 'maximize'), true)); },
    minimize() { return new Locale(likelySubtags(localeOf(this, 'minimize'), false)); },
    toString() { return localeOf(this, 'toString'); },
    getCalendars() {
        const ca = localeKeyword(this, 'ca', 'getCalendars');
        return ca !== undefined ? [ca] : N.keywordValues('ca', regionalTag(localeOf(this, 'getCalendars')), true);
    },
    getCollations() {
        const co = localeKeyword(this, 'co', 'getCollations');
        if (co !== undefined) return [co];
        return N.keywordValues('co', localeOf(this, 'getCollations'), true).filter(c => c !== 'standard' && c !== 'search').sort();
    },
    getHourCycles() {
        const hc = localeKeyword(this, 'hc', 'getHourCycles');
        return hc !== undefined ? [hc] : [N.hourCycle(localeOf(this, 'getHourCycles'))];
    },
    getNumberingSystems() {
        const nu = localeKeyword(this, 'nu', 'getNumberingSystems');
        return nu !== undefined ? [nu] : [N.numberingSystem(localeOf(this, 'getNumberingSystems'))];
    },
    getTimeZones() {
        const region = languageIdOf(localeOf(this, 'getTimeZones')).region;
        if (region === undefined || region.length !== 2) return undefined;
        return N.regionZones(region).sort();
    },
    getTextInfo() {
        return { direction: N.rtl(localeOf(this, 'getTextInfo')) ? 'rtl' : 'ltr' };
    },
    getWeekInfo() {
        const info = N.weekInfo(regionalTag(localeOf(this, 'getWeekInfo')));
        const fw = localeKeyword(this, 'fw', 'getWeekInfo');
        let firstDay = isoDay(info[0]);
        if (fw !== undefined && weekdays.includes(fw)) firstDay = isoDay(weekdays.indexOf(fw));
        return { firstDay, weekend: info.slice(2).map(isoDay).sort((a, b) => a - b) };
    },
    get baseName() { return splitRest(localeOf(this, 'baseName')).id; },
    get calendar() { return localeKeyword(this, 'ca', 'calendar'); },
    get caseFirst() { return localeKeyword(this, 'kf', 'caseFirst'); },
    get collation() { return localeKeyword(this, 'co', 'collation'); },
    get firstDayOfWeek() { return localeKeyword(this, 'fw', 'firstDayOfWeek'); },
    get hourCycle() { return localeKeyword(this, 'hc', 'hourCycle'); },
    get numeric() {
        const kn = localeKeyword(this, 'kn', 'numeric');
        return kn === '' || kn === 'true';
    },
    get numberingSystem() { return localeKeyword(this, 'nu', 'numberingSystem'); },
    get language() { return languageIdOf(localeOf(this, 'language')).language; },
    get script() { return languageIdOf(localeOf(this, 'script')).script; },
    get region() { return languageIdOf(localeOf(this, 'region')).region; },
    get variants() {
        const v = languageIdOf(localeOf(this, 'variants')).variants;
        return v.length === 0 ? undefined : v.join('-');
    },
});
toStringTag(Locale.prototype, 'Intl.Locale');

function ianaZone(id) {
    const iana = N.ianaZone(id);
    return iana === undefined ? id : iana;
}

// ---- DurationFormat ----

const dfSlots = new WeakMap();
const durationUnits = ['years', 'months', 'weeks', 'days', 'hours', 'minutes', 'seconds', 'milliseconds', 'microseconds', 'nanoseconds'];
const singular = { years: 'year', months: 'month', weeks: 'week', days: 'day', hours: 'hour', minutes: 'minute', seconds: 'second',
    milliseconds: 'millisecond', microseconds: 'microsecond', nanoseconds: 'nanosecond' };

function DurationFormat(locales, options) {
    needNew(new.target, 'DurationFormat');
    const df = ObjectCreate(protoFromCtor(new.target, DurationFormat.prototype));
    const requested = canonicalizeLocaleList(locales);
    options = getOptionsObject(options);
    getOption(options, 'localeMatcher', 'string', ['lookup', 'best fit'], 'best fit');
    const numberingSystem = checkType(getOption(options, 'numberingSystem', 'string', undefined, undefined), 'numberingSystem');
    const r = resolveLocale('duration', requested, { nu: numberingSystem }, ['nu']);
    const s = nullRecord({ locale: r.locale, dataLocale: r.dataLocale, numberingSystem: r.nu });
    s.style = getOption(options, 'style', 'string', ['long', 'short', 'narrow', 'digital'], 'short');
    let prevStyle = '';
    for (const unit of durationUnits) {
        let styles, digitalBase;
        if (unit === 'years' || unit === 'months' || unit === 'weeks' || unit === 'days') {
            styles = ['long', 'short', 'narrow'];
            digitalBase = 'short';
        } else if (unit === 'hours' || unit === 'minutes' || unit === 'seconds') {
            styles = ['long', 'short', 'narrow', 'numeric', '2-digit'];
            digitalBase = 'numeric';
        } else {
            styles = ['long', 'short', 'narrow', 'numeric'];
            digitalBase = 'numeric';
        }
        let style = getOption(options, unit, 'string', styles, undefined);
        let displayDefault = 'always';
        if (style === undefined) {
            if (s.style === 'digital') {
                if (unit !== 'hours' && unit !== 'minutes' && unit !== 'seconds') displayDefault = 'auto';
                style = digitalBase;
            } else if (prevStyle === 'fractional' || prevStyle === 'numeric' || prevStyle === '2-digit') {
                if (unit !== 'minutes' && unit !== 'seconds') displayDefault = 'auto';
                style = 'numeric';
            } else {
                displayDefault = 'auto';
                style = s.style;
            }
        }
        if (style === 'numeric' && (unit === 'milliseconds' || unit === 'microseconds' || unit === 'nanoseconds')) {
            style = 'fractional';
            displayDefault = 'auto';
        }
        const display = getOption(options, unit + 'Display', 'string', ['auto', 'always'], displayDefault);
        if (display === 'always' && style === 'fractional') throw new RangeError(unit + 'Display cannot be "always" when ' + unit + ' is "fractional"');
        if (prevStyle === 'fractional' && style !== 'fractional') throw new RangeError(unit + ' style must be "fractional" after a "fractional" unit');
        if (prevStyle === 'numeric' || prevStyle === '2-digit') {
            if (style !== 'fractional' && style !== 'numeric' && style !== '2-digit')
                throw new RangeError(unit + ' style must be "numeric", "2-digit" or "fractional" after a numeric unit');
            if (unit === 'minutes' || unit === 'seconds') style = '2-digit';
        }
        s[unit] = style;
        s[unit + 'Display'] = display;
        prevStyle = style;
    }
    s.fractionalDigits = getNumberOption(options, 'fractionalDigits', 0, 9, undefined);
    dfSlots.set(df, s);
    return df;
}
finishClass(DurationFormat, 0);

function isIntegralNumber(v) {
    return Number.isFinite(v) && Math.trunc(v) === v;
}

/// The duration record of an object or an ISO 8601 duration string.
function toDurationRecord(input) {
    if (typeof input === 'string') return parseDurationString(input);
    if (typeof input !== 'object' || input === null) throw new TypeError('First argument must be an object or a string');
    const d = {};
    let any = false;
    for (const unit of ['days', 'hours', 'microseconds', 'milliseconds', 'minutes', 'months', 'nanoseconds', 'seconds', 'weeks', 'years']) {
        const v = input[unit];
        if (v === undefined) {
            d[unit] = 0;
            continue;
        }
        any = true;
        const n = Number(v);
        if (!isIntegralNumber(n)) throw new RangeError('Temporal.Duration properties must be integers');
        d[unit] = n + 0;
    }
    if (!any) throw new TypeError('Object must contain at least one Temporal.Duration property');
    checkDuration(d);
    return d;
}

function checkDuration(d) {
    let sign = 0;
    for (const unit of durationUnits) {
        const v = d[unit];
        if (!Number.isFinite(v)) throw new RangeError('Temporal.Duration properties must be finite');
        if (v < 0) {
            if (sign > 0) throw new RangeError('Temporal.Duration properties must have the same sign');
            sign = -1;
        } else if (v > 0) {
            if (sign < 0) throw new RangeError('Temporal.Duration properties must have the same sign');
            sign = 1;
        }
    }
    if (Math.abs(d.years) >= 2 ** 32 || Math.abs(d.months) >= 2 ** 32 || Math.abs(d.weeks) >= 2 ** 32)
        throw new RangeError('Temporal.Duration properties are out of range');
    const ns = BigInt(d.days) * 86400000000000n + BigInt(d.hours) * 3600000000000n + BigInt(d.minutes) * 60000000000n +
        BigInt(d.seconds) * 1000000000n + BigInt(d.milliseconds) * 1000000n + BigInt(d.microseconds) * 1000n + BigInt(d.nanoseconds);
    if ((ns < 0n ? -ns : ns) >= 2n ** 53n * 1000000000n) throw new RangeError('Temporal.Duration properties are out of range');
}

function parseDurationString(text) {
    const m = /^([+−-])?P(?:(\d+)Y)?(?:(\d+)M)?(?:(\d+)W)?(?:(\d+)D)?(?:T(?:(\d+)(?:[.,](\d{1,9}))?H)?(?:(\d+)(?:[.,](\d{1,9}))?M)?(?:(\d+)(?:[.,](\d{1,9}))?S)?)?$/i.exec(text);
    if (m === null || /T$/i.test(text) || /^[+−-]?P$/i.test(text) || (m[7] !== undefined && (m[8] !== undefined || m[10] !== undefined)) || (m[9] !== undefined && m[10] !== undefined))
        throw new RangeError('invalid duration: ' + text);
    const sign = m[1] === '-' || m[1] === '−' ? -1 : 1;
    const num = v => (v === undefined ? 0 : Number(v));
    const d = { years: num(m[2]), months: num(m[3]), weeks: num(m[4]), days: num(m[5]), hours: num(m[6]), minutes: num(m[8]), seconds: num(m[10]),
        milliseconds: 0, microseconds: 0, nanoseconds: 0 };
    // A fraction of the last unit given goes into the units below it, exactly.
    const fraction = m[7] !== undefined ? [m[7], 3600] : m[9] !== undefined ? [m[9], 60] : m[11] !== undefined ? [m[11], 1] : null;
    if (fraction !== null) {
        let ns = BigInt(fraction[0].padEnd(9, '0')) * BigInt(fraction[1]);
        if (fraction[1] === 3600) { d.minutes += Number(ns / 60000000000n); ns %= 60000000000n; }
        if (fraction[1] >= 60) { d.seconds += Number(ns / 1000000000n); ns %= 1000000000n; }
        d.milliseconds = Number(ns / 1000000n);
        d.microseconds = Number((ns / 1000n) % 1000n);
        d.nanoseconds = Number(ns % 1000n);
    }
    for (const unit of durationUnits) d[unit] = d[unit] === 0 ? 0 : sign * d[unit];
    checkDuration(d);
    return d;
}

function durationSign(d) {
    for (const unit of durationUnits) {
        if (d[unit] < 0) return -1;
        if (d[unit] > 0) return 1;
    }
    return 0;
}

/// seconds + ms/10^3 + us/10^6 + ns/10^9 (from unit "from" on) as an exact decimal string.
function fractionalValue(d, from) {
    const scale = { seconds: 1000000000n, milliseconds: 1000000n, microseconds: 1000n }[from];
    let ns = 0n;
    if (from === 'seconds') ns += BigInt(d.seconds) * 1000000000n;
    if (from === 'seconds' || from === 'milliseconds') ns += BigInt(d.milliseconds) * 1000000n;
    ns += BigInt(d.microseconds) * 1000n + BigInt(d.nanoseconds);
    const negative = ns < 0n;
    if (negative) ns = -ns;
    const whole = ns / scale, rest = ns % scale;
    const digits = String(scale).length - 1;
    let text = String(whole);
    if (rest !== 0n) text += '.' + String(rest).padStart(digits, '0').replace(/0+$/, '');
    return negative ? '-' + text : text;
}

function timeSeparator(s) {
    if (s.separator === undefined) {
        const p = N.bestPattern(icuLocaleOf(s.dataLocale, s.numberingSystem), 'Hms');
        const m = /[Hk]+('[^']*'|[^A-Za-z']+)m/.exec(p);
        s.separator = m === null ? ':' : m[1].replace(/'/g, '');
    }
    return s.separator;
}

function durationNumberParts(s, value, unit, nfOptions) {
    nfOptions.numberingSystem = s.numberingSystem;
    const nf = nfSlots.get(new NumberFormat(s.locale, nfOptions));
    const x = typeof value === 'string' ? stringToDecimal(value) : value;
    const [text, fields] = N.nfFormat(nf.handle, x, true);
    return numberParts(text, fields, x, false, unit, true);
}

function formatNumericUnits(s, d, firstNumericUnit, signDisplayed) {
    const parts = [];
    let hoursValue = d.hours, minutesValue = d.minutes;
    let secondsValue = d.seconds;
    if (d.milliseconds !== 0 || d.microseconds !== 0 || d.nanoseconds !== 0) secondsValue = fractionalValue(d, 'seconds');
    const nonZero = v => (typeof v === 'string' ? !/^-?0$/.test(v) : v !== 0);
    let hoursFormatted = false;
    if (firstNumericUnit === 'hours' && (hoursValue !== 0 || s.hoursDisplay === 'always')) hoursFormatted = true;
    const secondsFormatted = nonZero(secondsValue) || s.secondsDisplay === 'always';
    let minutesFormatted = false;
    if (firstNumericUnit === 'hours' || firstNumericUnit === 'minutes') {
        if (hoursFormatted && secondsFormatted) minutesFormatted = true;
        else if (minutesValue !== 0 || s.minutesDisplay === 'always') minutesFormatted = true;
    }
    const sign = durationSign(d);
    if (hoursFormatted) {
        if (signDisplayed && hoursValue === 0 && sign === -1) hoursValue = -0;
        const o = { useGrouping: false };
        if (s.hours === '2-digit') o.minimumIntegerDigits = 2;
        if (!signDisplayed) o.signDisplay = 'never';
        parts.push(...durationNumberParts(s, hoursValue, 'hour', o));
        signDisplayed = false;
    }
    if (minutesFormatted) {
        if (signDisplayed && minutesValue === 0 && sign === -1) minutesValue = -0;
        if (hoursFormatted) parts.push({ type: 'literal', value: timeSeparator(s) });
        const o = { useGrouping: false };
        if (s.minutes === '2-digit') o.minimumIntegerDigits = 2;
        if (!signDisplayed) o.signDisplay = 'never';
        parts.push(...durationNumberParts(s, minutesValue, 'minute', o));
        signDisplayed = false;
    }
    if (secondsFormatted) {
        if (minutesFormatted) parts.push({ type: 'literal', value: timeSeparator(s) });
        if (signDisplayed && secondsValue === 0 && sign === -1) secondsValue = -0;
        const o = { useGrouping: false, roundingMode: 'trunc' };
        if (s.seconds === '2-digit') o.minimumIntegerDigits = 2;
        if (!signDisplayed) o.signDisplay = 'never';
        if (s.fractionalDigits === undefined) {
            o.maximumFractionDigits = 9;
            o.minimumFractionDigits = 0;
        } else {
            o.maximumFractionDigits = o.minimumFractionDigits = s.fractionalDigits;
        }
        parts.push(...durationNumberParts(s, secondsValue, 'second', o));
    }
    return parts;
}

function durationParts(s, d) {
    const groups = [];
    let signDisplayed = true;
    let numericUnitFound = false;
    for (let i = 0; i < durationUnits.length && !numericUnitFound; i++) {
        const unit = durationUnits[i];
        let value = d[unit];
        const style = s[unit], display = s[unit + 'Display'];
        if (style === 'numeric' || style === '2-digit') {
            groups.push(formatNumericUnits(s, d, unit, signDisplayed));
            numericUnitFound = true;
            continue;
        }
        const o = {};
        if ((unit === 'seconds' || unit === 'milliseconds' || unit === 'microseconds') && s[durationUnits[i + 1]] === 'fractional') {
            value = fractionalValue(d, unit);
            if (s.fractionalDigits === undefined) {
                o.maximumFractionDigits = 9;
                o.minimumFractionDigits = 0;
            } else {
                o.maximumFractionDigits = o.minimumFractionDigits = s.fractionalDigits;
            }
            o.roundingMode = 'trunc';
            numericUnitFound = true;
        }
        const nonZero = typeof value === 'string' ? !/^-?0$/.test(value) : value !== 0;
        if (display === 'always' || nonZero) {
            if (signDisplayed) {
                signDisplayed = false;
                if (!nonZero && durationSign(d) === -1) value = typeof value === 'string' ? '-0' : -0;
            } else {
                o.signDisplay = 'never';
            }
            o.style = 'unit';
            o.unit = singular[unit];
            o.unitDisplay = style;
            groups.push(durationNumberParts(s, value, singular[unit], o));
        }
    }
    const lf = lfSlots.get(new ListFormat(s.locale, { type: 'unit', style: s.style === 'digital' ? 'short' : s.style }));
    const strings = groups.map(g => g.map(p => p.value).join(''));
    const [text, fields] = N.lfFormat(lf.handle, strings, true);
    const out = [];
    let g = 0;
    for (const p of listParts(text, fields)) {
        if (p.type === 'element') out.push(...groups[g++]);
        else out.push(p);
    }
    return out;
}

methods(DurationFormat, {
    supportedLocalesOf(locales, options = undefined) { return supportedLocales('duration', canonicalizeLocaleList(locales), options); },
});
methods(DurationFormat.prototype, {
    format(duration) {
        const s = slotsOf(dfSlots, this, 'DurationFormat', 'format');
        return durationParts(s, toDurationRecord(duration)).map(p => p.value).join('');
    },
    formatToParts(duration) {
        const s = slotsOf(dfSlots, this, 'DurationFormat', 'formatToParts');
        return durationParts(s, toDurationRecord(duration));
    },
    resolvedOptions() {
        const s = slotsOf(dfSlots, this, 'DurationFormat', 'resolvedOptions');
        const o = nullRecord({ locale: s.locale, numberingSystem: s.numberingSystem, style: s.style });
        for (const unit of durationUnits) {
            o[unit] = s[unit] === 'fractional' ? 'numeric' : s[unit];
            o[unit + 'Display'] = s[unit + 'Display'];
        }
        if (s.fractionalDigits !== undefined) o.fractionalDigits = s.fractionalDigits;
        return plainObject(o);
    },
});
toStringTag(DurationFormat.prototype, 'Intl.DurationFormat');

// ---- the Intl object ----

function supportedValuesOf(key) {
    key = `${key}`;
    let list;
    switch (key) {
        // (Apple's ICU adds regional calendars; "malayalam" and "vietnamese" are longer than a tag's 8 letters, and no
        // locale can name them.)
        case 'calendar':
            list = N.supportedValues('calendar').filter(c => c !== 'islamic' && c !== 'islamic-rgsa' && /^[a-z0-9]{3,8}(-[a-z0-9]{3,8})*$/.test(c));
            break;
        case 'collation': list = N.supportedValues('collation').filter(c => c !== 'standard' && c !== 'search'); break;
        case 'currency': list = N.supportedValues('currency'); break;
        case 'numberingSystem': list = allNumberingSystems().slice(); break;
        case 'timeZone':
            // The zones of places, and UTC (not CET, EST5EDT, SystemV/... or Factory).
            list = N.supportedValues('timeZone').map(ianaZone).map(z => (z === 'Etc/UTC' || z === 'Etc/GMT' ? 'UTC' : z))
                .filter(z => z === 'UTC' || (z.includes('/') && !z.startsWith('SystemV/')));
            break;
        case 'unit': list = sanctionedUnits.slice(); break;
        default: throw new RangeError('Unknown key for Intl.supportedValuesOf');
    }
    return [...new Set(list)].sort();
}

const Intl = {};
methods(Intl, {
    getCanonicalLocales(locales) { return canonicalizeLocaleList(locales); },
    supportedValuesOf(key) { return supportedValuesOf(key); },
});
for (const [name, C] of [['Collator', Collator], ['DateTimeFormat', DateTimeFormat], ['DisplayNames', DisplayNames],
    ['DurationFormat', DurationFormat], ['ListFormat', ListFormat], ['Locale', Locale], ['NumberFormat', NumberFormat],
    ['PluralRules', PluralRules], ['RelativeTimeFormat', RelativeTimeFormat], ['Segmenter', Segmenter]])
    defineProperty(Intl, name, { value: C, writable: true, enumerable: false, configurable: true });
toStringTag(Intl, 'Intl');

// ---- for the methods of the built-ins (js/internal/polyfills.js) ----

const caseLanguages = ['az', 'el', 'lt', 'tr'];
function toLocaleCase(text, locales, upper) {
    const requested = canonicalizeLocaleList(locales);
    const language = (requested.length > 0 ? requested[0] : DEFAULT_LOCALE).split('-')[0];
    const lang = caseLanguages.includes(language) ? language : 'und';
    return upper ? N.upper(text, lang) : N.lower(text, lang);
}

function normalize(text, form) {
    return N.normalize(text, form);
}

module.exports = { Intl, numberToLocaleString, dateToLocaleString, localeCompare, toLocaleCase, normalize };
