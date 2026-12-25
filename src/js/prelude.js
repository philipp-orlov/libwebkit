// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The script prelude: web platform objects that are plainer in JavaScript than in C++. They sit on the native
// bindings (EventTarget, the DOM, __load for the network). Each page's context runs this once.
(function (global) {
'use strict';

const hidden = (object, name, value) =>
    Object.defineProperty(object, name, { value, writable: true, configurable: true, enumerable: false });
const define = (name, value) => hidden(global, name, value);
// Interfaces a page may never use: their code runs at the first read or write of one of `names` (of the global), and
// defines them all. Until then each name is an accessor, and the functions of that code cost a context nothing. Gives
// what runs the code (once).
const lazy = (names, init) => {
    let done = false;
    const load = () => {
        if (done) return;
        done = true;
        for (const name of names) delete global[name];
        init();
    };
    for (const name of names)
        Object.defineProperty(global, name, {
            get() { load(); return global[name]; },
            set(value) { load(); define(name, value); },
            configurable: true,
            enumerable: false,
        });
    return load;
};
// An event at a target that a script of the prelude makes (a FileReader, a Worker): its handler property, then its
// listeners. The handler sees the target; `origin` is the target of an event that goes on from it (IndexedDB).
const fireAt = (target, event, origin = target) => {
    const own = (name, value) => Object.defineProperty(event, name, { value, configurable: true });
    const handler = target['on' + event.type];
    own('target', origin);
    if (typeof handler === 'function') {
        own('currentTarget', target);
        try { handler.call(target, event); } catch (e) { setTimeout(() => { throw e; }, 0); }
        delete event.currentTarget;
    }
    if (origin === target) delete event.target;
    target.dispatchEvent(event);
};

// ---------------------------------------------------------------------------------------------- DOMException ---
const exceptionCodes = {
    IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4, InvalidCharacterError: 5,
    NoModificationAllowedError: 7, NotFoundError: 8, NotSupportedError: 9, InvalidStateError: 11, SyntaxError: 12,
    InvalidModificationError: 13, NamespaceError: 14, InvalidAccessError: 15, TypeMismatchError: 17, SecurityError: 18,
    NetworkError: 19, AbortError: 20, URLMismatchError: 21, QuotaExceededError: 22, TimeoutError: 23,
    InvalidNodeTypeError: 24, DataCloneError: 25,
};
class DOMException extends Error {
    constructor(message = '', name = 'Error') {
        super(message);
        hidden(this, 'name', String(name));
        hidden(this, 'code', exceptionCodes[name] || 0);
    }
}
define('DOMException', DOMException);

// --------------------------------------------------------------------------------------------------- storage ---
function storageProxy(storage) {
    if (!storage)
        return null;
    return new Proxy(storage, {
        get(target, key) {
            if (typeof key === 'symbol' || key in target) {
                const v = target[key];
                return typeof v === 'function' ? v.bind(target) : v;
            }
            return target.getItem(key) ?? undefined;
        },
        set(target, key, value) {
            if (typeof key === 'symbol' || key in target)
                return Reflect.set(target, key, value);
            target.setItem(key, value);
            return true;
        },
        has(target, key) { return key in target || target.getItem(key) !== null; },
        deleteProperty(target, key) { target.removeItem(key); return true; },
        ownKeys(target) {
            const keys = [];
            for (let i = 0; i < target.length; ++i) keys.push(target.key(i));
            return keys;
        },
        getOwnPropertyDescriptor(target, key) {
            const v = target.getItem(key);
            return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
        },
    });
}
const localStore = storageProxy(global.__localStorage);
const sessionStore = storageProxy(global.__sessionStorage);
const storageGetter = (store) => () => {
    if (!store)
        throw new DOMException('The document is sandboxed and lacks the allow-same-origin flag.', 'SecurityError');
    return store;
};
Object.defineProperty(global, 'localStorage', { get: storageGetter(localStore), configurable: true });
Object.defineProperty(global, 'sessionStorage', { get: storageGetter(sessionStore), configurable: true });

// ---------------------------------------------------------------------------------------------- iteration ---
DOMTokenList.prototype[Symbol.iterator] = function () { return this.__tokens()[Symbol.iterator](); };
DOMTokenList.prototype.entries = function () { return this.__tokens().entries(); };
DOMTokenList.prototype.keys = function () { return this.__tokens().keys(); };
DOMTokenList.prototype.values = function () { return this.__tokens().values(); };
// classList[0]: a token list is a host object, not an array; the getters of its indexes are on the prototype.
for (let i = 0; i < 128; ++i)
    Object.defineProperty(DOMTokenList.prototype, i, { get() { return this.item(i) ?? undefined; }, configurable: true });
URLSearchParams.prototype[Symbol.iterator] = function () { return this.__entries()[Symbol.iterator](); };
URLSearchParams.prototype.entries = function () { return this.__entries()[Symbol.iterator](); };
URLSearchParams.prototype.keys = function () { return this.__entries().map((e) => e[0])[Symbol.iterator](); };
URLSearchParams.prototype.values = function () { return this.__entries().map((e) => e[1])[Symbol.iterator](); };
CSSStyleDeclaration.prototype[Symbol.iterator] = function* () {
    for (let i = 0; i < this.length; ++i) yield this.item(i);
};
// style[0]: the names by index, as for token lists (a computed style has fewer than 256 names).
for (let i = 0; i < 256; ++i)
    Object.defineProperty(CSSStyleDeclaration.prototype, i, { get() { return i < this.length ? this.item(i) : undefined; }, configurable: true });
NodeList.prototype.entries = Array.prototype.entries;

// ------------------------------------------------------------------------------------------------- dataset ---
const toDataAttribute = (key) => 'data-' + String(key).replace(/[A-Z]/g, (c) => '-' + c.toLowerCase());
const fromDataAttribute = (name) => name.slice(5).replace(/-([a-z])/g, (_, c) => c.toUpperCase());
// A dataset: the data attributes as properties, over what DOMStringMap.prototype and Object.prototype have.
class DOMStringMap {
    constructor() { throw new TypeError('Illegal constructor'); }
    get [Symbol.toStringTag]() { return 'DOMStringMap'; }
}
define('DOMStringMap', DOMStringMap);
hidden(global, '__makeDataset', (element) => new Proxy(Object.create(DOMStringMap.prototype), {
    get(target, key, receiver) {
        if (typeof key === 'symbol') return Reflect.get(target, key, receiver);
        const v = element.getAttribute(toDataAttribute(key));
        return v === null ? Reflect.get(target, key, receiver) : v;
    },
    set(target, key, value) {
        if (typeof key === 'symbol') return Reflect.set(target, key, value);
        element.setAttribute(toDataAttribute(key), String(value));
        return true;
    },
    has(target, key) { return (typeof key === 'string' && element.hasAttribute(toDataAttribute(key))) || key in target; },
    deleteProperty(_, key) { element.removeAttribute(toDataAttribute(key)); return true; },
    ownKeys() {
        return element.getAttributeNames().filter((n) => n.startsWith('data-')).map(fromDataAttribute);
    },
    getOwnPropertyDescriptor(_, key) {
        const v = element.getAttribute(toDataAttribute(key));
        return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
    },
}));

// ------------------------------------------------------------------------------------- SVGAnimatedString ---
// The className of an SVG element: an object whose baseVal is the class attribute.
const animatedToken = Symbol();
class SVGAnimatedString {
    #element;
    constructor(token, element) {
        if (token !== animatedToken)
            throw new TypeError('Illegal constructor');
        this.#element = element;
    }
    get baseVal() { return this.#element.getAttribute('class') ?? ''; }
    set baseVal(value) { this.#element.setAttribute('class', String(value)); }
    get animVal() { return this.baseVal; }
    get [Symbol.toStringTag]() { return 'SVGAnimatedString'; }
}
define('SVGAnimatedString', SVGAnimatedString);
// The makers of an <svg>: a rectangle, a point and a matrix.
Object.assign(global.SVGSVGElement.prototype, {
    createSVGRect() { return new DOMRect(); },
    createSVGPoint() { return new DOMPoint(); },
    createSVGMatrix() { return new DOMMatrix(); },
});
const animatedClasses = new WeakMap();
Object.defineProperty(global.SVGElement.prototype, 'className', {
    get() {
        let a = animatedClasses.get(this);
        if (!a)
            animatedClasses.set(this, a = new SVGAnimatedString(animatedToken, this));
        return a;
    },
    configurable: true,
    enumerable: true,
});

// ------------------------------------------------------------------------------------------- Attr nodes ---
// An attribute node stands for an attribute of its element while the element has it (one node per attribute), and
// keeps its last value when it leaves. element.attributes is a live map of them.
{
    const key = {};
    const nodes = new WeakMap();  // element -> Map(name -> Attr)
    const maps = new WeakMap();   // element -> its NamedNodeMap
    const owners = new WeakMap(); // NamedNodeMap -> element
    class Attr {
        #name; #owner; #value;
        constructor(k, name, owner, value) {
            if (k !== key) throw new TypeError('Illegal constructor');
            this.#name = name; this.#owner = owner; this.#value = value;
        }
        get name() { return this.#name; }
        get nodeName() { return this.#name; }
        get localName() { const i = this.#name.indexOf(':'); return i < 0 ? this.#name : this.#name.slice(i + 1); }
        get prefix() { const i = this.#name.indexOf(':'); return i < 0 ? null : this.#name.slice(0, i); }
        get namespaceURI() { return null; }
        get nodeType() { return 2; }
        get specified() { return true; }
        get ownerElement() { return this.#owner; }
        get ownerDocument() { return this.#owner ? this.#owner.ownerDocument : document; }
        get value() { return this.#owner ? this.#owner.getAttribute(this.#name) ?? this.#value : this.#value; }
        set value(v) { this.#value = String(v); if (this.#owner) this.#owner.setAttribute(this.#name, this.#value); }
        get nodeValue() { return this.value; }
        set nodeValue(v) { this.value = v; }
        get textContent() { return this.value; }
        set textContent(v) { this.value = v; }
        get [Symbol.toStringTag]() { return 'Attr'; }
        // The node goes to an element, or leaves it (null: it keeps the value it had).
        static own(attr, owner) { if (!owner) attr.#value = attr.value; attr.#owner = owner; }
        static owner(attr) { return attr.#owner; }
    }
    const own = Attr.own, ownerOf = Attr.owner;
    delete Attr.own;
    delete Attr.owner;
    define('Attr', Attr);
    // The node of the element's attribute `name` (as the element has it); null when it has none.
    const attrFor = (element, name) => {
        const names = element.getAttributeNames();
        const wanted = element.namespaceURI === 'http://www.w3.org/1999/xhtml' ? String(name).toLowerCase() : String(name);
        const actual = names.find((n) => n === wanted) ?? names.find((n) => n.toLowerCase() === wanted.toLowerCase());
        if (actual === undefined) return null;
        let m = nodes.get(element);
        if (!m) nodes.set(element, (m = new Map()));
        let a = m.get(actual);
        if (!a || ownerOf(a) !== element) m.set(actual, (a = new Attr(key, actual, element, '')));
        return a;
    };
    class NamedNodeMap {
        constructor(k) { if (k !== key) throw new TypeError('Illegal constructor'); }
        get length() { return owners.get(this).getAttributeNames().length; }
        item(i) {
            const e = owners.get(this), name = e.getAttributeNames()[i >>> 0];
            return name === undefined ? null : attrFor(e, name);
        }
        getNamedItem(name) { return attrFor(owners.get(this), name); }
        getNamedItemNS(ns, name) { return attrFor(owners.get(this), name); }
        setNamedItem(attr) { return owners.get(this).setAttributeNode(attr); }
        setNamedItemNS(attr) { return owners.get(this).setAttributeNode(attr); }
        removeNamedItem(name) {
            const a = attrFor(owners.get(this), name);
            if (!a) throw new DOMException(`Failed to execute 'removeNamedItem' on 'NamedNodeMap': No item with name '${name}' was found.`, 'NotFoundError');
            return owners.get(this).removeAttributeNode(a);
        }
        removeNamedItemNS(ns, name) { return this.removeNamedItem(name); }
        *[Symbol.iterator]() { for (let i = 0; i < this.length; ++i) yield this.item(i); }
        get [Symbol.toStringTag]() { return 'NamedNodeMap'; }
    }
    define('NamedNodeMap', NamedNodeMap);
    const index = (p) => typeof p === 'string' && /^(0|[1-9][0-9]*)$/.test(p);
    Object.defineProperty(Element.prototype, 'attributes', {
        get() {
            let map = maps.get(this);
            if (!map) {
                const element = this;
                map = new Proxy(new NamedNodeMap(key), {
                    get(t, p) {
                        if (index(p)) return map.item(+p) ?? undefined;
                        if (typeof p === 'string' && !(p in t)) return attrFor(element, p) ?? undefined;
                        return Reflect.get(t, p, map);
                    },
                    has(t, p) { return index(p) ? +p < map.length : p in t || (typeof p === 'string' && attrFor(element, p) !== null); },
                    ownKeys() { return [...element.getAttributeNames().keys()].map(String); },
                    getOwnPropertyDescriptor(t, p) {
                        if (!index(p) || +p >= map.length) return undefined;
                        return { value: map.item(+p), writable: false, enumerable: true, configurable: true };
                    },
                });
                owners.set(map, this);
                maps.set(this, map);
            }
            return map;
        },
        configurable: true,
        enumerable: true,
    });
    hidden(Element.prototype, 'getAttributeNode', function getAttributeNode(name) { return attrFor(this, name); });
    hidden(Element.prototype, 'getAttributeNodeNS', function getAttributeNodeNS(ns, name) { return attrFor(this, name); });
    for (const name of ['setAttributeNode', 'setAttributeNodeNS']) {
        hidden(Element.prototype, name, function setAttributeNode(attr) {
            if (!(attr instanceof Attr))
                throw new TypeError(`Failed to execute '${name}' on 'Element': parameter 1 is not of type 'Attr'.`);
            const owner = ownerOf(attr);
            if (owner === this) return attr;
            if (owner) throw new DOMException(`Failed to execute '${name}' on 'Element': The node provided is an attribute node that is already an attribute of another Element; attribute nodes must be explicitly cloned.`, 'InUseAttributeError');
            const old = attrFor(this, attr.name);
            if (old) own(old, null);
            this.setAttribute(attr.name, attr.value);
            // The node given becomes the attribute's node.
            const actual = attrFor(this, attr.name).name;
            nodes.get(this).set(actual, attr);
            own(attr, this);
            return old;
        });
    }
    hidden(Element.prototype, 'removeAttributeNode', function removeAttributeNode(attr) {
        if (!(attr instanceof Attr) || ownerOf(attr) !== this || attrFor(this, attr.name) !== attr)
            throw new DOMException("Failed to execute 'removeAttributeNode' on 'Element': The node provided is owned by another element.", 'NotFoundError');
        own(attr, null);
        this.removeAttribute(attr.name);
        return attr;
    });
    hidden(Document.prototype, 'createAttribute', function createAttribute(name) {
        return new Attr(key, String(name).toLowerCase(), null, '');
    });
}

// ------------------------------------------------------------------------------------- style sheets, fonts ---
// The event handler properties ("onclick") of elements, the document and the window (bindings_node.cpp gives them).
{
    const get = global.__handlerGet, set = global.__handlerSet, [all, windowOnly, documentOnly] = global.__handlerNames;
    const make = (protos, types, ofWindow) => {
        for (const type of types) {
            const d = {
                get() { return get(this, type, ofWindow); },
                set(value) { set(this, type, value, ofWindow); },
                configurable: true,
                enumerable: true,
            };
            for (const proto of protos) Object.defineProperty(proto, 'on' + type, d);
        }
    };
    make([HTMLElement.prototype, SVGElement.prototype, Document.prototype], all, false);
    make([Window.prototype], [...all, ...windowOnly], true);
    make([Document.prototype], documentOnly, false);
    delete global.__handlerGet;
    delete global.__handlerSet;
    delete global.__handlerNames;
}
// The CSS properties of a style declaration, by each of their names (bindings_node.cpp gives them).
{
    const read = global.__styleRead, write = global.__styleWrite, proto = CSSStyleDeclaration.prototype;
    for (const [name, ...others] of global.__styleNames) {
        const get = function () { return read(this, name); };
        const set = function (value) { write(this, name, value); };
        for (const n of [name, ...others]) Object.defineProperty(proto, n, { get, set, configurable: true });
    }
    delete global.__styleRead;
    delete global.__styleWrite;
    delete global.__styleNames;
}
class CSSRuleList extends Array {
    item(i) { return this[i] ?? null; }
    get [Symbol.toStringTag]() { return 'CSSRuleList'; }
}
const newConstructedSheet = global.__newConstructedSheet, setConstructedSheet = global.__setConstructedSheet;
const adoptSheets = global.__adoptSheets, setSheetText = global.__setSheetText;
delete global.__setSheetText;
delete global.__newConstructedSheet;
delete global.__setConstructedSheet;
delete global.__adoptSheets;
const sheetOwnerKey = {};
// The parts of a sheet's or a block's text, split at the top level: no comments, and no braces of strings. A part is
// a block ("a { ... }"), or a statement or declaration that ends at its semicolon (or at the end of the text).
const cssPartsOf = (text) => {
    const list = [];
    let depth = 0, from = 0, kept = '';
    const add = (end, block) => {
        const part = (kept + text.slice(from, end)).trim().replace(/;$/, '').trim();
        if (part) list.push({ text: part, block });
        kept = '';
        from = end;
    };
    for (let i = 0; i < text.length; ++i) {
        const c = text.charCodeAt(i);
        if (c === 47 && text.charCodeAt(i + 1) === 42) {
            kept += text.slice(from, i);
            const end = text.indexOf('*/', i + 2);
            i = end < 0 ? text.length : end + 1;
            from = i + 1;
        } else if (c === 34 || c === 39) {
            let j = i + 1;
            while (j < text.length && text.charCodeAt(j) !== c) j += text.charCodeAt(j) === 92 ? 2 : 1;
            i = j;
        } else if (c === 123) {
            depth++;
        } else if (c === 125 && --depth === 0) {
            add(i + 1, true);
        } else if (c === 59 && depth === 0) {
            add(i + 1, false);
        }
    }
    if (depth === 0) add(text.length, false);
    return list;
};
// The rules of the CSSOM. A rule keeps the text it came from; its cssText is that text in the usual form, and after a
// change the sheet takes the new text.
class CSSRule {
    get type() { return 0; }
    get parentStyleSheet() { return this.__sheet; }
    get parentRule() { return this.__parent; }
    get cssText() { return this.__serialize(); }
    set cssText(value) {}
    // The text for the style pass: as written while nothing changed it.
    __raw() { return this.__dirty ? this.__serialize() : this.__text; }
    __touch() {
        this.__dirty = true;
        if (this.__parent) this.__parent.__touch();
        else if (this.__sheet && this.__sheet.__list && this.__sheet.__list.includes(this)) this.__sheet.__sync();
    }
    get [Symbol.toStringTag]() { return this.constructor.name; }
}
Object.assign(CSSRule, { STYLE_RULE: 1, CHARSET_RULE: 2, IMPORT_RULE: 3, MEDIA_RULE: 4, FONT_FACE_RULE: 5, PAGE_RULE: 6,
    KEYFRAMES_RULE: 7, KEYFRAME_RULE: 8, NAMESPACE_RULE: 10, COUNTER_STYLE_RULE: 11, SUPPORTS_RULE: 12 });
Object.assign(CSSRule.prototype, { STYLE_RULE: 1, CHARSET_RULE: 2, IMPORT_RULE: 3, MEDIA_RULE: 4, FONT_FACE_RULE: 5,
    PAGE_RULE: 6, KEYFRAMES_RULE: 7, KEYFRAME_RULE: 8, NAMESPACE_RULE: 10, COUNTER_STYLE_RULE: 11, SUPPORTS_RULE: 12 });
// The declarations of a rule as a CSSStyleDeclaration (that of an element out of the document), which tells the rule
// of each change.
const cssRuleStyle = (rule, declarations) => {
    const style = document.createElement('span').style;
    style.cssText = declarations;
    return new Proxy(style, {
        get(target, key) {
            const value = target[key];
            if (typeof value !== 'function') return key === 'parentRule' ? rule : value;
            return function (...args) {
                const result = value.apply(target, args);
                if (key === 'setProperty' || key === 'removeProperty') rule.__touch();
                return result;
            };
        },
        set(target, key, value) {
            target[key] = value;
            rule.__touch();
            return true;
        },
    });
};
// The descriptors of @font-face and the like, which are no properties of elements: a plain list.
const cssDescriptors = (rule, parts) => {
    const names = [], values = new Map();
    for (const part of parts) {
        const colon = part.text.indexOf(':');
        if (part.block || colon < 0) continue;
        const name = part.text.slice(0, colon).trim().toLowerCase();
        if (!values.has(name)) names.push(name);
        values.set(name, part.text.slice(colon + 1).trim());
    }
    const style = {
        get length() { return names.length; },
        item(i) { return names[i] ?? ''; },
        getPropertyValue(name) { return values.get(String(name).toLowerCase()) ?? ''; },
        getPropertyPriority() { return ''; },
        setProperty(name, value) {
            name = String(name).toLowerCase();
            if (!values.has(name)) names.push(name);
            values.set(name, String(value));
            rule.__touch();
        },
        removeProperty(name) {
            name = String(name).toLowerCase();
            const old = values.get(name) ?? '';
            if (values.delete(name)) names.splice(names.indexOf(name), 1), rule.__touch();
            return old;
        },
        get cssText() { return names.map(n => n + ': ' + values.get(n) + ';').join(' '); },
        get parentRule() { return rule; },
    };
    for (const [name, key] of [['font-family', 'fontFamily'], ['src', 'src'], ['font-weight', 'fontWeight'], ['font-style', 'fontStyle'],
        ['font-display', 'fontDisplay'], ['unicode-range', 'unicodeRange'], ['font-stretch', 'fontStretch']])
        Object.defineProperty(style, key, { get() { return this.getPropertyValue(name); }, set(v) { this.setProperty(name, v); }, enumerable: true });
    return style;
};
const cssIndent = (text) => text.split('\n').map(line => '  ' + line).join('\n');
// A rule with rules in it.
class CSSGroupingRule extends CSSRule {
    get cssRules() {
        if (!this.__rules) {
            this.__rules = new CSSRuleList();
            for (const part of this.__parts)
                if (part.block || part.text[0] === '@') this.__rules.push(cssRuleOf(part.text, this.__sheet, this));
        }
        return this.__rules;
    }
    insertRule(rule, index = 0) {
        const list = this.cssRules;
        index = Number(index) >>> 0;
        if (index > list.length) throw new DOMException('The index is not in the allowed range.', 'IndexSizeError');
        list.splice(index, 0, cssRuleOf(String(rule).trim(), this.__sheet, this));
        this.__touch();
        return index;
    }
    deleteRule(index) {
        const list = this.cssRules;
        index = Number(index) >>> 0;
        if (index >= list.length) throw new DOMException('The index is not in the allowed range.', 'IndexSizeError');
        list.splice(index, 1);
        this.__touch();
    }
    __serialize() {
        const inner = [...this.cssRules].map(rule => cssIndent(rule.cssText)).join('\n');
        return this.__prelude + ' {' + (inner ? '\n' + inner + '\n' : ' ') + '}';
    }
}
class CSSConditionRule extends CSSGroupingRule {
    get conditionText() { return this.__prelude.replace(/^@[\w-]+\s*/, ''); }
}
class CSSMediaRule extends CSSConditionRule {
    get type() { return 4; }
    get media() {
        const text = this.conditionText, items = text ? text.split(',').map(s => s.trim()) : [];
        return { mediaText: text, length: items.length, item: (i) => items[i] ?? null, toString: () => text };
    }
}
class CSSSupportsRule extends CSSConditionRule {
    get type() { return 12; }
}
class CSSContainerRule extends CSSConditionRule {
    get containerName() { const m = /^([\w-]+)\s*\(/.exec(this.conditionText); return m && !/^(not|and|or)$/i.test(m[1]) ? m[1] : ''; }
    get containerQuery() { return this.conditionText.slice(this.containerName.length).trim(); }
}
class CSSLayerBlockRule extends CSSGroupingRule {
    get name() { return this.__prelude.replace(/^@layer\s*/i, ''); }
}
class CSSLayerStatementRule extends CSSRule {
    get nameList() { return this.__prelude.replace(/^@layer\s*/i, '').split(',').map(s => s.trim()); }
    __serialize() { return this.__prelude + ';'; }
}
class CSSStyleRule extends CSSGroupingRule {
    get type() { return 1; }
    get selectorText() { return this.__prelude; }
    set selectorText(value) {
        this.__prelude = String(value).trim();
        this.__touch();
    }
    get style() {
        if (!this.__style)
            this.__style = cssRuleStyle(this, this.__parts.filter(p => !p.block && p.text[0] !== '@').map(p => p.text).join(';'));
        return this.__style;
    }
    set style(value) { this.style.cssText = value; }
    __serialize() {
        const own = this.style.cssText;
        const inner = [...this.cssRules].map(rule => cssIndent(rule.cssText)).join('\n');
        return this.__prelude + ' {' + (own ? ' ' + own : '') + (inner ? '\n' + inner + '\n' : ' ') + '}';
    }
}
class CSSKeyframeRule extends CSSRule {
    get type() { return 8; }
    get keyText() { return this.__prelude.split(',').map(k => /^from$/i.test(k.trim()) ? '0%' : /^to$/i.test(k.trim()) ? '100%' : k.trim()).join(','); }
    set keyText(value) {
        this.__prelude = String(value).trim();
        this.__touch();
    }
    get style() {
        if (!this.__style) this.__style = cssRuleStyle(this, this.__parts.filter(p => !p.block).map(p => p.text).join(';'));
        return this.__style;
    }
    __serialize() {
        const own = this.style.cssText;
        return this.keyText + ' {' + (own ? ' ' + own : '') + ' }';
    }
}
class CSSKeyframesRule extends CSSRule {
    get type() { return 7; }
    get name() { return this.__prelude.replace(/^@(-webkit-)?keyframes\s*/i, '').replace(/^["'](.*)["']$/, '$1'); }
    set name(value) {
        this.__prelude = '@keyframes ' + value;
        this.__touch();
    }
    get cssRules() {
        if (!this.__rules) {
            this.__rules = new CSSRuleList();
            for (const part of this.__parts)
                if (part.block) this.__rules.push(cssRuleOf(part.text, this.__sheet, this, CSSKeyframeRule));
        }
        return this.__rules;
    }
    get length() { return this.cssRules.length; }
    appendRule(rule) {
        this.cssRules.push(cssRuleOf(String(rule).trim(), this.__sheet, this, CSSKeyframeRule));
        this.__touch();
    }
    findRule(key) {
        const want = String(key).split(',').map(k => /^from$/i.test(k.trim()) ? '0%' : /^to$/i.test(k.trim()) ? '100%' : k.trim()).join(',');
        return [...this.cssRules].reverse().find(rule => rule.keyText === want) ?? null;
    }
    deleteRule(key) {
        const rule = this.findRule(key);
        if (!rule) return;
        this.cssRules.splice(this.cssRules.indexOf(rule), 1);
        this.__touch();
    }
    __serialize() {
        const inner = [...this.cssRules].map(rule => cssIndent(rule.cssText)).join('\n');
        return '@keyframes ' + this.name + ' {' + (inner ? '\n' + inner + '\n' : ' ') + '}';
    }
}
// @font-face, @page, @property, @counter-style: descriptors.
class CSSFontFaceRule extends CSSRule {
    get type() { return 5; }
    get style() { return this.__style ??= cssDescriptors(this, this.__parts); }
    __serialize() {
        const own = this.style.cssText;
        return this.__prelude + ' {' + (own ? ' ' + own : '') + ' }';
    }
}
class CSSPageRule extends CSSFontFaceRule {
    get type() { return 6; }
    get selectorText() { return this.__prelude.replace(/^@page\s*/i, ''); }
}
class CSSPropertyRule extends CSSFontFaceRule {
    get type() { return 0; }
    get name() { return this.__prelude.replace(/^@property\s*/i, ''); }
    get syntax() { return this.style.getPropertyValue('syntax').replace(/^["'](.*)["']$/, '$1'); }
    get inherits() { return this.style.getPropertyValue('inherits') === 'true'; }
    get initialValue() { return this.style.getPropertyValue('initial-value') || null; }
}
class CSSCounterStyleRule extends CSSFontFaceRule {
    get type() { return 11; }
    get name() { return this.__prelude.replace(/^@counter-style\s*/i, ''); }
}
class CSSImportRule extends CSSRule {
    get type() { return 3; }
    get href() {
        const m = /^@import\s+(?:url\(\s*)?(?:"([^"]*)"|'([^']*)'|([^\s)]*))/i.exec(this.__prelude);
        return m ? m[1] ?? m[2] ?? m[3] ?? '' : '';
    }
    get media() {
        const text = this.__prelude.replace(/^@import\s+(?:url\([^)]*\)|"[^"]*"|'[^']*')\s*/i, '').replace(/^(layer(\([^)]*\))?|supports\([^)]*\))\s*/gi, '');
        return { mediaText: text, length: text ? text.split(',').length : 0, toString: () => text };
    }
    get layerName() { const m = /\blayer(?:\(([^)]*)\))?/i.exec(this.__prelude.replace(/^@import\s+(?:url\([^)]*\)|"[^"]*"|'[^']*')/i, '')); return m ? m[1] ?? '' : null; }
    get styleSheet() { return null; }
    __serialize() { return '@import url("' + this.href + '")' + (this.media.mediaText ? ' ' + this.media.mediaText : '') + ';'; }
}
class CSSNamespaceRule extends CSSRule {
    get type() { return 10; }
    get prefix() { const m = /^@namespace\s+([\w-]+)\s+(url\(|["'])/i.exec(this.__prelude); return m ? m[1] : ''; }
    get namespaceURI() { const m = /(?:url\(\s*)?["']?([^"')]*)["']?\)?$/.exec(this.__prelude.replace(/^@namespace\s+([\w-]+\s+)?/i, '')); return m ? m[1] : ''; }
    __serialize() { return this.__prelude + ';'; }
}
// A rule of a sheet, from its text. kind: the class of a rule that the text alone does not show.
const cssRuleOf = (text, sheet = null, parent = null, kind = null) => {
    const open = text.indexOf('{');
    const block = open >= 0 && text[text.length - 1] === '}';
    const prelude = (block ? text.slice(0, open) : text.replace(/;$/, '')).trim().replace(/\s+/g, ' ');
    const at = /^@([\w-]+)/.exec(prelude);
    const name = at ? at[1].toLowerCase().replace(/^-webkit-/, '') : '';
    const C = kind ?? (!at ? CSSStyleRule
        : name === 'media' ? CSSMediaRule : name === 'supports' ? CSSSupportsRule : name === 'container' ? CSSContainerRule
        : name === 'layer' ? (block ? CSSLayerBlockRule : CSSLayerStatementRule)
        : name === 'keyframes' ? CSSKeyframesRule : name === 'font-face' ? CSSFontFaceRule : name === 'page' ? CSSPageRule
        : name === 'property' ? CSSPropertyRule : name === 'counter-style' ? CSSCounterStyleRule
        : name === 'import' ? CSSImportRule : name === 'namespace' ? CSSNamespaceRule
        : block ? CSSGroupingRule : CSSRule);
    const rule = new C();
    hidden(rule, '__text', text);
    hidden(rule, '__prelude', prelude);
    hidden(rule, '__parts', block ? cssPartsOf(text.slice(open + 1, -1)) : []);
    hidden(rule, '__sheet', sheet);
    hidden(rule, '__parent', parent);
    hidden(rule, '__dirty', false);
    hidden(rule, '__style', null);
    hidden(rule, '__rules', null);
    if (C === CSSRule || C === CSSGroupingRule) hidden(rule, '__serialize', C === CSSRule ? () => text : rule.__serialize);
    return rule;
};
// The rules of a sheet's text.
const cssRulesOf = (text, sheet = null) =>
    cssPartsOf(text).filter(part => part.block || part.text[0] === '@').map(part => cssRuleOf(part.block ? part.text : part.text + ';', sheet));
for (const C of [CSSRule, CSSStyleRule, CSSGroupingRule, CSSConditionRule, CSSMediaRule, CSSSupportsRule, CSSContainerRule,
    CSSLayerBlockRule, CSSLayerStatementRule, CSSKeyframesRule, CSSKeyframeRule, CSSFontFaceRule, CSSPageRule, CSSPropertyRule,
    CSSCounterStyleRule, CSSImportRule, CSSNamespaceRule])
    define(C.name, C);
class CSSStyleSheet {
    constructor(owner) {
        // new CSSStyleSheet(): a constructed sheet, which documents and shadow roots adopt.
        if (owner !== undefined && (typeof owner !== 'object' || owner === null || owner.key !== sheetOwnerKey)) owner = undefined;
        else if (owner) owner = owner.element;
        hidden(this, '__owner', owner || null);
        // The rules (one list, which insertRule and deleteRule change) and the text they are of.
        hidden(this, '__list', null);
        hidden(this, '__base', '');
        if (!owner) {
            hidden(this, '__text', '');
            hidden(this, '__box', newConstructedSheet());
        }
        this.disabled = false;
        this.href = owner && owner.localName === 'link' ? owner.href : null;
        this.title = null;
        this.type = 'text/css';
    }
    get ownerNode() { return this.__owner; }
    get media() { return { mediaText: this.__owner ? this.__owner.media || '' : '', length: 0 }; }
    get cssRules() {
        // A <link>'s sheet as loaded, a <style>'s text. A new text (the element's text changed) gives new rules.
        const owner = this.__owner;
        if (owner && owner.localName === 'link' && !owner.hasAttribute('crossorigin')) {
            // The rules of a sheet of another origin are not for the page (without CORS).
            const url = /^https?:/.test(owner.href) ? new URL(owner.href) : null;
            if (url && /^https?:/.test(location.href) && url.origin !== location.origin)
                throw new DOMException('Not allowed to access cross-origin stylesheet', 'SecurityError');
        }
        const text = !owner ? this.__text : owner.localName === 'link' ? owner.__sheetText() || '' : owner.textContent;
        if (this.__list && this.__base === text) return this.__list;
        const list = this.__list ?? new CSSRuleList();
        list.length = 0;
        list.push(...cssRulesOf(text, this));
        this.__list = list;
        this.__base = text;
        return list;
    }
    get rules() { return this.cssRules; }
    insertRule(rule, index = 0) {
        const list = this.cssRules;
        index = Number(index) >>> 0;
        if (index > list.length) throw new DOMException(`Failed to execute 'insertRule' on 'CSSStyleSheet': The index provided (${index}) is larger than the maximum index (${list.length}).`, 'IndexSizeError');
        list.splice(index, 0, cssRuleOf(String(rule).trim(), this));
        this.__sync();
        return index;
    }
    addRule(selector, style, index) {
        this.insertRule(selector + '{' + style + '}', index ?? this.cssRules.length);
        return -1;
    }
    deleteRule(index) {
        const list = this.cssRules;
        index = Number(index) >>> 0;
        if (index >= list.length) throw new DOMException(`Failed to execute 'deleteRule' on 'CSSStyleSheet': The index provided (${index}) is outside the range [0, ${list.length}).`, 'IndexSizeError');
        list.splice(index, 1);
        this.__sync();
    }
    removeRule(index) { this.deleteRule(index ?? 0); }
    replaceSync(text) {
        if (this.__owner) throw new DOMException("Failed to execute 'replaceSync' on 'CSSStyleSheet': Can't call replaceSync on non-constructed CSSStyleSheets.", 'NotAllowedError');
        this.__text = String(text);
        setConstructedSheet(this.__box, this.__text);
    }
    replace(text) { this.replaceSync(text); return Promise.resolve(this); }
    __sync() {
        const text = this.__list.map((rule) => rule.__raw()).join('\n');
        if (!this.__owner) {
            setConstructedSheet(this.__box, text);
            return;
        }
        // The rules go with the element, out of the DOM: the page's style pass reads them while its text is the same.
        if (this.__owner.localName === 'link') return;
        setSheetText(this.__owner, text, this.__base);
    }
}
define('CSSStyleSheet', CSSStyleSheet);
define('StyleSheet', CSSStyleSheet);
define('CSSRuleList', CSSRuleList);
hidden(global, '__makeStyleSheet', (element) => new CSSStyleSheet({ key: sheetOwnerKey, element }));
// adoptedStyleSheets of documents and shadow roots: an array that takes constructed sheets.
{
    const lists = new WeakMap();
    const check = sheet => {
        if (!(sheet instanceof CSSStyleSheet) || sheet.__owner)
            throw new DOMException("Failed to set the 'adoptedStyleSheets' property: Can't adopt non-constructed stylesheets.", 'NotAllowedError');
    };
    const raw = new WeakMap();  // node -> the array behind its list
    const listOf = node => {
        let list = lists.get(node);
        if (!list) {
            const array = [];
            const sync = () => adoptSheets(node, array.map(s => s.__box));
            raw.set(node, { array, sync });
            list = new Proxy(array, {
                set(target, key, value) {
                    if (key !== 'length') check(value);
                    target[key] = value;
                    sync();
                    return true;
                },
                deleteProperty(target, key) {
                    delete target[key];
                    sync();
                    return true;
                },
            });
            lists.set(node, list);
        }
        return list;
    };
    for (const C of [Document, ShadowRoot]) {
        Object.defineProperty(C.prototype, 'adoptedStyleSheets', {
            get() { return listOf(this); },
            set(sheets) {
                const next = [...sheets];
                next.forEach(check);
                listOf(this);
                const { array, sync } = raw.get(this);
                array.length = 0;
                array.push(...next);
                sync();
            },
            configurable: true,
            enumerable: true,
        });
    }
}
hidden(global, '__makeFontFaceSet', () => {
    const set = new EventTarget();
    // `ready` waits for the font files of the page's @font-face rules.
    let ready = null, settle = null;
    Object.defineProperty(set, 'ready', { get() {
        if (!ready) ready = document.__fontsPending() > 0 ? new Promise((resolve) => { settle = resolve; }) : Promise.resolve(set);
        return ready;
    } });
    Object.defineProperty(set, 'status', { get: () => (document.__fontsPending() > 0 ? 'loading' : 'loaded') });
    hidden(global, '__fontsSettled', () => {
        if (settle) settle(set);
        settle = null;
        // A font face that comes later makes a new promise.
        ready = null;
        set.dispatchEvent(new Event('loadingdone'));
    });
    set.check = () => true;
    set.load = () => Promise.resolve([]);
    set.add = () => set;
    set.delete = () => false;
    set.has = () => false;
    set.clear = () => {};
    // The faces of the page's @font-face rules, with those that a script added.
    const added = [];
    const faces = () => document.__fontFaces().map((f) => {
        const face = new FontFace(f.family, '');
        face.weight = f.weight;
        face.style = f.style;
        face.unicodeRange = f.unicodeRange;
        return face;
    }).concat(added);
    set.add = (face) => { if (!added.includes(face)) added.push(face); return set; };
    set.has = (face) => added.includes(face);
    set.forEach = (fn, self) => faces().forEach((face) => fn.call(self, face, face, set));
    Object.defineProperty(set, 'size', { get: () => faces().length });
    set.values = set.keys = set[Symbol.iterator] = function* () { yield* faces(); };
    return set;
});
define('FontFace', class FontFace {
    constructor(family, source, descriptors) {
        this.family = family; this.source = source; this.status = 'loaded'; this.loaded = Promise.resolve(this);
        this.unicodeRange = (descriptors && descriptors.unicodeRange) || 'U+0-10FFFF';
    }
    load() { return Promise.resolve(this); }
});
define('CSS', {
    supports(property, value) {
        if (value === undefined) {
            const m = /^\s*\(?\s*([\w-]+)\s*:\s*(.+?)\s*\)?\s*$/.exec(String(property));
            if (!m) return false;
            property = m[1]; value = m[2];
        }
        const probe = document.createElement('div').style;
        probe.setProperty(property, value);
        return probe.getPropertyValue(property) !== '';
    },
    escape(s) {
        return String(s).replace(/([\0-\x1f\x7f]|^-?\d)|^-$|[^\0-\x1f\x7f-\uFFFF\w-]/g, (ch, control) =>
            control ? (ch === '\0' ? '\uFFFD' : '\\' + ch.charCodeAt(0).toString(16) + ' ') : '\\' + ch);
    },
});

// --------------------------------------------------------------------------------------------- matchMedia ---
class MediaQueryList extends EventTarget {
    constructor(media) {
        super();
        hidden(this, '__media', media);
        hidden(this, '__last', global.__matchesMedia(media));
        hidden(this, 'onchange', null);
        mediaLists.add(new WeakRef(this));
    }
    get media() { return this.__media; }
    get matches() { return global.__matchesMedia(this.__media); }
    addListener(fn) { this.addEventListener('change', fn); }
    removeListener(fn) { this.removeEventListener('change', fn); }
}
const mediaLists = new Set();
define('MediaQueryList', MediaQueryList);
hidden(global, '__makeMediaQueryList', (media) => new MediaQueryList(media));
// A resize can change what a list matches: the page calls this after layout.
function checkMediaLists() {
    for (const ref of mediaLists) {
        const list = ref.deref();
        if (!list) { mediaLists.delete(ref); continue; }
        const now = list.matches;
        if (now === list.__last) continue;
        list.__last = now;
        const event = new Event('change');
        Object.defineProperty(event, 'matches', { value: now });
        Object.defineProperty(event, 'media', { value: list.media });
        if (typeof list.onchange === 'function') list.onchange.call(list, event);
        list.dispatchEvent(event);
    }
}

// --------------------------------------------------------------------------------------- AbortController ---
class AbortSignal extends EventTarget {
    constructor() {
        super();
        hidden(this, '__aborted', false);
        hidden(this, '__reason', undefined);
        hidden(this, 'onabort', null);
    }
    get aborted() { return this.__aborted; }
    get reason() { return this.__reason; }
    throwIfAborted() { if (this.__aborted) throw this.__reason; }
    __abort(reason) {
        if (this.__aborted) return;
        this.__aborted = true;
        this.__reason = reason === undefined ? new DOMException('signal is aborted without reason', 'AbortError') : reason;
        const event = new Event('abort');
        if (typeof this.onabort === 'function') this.onabort.call(this, event);
        this.dispatchEvent(event);
    }
    static abort(reason) { const s = new AbortSignal(); s.__abort(reason); return s; }
    static timeout(ms) {
        const s = new AbortSignal();
        setTimeout(() => s.__abort(new DOMException('signal timed out', 'TimeoutError')), ms);
        return s;
    }
    static any(signals) {
        const s = new AbortSignal();
        for (const x of signals) {
            if (x.aborted) { s.__abort(x.reason); break; }
            x.addEventListener('abort', () => s.__abort(x.reason), { once: true });
        }
        return s;
    }
}
class AbortController {
    constructor() { hidden(this, '__signal', new AbortSignal()); }
    get signal() { return this.__signal; }
    abort(reason) { this.__signal.__abort(reason); }
}
define('AbortSignal', AbortSignal);
define('AbortController', AbortController);

// --------------------------------------------------------------------------------------- Blob, File, FormData ---
const encoder = new TextEncoder();
const toBytes = (part) => {
    if (part instanceof Blob) return part.__bytes;
    if (part instanceof ArrayBuffer) return new Uint8Array(part.slice(0));
    if (ArrayBuffer.isView(part)) return new Uint8Array(part.buffer.slice(part.byteOffset, part.byteOffset + part.byteLength));
    return encoder.encode(String(part));
};
class Blob {
    constructor(parts = [], options = {}) {
        const chunks = Array.from(parts, toBytes);
        const size = chunks.reduce((n, c) => n + c.length, 0);
        const bytes = new Uint8Array(size);
        let at = 0;
        for (const c of chunks) { bytes.set(c, at); at += c.length; }
        hidden(this, '__bytes', bytes);
        hidden(this, '__type', String(options.type || '').toLowerCase());
    }
    get size() { return this.__bytes.length; }
    get type() { return this.__type; }
    slice(start = 0, end = this.size, type = '') {
        const b = new Blob([], { type });
        b.__bytes = this.__bytes.slice(start, end);
        return b;
    }
    text() { return Promise.resolve(new TextDecoder().decode(this.__bytes)); }
    arrayBuffer() { return Promise.resolve(this.__bytes.slice().buffer); }
    bytes() { return Promise.resolve(this.__bytes.slice()); }
    stream() {
        const bytes = this.__bytes.slice();
        return new ReadableStream({ start(c) { if (bytes.length) c.enqueue(bytes); c.close(); } });
    }
}
class File extends Blob {
    constructor(parts, name, options = {}) {
        super(parts, options);
        hidden(this, '__name', String(name));
        hidden(this, '__lastModified', options.lastModified ?? Date.now());
    }
    get name() { return this.__name; }
    get lastModified() { return this.__lastModified; }
}
class FileReader extends EventTarget {
    constructor() { super(); this.result = null; this.error = null; this.readyState = 0; }
    __read(blob, convert) {
        this.readyState = 1;
        setTimeout(() => {
            this.result = convert(blob.__bytes, blob);
            this.readyState = 2;
            for (const type of ['load', 'loadend']) {
                fireAt(this, new ProgressEvent(type, { lengthComputable: true, loaded: blob.size, total: blob.size }));
            }
        }, 0);
    }
    readAsText(blob) { this.__read(blob, (b) => new TextDecoder().decode(b)); }
    readAsArrayBuffer(blob) { this.__read(blob, (b) => b.slice().buffer); }
    readAsDataURL(blob) {
        this.__read(blob, (b, x) => {
            let s = '';
            for (let i = 0; i < b.length; ++i) s += String.fromCharCode(b[i]);
            return 'data:' + (x.type || 'application/octet-stream') + ';base64,' + btoa(s);
        });
    }
    abort() {}
}
class FormData {
    constructor(form) {
        hidden(this, '__entries', []);
        if (form) {
            for (const el of form.elements) {
                if (!el.name || el.disabled) continue;
                const type = (el.type || '').toLowerCase();
                if ((type === 'checkbox' || type === 'radio') && !el.checked) continue;
                if (type === 'submit' || type === 'button' || type === 'reset' || type === 'image') continue;
                if (type === 'file') {
                    for (const f of el.files) this.append(el.name, f);
                    if (!el.files.length) this.append(el.name, new File([], '', { type: 'application/octet-stream' }));
                    continue;
                }
                if (el.tagName === 'SELECT') {
                    for (const o of el.options) if (o.selected) this.append(el.name, o.value);
                    continue;
                }
                this.append(el.name, el.value);
            }
        }
    }
    append(name, value, filename) {
        this.__entries.push([String(name), value instanceof Blob ? (value instanceof File ? value : new File([value], filename || 'blob', { type: value.type })) : String(value)]);
    }
    set(name, value, filename) { this.delete(name); this.append(name, value, filename); }
    get(name) { const e = this.__entries.find((x) => x[0] === String(name)); return e ? e[1] : null; }
    getAll(name) { return this.__entries.filter((x) => x[0] === String(name)).map((x) => x[1]); }
    has(name) { return this.__entries.some((x) => x[0] === String(name)); }
    delete(name) { this.__entries = this.__entries.filter((x) => x[0] !== String(name)); }
    forEach(fn, self) { for (const [k, v] of this.__entries) fn.call(self, v, k, this); }
    entries() { return this.__entries[Symbol.iterator](); }
    keys() { return this.__entries.map((x) => x[0])[Symbol.iterator](); }
    values() { return this.__entries.map((x) => x[1])[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
}
define('Blob', Blob);

// ---------------------------------------------------------------------------------------------- ImageData ---
// The pixels of getImageData and putImageData: RGBA, 4 bytes for each pixel, rows from the top.
class ImageData {
    #width; #height; #data;
    constructor(first, second, third) {
        if (first instanceof Uint8ClampedArray) {
            const width = second >>> 0, pixels = first.length / 4;
            if (!width) throw new DOMException('The source width is 0.', 'IndexSizeError');
            if (first.length % 4 || pixels % width)
                throw new DOMException('The input data length is not a multiple of (4 * width).', 'IndexSizeError');
            const height = third === undefined ? pixels / width : third >>> 0;
            if (height * width !== pixels)
                throw new DOMException('The input data length is not equal to (4 * width * height).', 'IndexSizeError');
            this.#width = width; this.#height = height; this.#data = first;
            return;
        }
        if (arguments.length < 2) throw new TypeError("Failed to construct 'ImageData': 2 arguments required.");
        const width = first >>> 0, height = second >>> 0;
        if (!width || !height) throw new DOMException(`The source ${width ? 'height' : 'width'} is 0.`, 'IndexSizeError');
        this.#width = width; this.#height = height; this.#data = new Uint8ClampedArray(width * height * 4);
    }
    get width() { return this.#width; }
    get height() { return this.#height; }
    get data() { return this.#data; }
    get colorSpace() { return 'srgb'; }
    get [Symbol.toStringTag]() { return 'ImageData'; }
}
define('ImageData', ImageData);

// The picture of a canvas as a PNG Blob, to the callback after the current task.
hidden(HTMLImageElement.prototype, 'decode', function decode() {
    return new Promise((resolve, reject) => {
        const end = () => {
            this.removeEventListener('load', end);
            this.removeEventListener('error', end);
            if (this.currentSrc && this.naturalWidth) resolve();
            else reject(new DOMException('The source image cannot be decoded.', 'EncodingError'));
        };
        if (this.complete) return end();
        this.addEventListener('load', end);
        this.addEventListener('error', end);
    });
});

hidden(HTMLCanvasElement.prototype, 'toBlob', function toBlob(callback, type, quality) {
    if (typeof callback !== 'function')
        throw new TypeError("Failed to execute 'toBlob' on 'HTMLCanvasElement': The callback provided as parameter 1 is not a function.");
    const url = this.toDataURL(type, quality), comma = url.indexOf(',');
    const blob = comma + 1 >= url.length ? null
        : new Blob([Uint8Array.from(atob(url.slice(comma + 1)), (ch) => ch.charCodeAt(0))], { type: 'image/png' });
    setTimeout(() => callback(blob), 0);
});
// createImageBitmap: the picture is an image of its own, or a canvas when the call cuts, turns or scales it.
{
    const key = {};
    class ImageBitmap {
        constructor(k, source, width, height, premultiplied, pixels) {
            if (k !== key) throw new TypeError('Illegal constructor');
            hidden(this, '__premultiplied', premultiplied);
            hidden(this, '__pixels', pixels);
            hidden(this, '__bitmap', source);
            hidden(this, '__size', [width, height]);
        }
        get width() { return this.__size[0]; }
        get height() { return this.__size[1]; }
        close() { this.__bitmap = this.__pixels = null; this.__size = [0, 0]; }
        get [Symbol.toStringTag]() { return 'ImageBitmap'; }
    }
    define('ImageBitmap', ImageBitmap);
    define('createImageBitmap', async function createImageBitmap(source, ...rest) {
        const part = typeof rest[0] === 'number', options = rest[part ? 4 : 0] || {};
        let image = source;
        if (source instanceof Blob) {
            image = new Image();
            const url = URL.createObjectURL(source);
            image.src = url;
            try { await image.decode(); } catch { throw new DOMException('The source image could not be decoded.', 'InvalidStateError'); }
            finally { URL.revokeObjectURL(url); }
        } else if (source instanceof HTMLImageElement) {
            if (!source.complete || !source.naturalWidth) throw new DOMException('The image element contains no image.', 'InvalidStateError');
        } else if (!(source instanceof HTMLCanvasElement || source instanceof HTMLVideoElement || source instanceof ImageData || source instanceof ImageBitmap))
            throw new TypeError("Failed to execute 'createImageBitmap': The provided value is not of type '(Blob or HTMLCanvasElement or HTMLImageElement or HTMLVideoElement or ImageBitmap or ImageData)'.");
        const width = image.naturalWidth || image.videoWidth || image.width, height = image.naturalHeight || image.videoHeight || image.height;
        let [x, y, w, h] = part ? rest : [0, 0, width, height];
        if (!w || !h) throw new RangeError("Failed to execute 'createImageBitmap': The crop rect width or height is 0.");
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }
        const premultiplied = options.premultiplyAlpha !== 'none';
        const outW = options.resizeWidth || (options.resizeHeight ? Math.ceil(w * options.resizeHeight / h) : w);
        const outH = options.resizeHeight || (options.resizeWidth ? Math.ceil(h * options.resizeWidth / w) : h);
        if (source instanceof Blob && !part && outW === width && outH === height && options.imageOrientation !== 'flipY')
            return new ImageBitmap(key, image, width, height, premultiplied);
        // (A canvas loses the colors of the pixels with an alpha of 0: an ImageData keeps its own.)
        let pixels = image instanceof ImageBitmap ? image.__pixels : image instanceof ImageData ? image : null;
        if (pixels) {
            const from = pixels, flip = options.imageOrientation === 'flipY';
            pixels = outW === w && outH === h ? new ImageData(w, h) : null;
            for (let row = 0; pixels && row < h; ++row) {
                const line = y + row, left = Math.max(x, 0), right = Math.min(x + w, width);
                if (line >= 0 && line < height && left < right)
                    pixels.data.set(from.data.subarray((line * width + left) * 4, (line * width + right) * 4), ((flip ? h - 1 - row : row) * w + left - x) * 4);
            }
        }
        if (image instanceof ImageData) {
            const c = document.createElement('canvas');
            [c.width, c.height] = [width, height];
            c.getContext('2d').putImageData(image, 0, 0);
            image = c;
        }
        const canvas = document.createElement('canvas'), context = canvas.getContext('2d');
        [canvas.width, canvas.height] = [outW, outH];
        context.imageSmoothingEnabled = options.resizeQuality !== 'pixelated';
        if (options.imageOrientation === 'flipY') context.setTransform(1, 0, 0, -1, 0, outH);
        // (What is outside the source stays transparent.)
        context.scale(outW / w, outH / h);
        context.drawImage(image, -x, -y, width, height);
        return new ImageBitmap(key, canvas, outW, outH, premultiplied, pixels);
    });
}
define('File', File);
define('FileReader', FileReader);
define('FormData', FormData);
// The files that the user gives to the page (a file field, a drop): native code has [name, type, lastModified, bytes]
// for each.
{
    const makeList = (files) => Object.setPrototypeOf(files, FileList.prototype);
    const makeFile = ([name, type, lastModified, bytes]) => {
        const f = new File([], name, { type, lastModified });
        f.__bytes = new Uint8Array(bytes);
        return f;
    };
    let Transfer, Item;
    const load = lazy(['DataTransfer', 'DataTransferItem', 'DataTransferItemList'], () => {
        // An item with the data null: before the drop, a page gets only the types.
        Item = class DataTransferItem {
            constructor(kind, type, data) { hidden(this, '__kind', kind); hidden(this, '__type', type); hidden(this, '__data', data); }
            get kind() { return this.__kind; }
            get type() { return this.__type; }
            getAsFile() { return this.__kind === 'file' ? this.__data : null; }
            getAsString(callback) {
                if (this.__kind === 'string' && typeof callback === 'function') setTimeout(() => callback(this.__data), 0);
            }
        };
        const formatOf = (format) => {
            format = String(format).toLowerCase();
            return format === 'text' ? 'text/plain' : format === 'url' ? 'text/uri-list' : format;
        };
        const noItem = (list) => { list.__files = null; };
        class DataTransferItemList {
            constructor() { hidden(this, '__items', []); hidden(this, '__files', null); }
            get length() { return this.__items.length; }
            add(data, type) {
                const item = data instanceof File ? new Item('file', data.type, data) : new Item('string', formatOf(type), String(data));
                if (item.kind === 'string' && this.__items.some((x) => x.kind === 'string' && x.type === item.type))
                    throw new DOMException('An item with this type already exists.', 'NotSupportedError');
                this[this.__items.length] = item;
                this.__items.push(item);
                noItem(this);
                return item;
            }
            remove(index) {
                if (!(index in this.__items)) return;
                this.__items.splice(index, 1);
                for (let i = 0; i < this.__items.length; ++i) this[i] = this.__items[i];
                delete this[this.__items.length];
                noItem(this);
            }
            clear() { while (this.length) this.remove(this.length - 1); }
            [Symbol.iterator]() { return this.__items[Symbol.iterator](); }
        }
        Transfer = class DataTransfer {
            constructor() {
                hidden(this, '__items', new DataTransferItemList());
                hidden(this, '__effect', 'none');
                hidden(this, '__allowed', 'none');
            }
            get dropEffect() { return this.__effect; }
            set dropEffect(value) { if (['none', 'copy', 'link', 'move'].includes(value)) this.__effect = value; }
            get effectAllowed() { return this.__allowed; }
            set effectAllowed(value) {
                if (['none', 'copy', 'copyLink', 'copyMove', 'link', 'linkMove', 'move', 'all', 'uninitialized'].includes(value)) this.__allowed = value;
            }
            get items() { return this.__items; }
            get types() {
                const types = [];
                for (const item of this.__items) if (item.kind === 'string') types.push(item.type);
                for (const item of this.__items) if (item.kind === 'file') { types.push('Files'); break; }
                return Object.freeze(types);
            }
            get files() {
                return this.__items.__files ??= makeList(Array.from(this.__items).filter((x) => x.kind === 'file' && x.__data).map((x) => x.__data));
            }
            getData(format) {
                format = formatOf(format);
                const item = Array.from(this.__items).find((x) => x.kind === 'string' && x.type === format);
                return item ? item.__data : '';
            }
            setData(format, data) { this.clearData(format); this.__items.add(data, format); }
            clearData(format) {
                for (let i = this.__items.length - 1; i >= 0; --i) {
                    const item = this.__items[i];
                    if (item.kind === 'string' && (format === undefined || item.type === formatOf(format))) this.__items.remove(i);
                }
            }
            setDragImage() {}
        };
        define('DataTransfer', Transfer);
        define('DataTransferItem', Item);
        define('DataTransferItemList', DataTransferItemList);
    });
    // The DataTransfer of a drag from outside the page: of a drop with its files, or before it with the types only.
    const makeTransfer = (list, dropped) => {
        load();
        const transfer = new Transfer(), items = transfer.items;
        for (const entry of list) {
            if (dropped) { items.add(makeFile(entry)); continue; }
            items[items.length] = new Item('file', entry, null);
            items.__items.push(items[items.length]);
        }
        transfer.__effect = 'copy';
        transfer.__allowed = 'all';
        return transfer;
    };
    global.__fileMakers((list) => makeList(list.map(makeFile)), makeTransfer);
    delete global.__fileMakers;
}
const blobUuid = crypto.randomUUID.bind(crypto);
URL.createObjectURL = (blob) => {
    if (!(blob instanceof Blob)) throw new TypeError("Failed to execute 'createObjectURL' on 'URL': parameter 1 is not of type 'Blob'.");
    const url = 'blob:' + location.origin + '/' + blobUuid();
    global.__blobAdd(url, blob.type, blob.__bytes);
    return url;
};
URL.revokeObjectURL = (url) => global.__blobRemove(String(url));

// ---------------------------------------------------------------------------------------- Headers, fetch ---
const normalizeName = (name) => {
    name = String(name);
    if (!/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(name)) throw new TypeError('Invalid header name: ' + name);
    return name.toLowerCase();
};
class Headers {
    constructor(init) {
        hidden(this, '__list', []);
        if (init instanceof Headers) init.forEach((v, k) => this.append(k, v));
        else if (Array.isArray(init)) for (const [k, v] of init) this.append(k, v);
        else if (init && typeof init === 'object') for (const k of Object.keys(init)) this.append(k, init[k]);
    }
    append(name, value) { this.__list.push([normalizeName(name), String(value).trim()]); }
    set(name, value) { name = normalizeName(name); this.delete(name); this.__list.push([name, String(value).trim()]); }
    get(name) {
        name = normalizeName(name);
        const values = this.__list.filter((x) => x[0] === name).map((x) => x[1]);
        return values.length ? values.join(', ') : null;
    }
    getSetCookie() { return []; }
    has(name) { name = normalizeName(name); return this.__list.some((x) => x[0] === name); }
    delete(name) { name = normalizeName(name); this.__list = this.__list.filter((x) => x[0] !== name); }
    forEach(fn, self) { for (const [k, v] of this.entries()) fn.call(self, v, k, this); }
    *entries() {
        const names = [...new Set(this.__list.map((x) => x[0]))].sort();
        for (const n of names) yield [n, this.get(n)];
    }
    *keys() { for (const [k] of this.entries()) yield k; }
    *values() { for (const [, v] of this.entries()) yield v; }
    [Symbol.iterator]() { return this.entries(); }
}
const bodyBytes = (body) => {
    if (body === undefined || body === null) return null;
    if (typeof body === 'string') return encoder.encode(body);
    if (body instanceof Blob) return body.__bytes;
    if (body instanceof URLSearchParams) return encoder.encode(body.toString());
    if (body instanceof ArrayBuffer) return new Uint8Array(body);
    if (ArrayBuffer.isView(body)) return new Uint8Array(body.buffer, body.byteOffset, body.byteLength);
    if (body instanceof FormData) return null;
    return encoder.encode(String(body));
};
const multipart = (form) => {
    const boundary = '----WebKitFormBoundary' + Math.random().toString(36).slice(2, 18);
    const parts = [];
    for (const [name, value] of form.__entries) {
        let head = '--' + boundary + '\r\nContent-Disposition: form-data; name="' + name.replace(/"/g, '%22') + '"';
        if (value instanceof File)
            head += '; filename="' + value.name.replace(/"/g, '%22') + '"\r\nContent-Type: ' + (value.type || 'application/octet-stream');
        parts.push(head + '\r\n\r\n', value instanceof Blob ? value : String(value), '\r\n');
    }
    parts.push('--' + boundary + '--\r\n');
    return { bytes: new Blob(parts).__bytes, type: 'multipart/form-data; boundary=' + boundary };
};
const contentTypeFor = (body) => {
    if (typeof body === 'string') return 'text/plain;charset=UTF-8';
    if (body instanceof URLSearchParams) return 'application/x-www-form-urlencoded;charset=UTF-8';
    if (body instanceof Blob && body.type) return body.type;
    return null;
};
// ------------------------------------------------------------------------------------------------ streams ---
// The Streams standard, made small: a queue that pulls on demand. Byte streams act as default streams; a strategy
// without size() counts chunks. TextDecoder.decode keeps an incomplete UTF-8 sequence when { stream: true }.
{
    const decode = TextDecoder.prototype.decode;
    hidden(TextDecoder.prototype, 'decode', function (input, options) {
        let bytes = input === undefined || input === null ? new Uint8Array(0)
            : ArrayBuffer.isView(input) ? new Uint8Array(input.buffer, input.byteOffset, input.byteLength)
            : new Uint8Array(input);
        if (this.__pending) {
            const joined = new Uint8Array(this.__pending.length + bytes.length);
            joined.set(this.__pending);
            joined.set(bytes, this.__pending.length);
            bytes = joined;
            this.__pending = null;
        }
        if (options && options.stream && this.encoding === 'utf-8') {
            let k = bytes.length, back = 0;
            while (k > 0 && back < 3 && (bytes[k - 1] & 0xC0) === 0x80) { k--; back++; }
            if (k > 0) {
                const lead = bytes[k - 1];
                const need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
                if (need > back + 1) {
                    hidden(this, '__pending', bytes.slice(k - 1));
                    bytes = bytes.subarray(0, k - 1);
                }
            }
        }
        return decode.call(this, bytes);
    });
}
const notReadable = () => new TypeError('The stream is not readable.');
const released = () => new TypeError('The reader or writer is released.');
const lockedError = () => new TypeError('The stream is locked.');
class ReadableStreamDefaultController {
    constructor(stream) { hidden(this, '__stream', stream); }
    get desiredSize() {
        const s = this.__stream;
        return s.__state === 'errored' ? null : s.__state === 'closed' ? 0 : s.__hwm - s.__queueSize;
    }
    enqueue(chunk) {
        const s = this.__stream;
        if (s.__closeRequested || s.__state !== 'readable') throw notReadable();
        if (s.__reads.length) {
            s.__reads.shift().resolve({ value: chunk, done: false });
        } else {
            const size = s.__size ? Number(s.__size(chunk)) : 1;
            s.__queue.push([chunk, size]);
            s.__queueSize += size;
        }
        s.__pullIfNeeded();
    }
    close() {
        const s = this.__stream;
        if (s.__closeRequested || s.__state !== 'readable') throw notReadable();
        s.__closeRequested = true;
        if (!s.__queue.length) s.__finishClose();
    }
    error(e) { this.__stream.__error(e); }
}
class ReadableStream {
    constructor(source = {}, strategy = {}) {
        source = source ?? {};
        for (const [k, v] of [['__state', 'readable'], ['__queue', []], ['__queueSize', 0], ['__reads', []],
            ['__reader', null], ['__closeRequested', false], ['__pulling', false], ['__pullAgain', false],
            ['__started', false], ['__stored', undefined], ['__source', source],
            ['__hwm', strategy.highWaterMark ?? 1], ['__size', strategy.size]])
            hidden(this, k, v);
        const controller = new ReadableStreamDefaultController(this);
        hidden(this, '__controller', controller);
        const started = source.start ? source.start.call(source, controller) : undefined;
        Promise.resolve(started).then(() => { this.__started = true; this.__pullIfNeeded(); }, (e) => this.__error(e));
    }
    get locked() { return this.__reader !== null; }
    __pullIfNeeded() {
        if (!this.__started || this.__state !== 'readable' || this.__closeRequested || !this.__source.pull) return;
        if (!this.__reads.length && this.__hwm - this.__queueSize <= 0) return;
        if (this.__pulling) { this.__pullAgain = true; return; }
        this.__pulling = true;
        let p;
        try { p = Promise.resolve(this.__source.pull.call(this.__source, this.__controller)); } catch (e) { p = Promise.reject(e); }
        p.then(() => {
            this.__pulling = false;
            if (this.__pullAgain) { this.__pullAgain = false; this.__pullIfNeeded(); }
        }, (e) => this.__error(e));
    }
    __finishClose() {
        this.__state = 'closed';
        for (const r of this.__reads) r.resolve({ value: undefined, done: true });
        this.__reads = [];
        if (this.__reader) this.__reader.__settle(null);
    }
    __error(e) {
        if (this.__state !== 'readable') return;
        this.__state = 'errored';
        this.__stored = e;
        this.__queue = [];
        this.__queueSize = 0;
        for (const r of this.__reads) r.reject(e);
        this.__reads = [];
        if (this.__reader) this.__reader.__settle(e);
    }
    __read() {
        if (this.__queue.length) {
            const [chunk, size] = this.__queue.shift();
            this.__queueSize -= size;
            if (this.__closeRequested && !this.__queue.length) this.__finishClose();
            else this.__pullIfNeeded();
            return Promise.resolve({ value: chunk, done: false });
        }
        if (this.__state === 'closed') return Promise.resolve({ value: undefined, done: true });
        if (this.__state === 'errored') return Promise.reject(this.__stored);
        return new Promise((resolve, reject) => { this.__reads.push({ resolve, reject }); this.__pullIfNeeded(); });
    }
    __cancel(reason) {
        if (this.__state === 'closed') return Promise.resolve();
        if (this.__state === 'errored') return Promise.reject(this.__stored);
        this.__queue = [];
        this.__queueSize = 0;
        this.__finishClose();
        try {
            return Promise.resolve(this.__source.cancel ? this.__source.cancel.call(this.__source, reason) : undefined).then(() => {});
        } catch (e) {
            return Promise.reject(e);
        }
    }
    cancel(reason) { return this.locked ? Promise.reject(lockedError()) : this.__cancel(reason); }
    getReader(options) {
        if (options && options.mode === 'byob') throw new TypeError('BYOB readers are not supported.');
        return new ReadableStreamDefaultReader(this);
    }
    pipeTo(dest, options = {}) {
        const reader = this.getReader();
        const writer = dest.getWriter();
        return new Promise((resolve, reject) => {
            const fail = (e) => {
                reader.releaseLock();
                if (!options.preventAbort) writer.abort(e).catch(() => {});
                writer.releaseLock();
                reject(e);
            };
            const step = () => reader.read().then(({ value, done }) => {
                if (!done) return writer.write(value).then(step);
                reader.releaseLock();
                const end = options.preventClose ? Promise.resolve() : writer.close();
                return end.then(() => { writer.releaseLock(); resolve(); });
            }).catch(fail);
            if (options.signal) options.signal.addEventListener('abort', () => { reader.cancel(options.signal.reason).catch(() => {}); fail(options.signal.reason); }, { once: true });
            step();
        });
    }
    pipeThrough(pair, options) {
        this.pipeTo(pair.writable, options).catch(() => {});
        return pair.readable;
    }
    tee() {
        const reader = this.getReader();
        let a, b;
        const one = new ReadableStream({ start(c) { a = c; } });
        const two = new ReadableStream({ start(c) { b = c; } });
        const each = (f) => { for (const c of [a, b]) try { f(c); } catch {} };
        const pump = () => reader.read().then(({ value, done }) => {
            if (done) return each((c) => c.close());
            each((c) => c.enqueue(value));
            pump();
        }, (e) => each((c) => c.error(e)));
        pump();
        return [one, two];
    }
    values(options = {}) {
        const reader = this.getReader();
        return {
            next: () => reader.read(),
            return: (value) => {
                if (options.preventCancel) reader.releaseLock();
                else reader.cancel(value).catch(() => {});
                return Promise.resolve({ value, done: true });
            },
            [Symbol.asyncIterator]() { return this; },
        };
    }
    [Symbol.asyncIterator](options) { return this.values(options); }
    static from(items) {
        const it = items[Symbol.asyncIterator] ? items[Symbol.asyncIterator]() : items[Symbol.iterator]();
        return new ReadableStream({
            pull: (c) => Promise.resolve(it.next()).then(({ value, done }) => done ? c.close() : c.enqueue(value)),
            cancel: (r) => it.return && it.return(r),
        }, { highWaterMark: 0 });
    }
}
class ReadableStreamDefaultReader {
    constructor(stream) {
        if (stream.locked) throw lockedError();
        hidden(this, '__stream', stream);
        stream.__reader = this;
        hidden(this, '__closed', null);
        this.__settle(stream.__state === 'readable' ? undefined : stream.__state === 'closed' ? null : stream.__stored);
    }
    // undefined: the stream is open; null: it closed; else its error.
    __settle(error) {
        if (!this.__closed || error === undefined) {
            let resolve, reject;
            this.__closed = new Promise((a, b) => { resolve = a; reject = b; });
            this.__closed.catch(() => {});
            hidden(this, '__resolve', resolve);
            hidden(this, '__reject', reject);
            if (error === undefined) return;
        }
        if (error === null) this.__resolve();
        else this.__reject(error);
    }
    get closed() { return this.__closed; }
    read() { return this.__stream ? this.__stream.__read() : Promise.reject(released()); }
    cancel(reason) { return this.__stream ? this.__stream.__cancel(reason) : Promise.reject(released()); }
    releaseLock() {
        const s = this.__stream;
        if (!s) return;
        for (const r of s.__reads) r.reject(released());
        s.__reads = [];
        s.__reader = null;
        this.__stream = null;
        if (s.__state === 'readable') this.__reject(released());
    }
}
class WritableStreamDefaultController {
    constructor(stream) { hidden(this, '__stream', stream); }
    get signal() { return this.__stream.__abort.signal; }
    error(e) { this.__stream.__error(e); }
}
class WritableStream {
    constructor(sink = {}, strategy = {}) {
        sink = sink ?? {};
        let resolve, reject;
        const closed = new Promise((a, b) => { resolve = a; reject = b; });
        closed.catch(() => {});
        for (const [k, v] of [['__state', 'writable'], ['__sink', sink], ['__writer', null], ['__stored', undefined],
            ['__abort', new AbortController()], ['__hwm', strategy.highWaterMark ?? 1], ['__pending', 0],
            ['__closed', closed], ['__resolveClosed', resolve], ['__rejectClosed', reject]])
            hidden(this, k, v);
        const controller = new WritableStreamDefaultController(this);
        hidden(this, '__controller', controller);
        hidden(this, '__chain', Promise.resolve(sink.start ? sink.start.call(sink, controller) : undefined));
        this.__chain.catch((e) => this.__error(e));
    }
    get locked() { return this.__writer !== null; }
    __error(e) {
        if (this.__state === 'errored' || this.__state === 'closed') return;
        this.__state = 'errored';
        this.__stored = e;
        this.__rejectClosed(e);
    }
    __write(chunk) {
        if (this.__state !== 'writable') return Promise.reject(this.__state === 'errored' ? this.__stored : new TypeError('The stream is closed.'));
        this.__pending++;
        const p = this.__chain.then(() => {
            if (this.__state === 'errored') throw this.__stored;
            return this.__sink.write ? this.__sink.write.call(this.__sink, chunk, this.__controller) : undefined;
        });
        this.__chain = p.then(() => { this.__pending--; }, (e) => { this.__pending--; this.__error(e); });
        return p.then(() => {});
    }
    __close() {
        if (this.__state !== 'writable') return Promise.reject(new TypeError('The stream is not writable.'));
        this.__state = 'closing';
        const p = this.__chain.then(() => this.__sink.close ? this.__sink.close.call(this.__sink) : undefined).then(() => {
            this.__state = 'closed';
            this.__resolveClosed();
        }, (e) => { this.__state = 'writable'; this.__error(e); throw e; });
        this.__chain = p.catch(() => {});
        return p;
    }
    __abortWith(reason) {
        if (this.__state === 'closed' || this.__state === 'errored') return Promise.resolve();
        this.__abort.abort(reason);
        this.__error(reason);
        return Promise.resolve(this.__sink.abort ? this.__sink.abort.call(this.__sink, reason) : undefined).then(() => {});
    }
    abort(reason) { return this.locked ? Promise.reject(lockedError()) : this.__abortWith(reason); }
    close() { return this.locked ? Promise.reject(lockedError()) : this.__close(); }
    getWriter() { return new WritableStreamDefaultWriter(this); }
}
class WritableStreamDefaultWriter {
    constructor(stream) {
        if (stream.locked) throw lockedError();
        hidden(this, '__stream', stream);
        stream.__writer = this;
    }
    get closed() { return this.__stream ? this.__stream.__closed : Promise.reject(released()); }
    get ready() { return this.__stream ? this.__stream.__chain.then(() => {}) : Promise.reject(released()); }
    get desiredSize() {
        const s = this.__stream;
        return !s || s.__state === 'errored' ? null : s.__state === 'closed' ? 0 : s.__hwm - s.__pending;
    }
    write(chunk) { return this.__stream ? this.__stream.__write(chunk) : Promise.reject(released()); }
    close() { return this.__stream ? this.__stream.__close() : Promise.reject(released()); }
    abort(reason) { return this.__stream ? this.__stream.__abortWith(reason) : Promise.reject(released()); }
    releaseLock() {
        if (!this.__stream) return;
        this.__stream.__writer = null;
        this.__stream = null;
    }
}
class TransformStreamDefaultController {
    constructor(out) { hidden(this, '__out', out); }
    get desiredSize() { return this.__out.desiredSize; }
    enqueue(chunk) { this.__out.enqueue(chunk); }
    error(e) { this.__out.error(e); }
    terminate() { try { this.__out.close(); } catch {} }
}
class TransformStream {
    constructor(transformer = {}, writableStrategy = {}, readableStrategy = {}) {
        transformer = transformer ?? {};
        let out;
        const readable = new ReadableStream({ start(c) { out = c; } }, readableStrategy);
        const controller = new TransformStreamDefaultController(out);
        const started = Promise.resolve(transformer.start ? transformer.start.call(transformer, controller) : undefined);
        const writable = new WritableStream({
            start: () => started,
            write: (chunk) => transformer.transform ? transformer.transform.call(transformer, chunk, controller) : controller.enqueue(chunk),
            close: () => Promise.resolve(transformer.flush ? transformer.flush.call(transformer, controller) : undefined)
                .then(() => controller.terminate()),
            abort: (reason) => { try { out.error(reason); } catch {} },
        }, writableStrategy);
        hidden(this, '__readable', readable);
        hidden(this, '__writable', writable);
    }
    get readable() { return this.__readable; }
    get writable() { return this.__writable; }
}
class TextEncoderStream extends TransformStream {
    constructor() {
        super({ transform(chunk, c) { const s = String(chunk); if (s) c.enqueue(encoder.encode(s)); } });
    }
    get encoding() { return 'utf-8'; }
}
class TextDecoderStream extends TransformStream {
    constructor(label = 'utf-8', options = {}) {
        const decoder = new TextDecoder(label, options);
        super({
            transform(chunk, c) { const s = decoder.decode(chunk, { stream: true }); if (s) c.enqueue(s); },
            flush(c) { const s = decoder.decode(); if (s) c.enqueue(s); },
        });
        hidden(this, '__decoder', decoder);
    }
    get encoding() { return this.__decoder.encoding; }
    get fatal() { return this.__decoder.fatal; }
    get ignoreBOM() { return this.__decoder.ignoreBOM; }
}
// CompressionStream and DecompressionStream: the whole data is packed or unpacked when the writable side closes.
const packStream = (name, format, unpack) => {
    if (!['deflate', 'deflate-raw', 'gzip'].includes(format)) throw new TypeError(`${name}: Unsupported compression format: '${format}'`);
    const chunks = [];
    return {
        transform(chunk) {
            if (!ArrayBuffer.isView(chunk) && !(chunk instanceof ArrayBuffer)) throw new TypeError(`${name}: The chunk is not a BufferSource.`);
            chunks.push(new Uint8Array(chunk.buffer || chunk, chunk.byteOffset || 0, chunk.byteLength).slice());
        },
        flush(c) {
            const all = new Uint8Array(chunks.reduce((n, chunk) => n + chunk.length, 0));
            let at = 0;
            for (const chunk of chunks) { all.set(chunk, at); at += chunk.length; }
            const out = global.__zip(format, all, unpack);
            if (!out) throw new TypeError(`${name}: The data is not valid.`);
            if (out.byteLength) c.enqueue(new Uint8Array(out));
        },
    };
};
class CompressionStream extends TransformStream {
    constructor(format) { super(packStream('CompressionStream', String(format), false)); }
}
class DecompressionStream extends TransformStream {
    constructor(format) { super(packStream('DecompressionStream', String(format), true)); }
}
class CountQueuingStrategy {
    constructor({ highWaterMark }) { this.highWaterMark = highWaterMark; }
    get size() { return () => 1; }
}
class ByteLengthQueuingStrategy {
    constructor({ highWaterMark }) { this.highWaterMark = highWaterMark; }
    get size() { return (chunk) => chunk.byteLength; }
}
for (const c of [ReadableStream, ReadableStreamDefaultReader, ReadableStreamDefaultController, WritableStream,
    WritableStreamDefaultWriter, WritableStreamDefaultController, TransformStream, TransformStreamDefaultController,
    TextEncoderStream, TextDecoderStream, CompressionStream, DecompressionStream, CountQueuingStrategy, ByteLengthQueuingStrategy])
    define(c.name, c);
// All the chunks of a stream as one array of bytes (strings in UTF-8).
const readAllBytes = (stream) => {
    const reader = stream.getReader();
    const parts = [];
    let length = 0;
    const step = () => reader.read().then(({ value, done }) => {
        if (done) {
            const out = new Uint8Array(length);
            let at = 0;
            for (const p of parts) { out.set(p, at); at += p.length; }
            return out;
        }
        const bytes = typeof value === 'string' ? encoder.encode(value) : bodyBytes(value);
        if (bytes) { parts.push(bytes); length += bytes.length; }
        return step();
    });
    return step();
};

class Body {
    __init(body, headers) {
        hidden(this, '__used', false);
        hidden(this, '__stream', null);
        if (body instanceof ReadableStream) {
            hidden(this, '__bytes', null);
            this.__stream = body;
        } else if (body instanceof FormData) {
            const m = multipart(body);
            hidden(this, '__bytes', m.bytes);
            if (!headers.has('content-type')) headers.set('content-type', m.type);
        } else {
            hidden(this, '__bytes', bodyBytes(body));
            const type = contentTypeFor(body);
            if (type && !headers.has('content-type')) headers.set('content-type', type);
        }
    }
    get bodyUsed() { return this.__used; }
    // A stream of the bytes, made when it is first asked for.
    get body() {
        if (!this.__stream && this.__bytes) {
            const bytes = this.__bytes;
            this.__stream = new ReadableStream({ start: (c) => { if (bytes.length) c.enqueue(bytes.slice()); c.close(); } });
        }
        return this.__stream;
    }
    __take() {
        if (this.__used || (this.__stream && this.__stream.locked)) return Promise.reject(new TypeError('Body has already been consumed.'));
        this.__used = true;
        if (this.__stream) return readAllBytes(this.__stream);
        return Promise.resolve(this.__bytes || new Uint8Array(0));
    }
    arrayBuffer() { return this.__take().then((b) => b.slice().buffer); }
    bytes() { return this.__take().then((b) => b.slice()); }
    text() { return this.__take().then((b) => global.__decode(b, '')); }
    json() { return this.text().then((t) => JSON.parse(t)); }
    blob() { return this.__take().then((b) => new Blob([b], { type: this.headers.get('content-type') || '' })); }
    formData() {
        return this.text().then((t) => {
            const f = new FormData();
            for (const [k, v] of new URLSearchParams(t)) f.append(k, v);
            return f;
        });
    }
}
// The URL that relative URLs of scripts go from: the document's base URL, or the worker's location.
const baseUrl = () => (typeof document === 'undefined' ? location.href : document.baseURI);
class Request extends Body {
    constructor(input, init = {}) {
        super();
        const from = input instanceof Request ? input : null;
        const url = from ? from.url : new URL(String(input), baseUrl()).href;
        hidden(this, '__url', url);
        hidden(this, '__method', String(init.method || (from ? from.method : 'GET')).toUpperCase());
        hidden(this, '__headers', new Headers(init.headers || (from ? from.headers : undefined)));
        hidden(this, '__credentials', init.credentials || (from ? from.credentials : 'same-origin'));
        hidden(this, '__signal', init.signal || (from ? from.signal : null));
        hidden(this, '__mode', init.mode || (from ? from.mode : 'cors'));
        hidden(this, '__cache', init.cache || (from ? from.cache : 'default'));
        hidden(this, '__redirect', init.redirect || (from ? from.redirect : 'follow'));
        hidden(this, '__destination', from ? from.destination : '');
        hidden(this, '__referrer', from ? from.referrer : 'about:client');
        this.__init(init.body !== undefined ? init.body : null, this.__headers);
        if (init.body === undefined && from) this.__bytes = from.__bytes;
    }
    get url() { return this.__url; }
    get method() { return this.__method; }
    get headers() { return this.__headers; }
    get credentials() { return this.__credentials; }
    get signal() { return this.__signal; }
    get mode() { return this.__mode; }
    get cache() { return this.__cache; }
    get redirect() { return this.__redirect; }
    get destination() { return this.__destination; }
    get referrer() { return this.__referrer; }
    clone() { return new Request(this); }
}
class Response extends Body {
    constructor(body = null, init = {}) {
        super();
        hidden(this, '__status', init.status ?? 200);
        hidden(this, '__statusText', init.statusText ?? '');
        hidden(this, '__headers', new Headers(init.headers));
        hidden(this, '__url', '');
        hidden(this, '__redirected', false);
        hidden(this, '__type', 'default');
        this.__init(body, this.__headers);
    }
    get status() { return this.__status; }
    get statusText() { return this.__statusText; }
    get ok() { return this.__status >= 200 && this.__status < 300; }
    get headers() { return this.__headers; }
    get url() { return this.__url; }
    get redirected() { return this.__redirected; }
    get type() { return this.__type; }
    clone() {
        const r = new Response(null, { status: this.status, statusText: this.statusText, headers: this.headers });
        r.__bytes = this.__bytes; r.__url = this.__url; r.__redirected = this.__redirected; r.__type = this.__type;
        if (this.__opaque) hidden(r, '__opaque', this.__opaque);
        if (!this.__bytes && this.__stream) [this.__stream, r.__stream] = this.__stream.tee();
        return r;
    }
    static json(data, init = {}) {
        const headers = new Headers(init.headers);
        if (!headers.has('content-type')) headers.set('content-type', 'application/json');
        return new Response(JSON.stringify(data), { ...init, headers });
    }
    static error() { const r = new Response(null, { status: 0 }); r.__type = 'error'; return r; }
    static redirect(url, status = 302) { return new Response(null, { status, headers: { location: String(url) } }); }
}
const sameOrigin = (url) => { try { return new URL(url).origin === location.origin; } catch { return false; } };
function fetch(input, init) {
    let request;
    try {
        request = new Request(input, init);
    } catch (e) {
        return Promise.reject(e);
    }
    return new Promise((resolve, reject) => {
        const signal = request.signal;
        if (signal && signal.aborted) { reject(signal.reason); return; }
        const headers = [];
        for (const [k, v] of request.headers) headers.push(k, v);
        const credentials = request.credentials === 'include' || (request.credentials === 'same-origin' && sameOrigin(request.url));
        let done = false, pieces = null;  // (pieces: the controller of a body that arrives piece by piece)
        // (The engine does the checks of CORS for the mode: see __load.)
        const id = global.__load(request.method, request.url, headers, request.__bytes, credentials,
            (status, statusText, list, bytes, url, redirected, error, streamed, opaque) => {
                if (done) return;
                done = true;
                if (error) { reject(new TypeError('Load failed: ' + error)); return; }
                const h = new Headers();
                for (let i = 0; i + 1 < list.length; i += 2) h.append(list[i], list[i + 1]);
                const r = new Response(null, { status, statusText, headers: h });
                r.__bytes = bytes; r.__url = url; r.__redirected = redirected;
                if (streamed) {
                    r.__bytes = null;
                    r.__stream = new ReadableStream({ start: (c) => { pieces = c; }, cancel: () => { pieces = null; global.__abort(id); } });
                }
                r.__type = status === 0 ? 'opaque' : sameOrigin(url) ? 'basic' : 'cors';
                // (WEBKIT_WITH_SERVICE_WORKERS: the response that script cannot read, for a cache or an answer.)
                if (opaque === 'redirect') r.__type = 'opaqueredirect'; else if (opaque) hidden(r, '__opaque', opaque);
                resolve(r);
            }, request.mode,
            (bytes, end, error) => {
                if (!pieces) return;
                if (!end) { pieces.enqueue(bytes); return; }
                if (error) pieces.error(new TypeError('Load failed: ' + error)); else pieces.close();
                pieces = null;
            });
        if (signal) {
            signal.addEventListener('abort', () => {
                if (pieces) {
                    global.__abort(id);
                    pieces.error(signal.reason);
                    pieces = null;
                }
                if (done) return;
                done = true;
                global.__abort(id);
                reject(signal.reason);
            }, { once: true });
        }
    });
}
define('Headers', Headers);
define('Request', Request);
define('Response', Response);
define('fetch', fetch);

// ----------------------------------------------------------------------------------------- XMLHttpRequest ---
lazy(['XMLHttpRequest', 'XMLHttpRequestEventTarget'], () => {
    class XMLHttpRequestEventTarget extends EventTarget {}
    class XMLHttpRequest extends XMLHttpRequestEventTarget {
        constructor() {
            super();
            hidden(this, '__state', 0);
            hidden(this, '__headers', []);
            hidden(this, '__response', null);
            hidden(this, '__responseHeaders', []);
            hidden(this, '__id', 0);
            hidden(this, '__send', false);
            hidden(this, '__responseType', '');
            hidden(this, '__withCredentials', false);
            this.timeout = 0;
            this.status = 0;
            this.statusText = '';
            this.responseURL = '';
            this.upload = new XMLHttpRequestEventTarget();
            for (const h of ['onreadystatechange', 'onload', 'onerror', 'onabort', 'ontimeout', 'onloadstart', 'onloadend', 'onprogress'])
                this[h] = null;
        }
        get readyState() { return this.__state; }
        get responseType() { return this.__responseType; }
        set responseType(v) {
            v = String(v);
            if (['', 'arraybuffer', 'blob', 'document', 'json', 'text'].includes(v)) this.__responseType = v;
        }
        get withCredentials() { return this.__withCredentials; }
        set withCredentials(v) { this.__withCredentials = !!v; }
        __fire(type, progress) {
            fireAt(this, progress ? new ProgressEvent(type, progress) : new Event(type));
        }
        __setState(s) { this.__state = s; this.__fire('readystatechange'); }
        open(method, url, async = true) {
            if (async === false) console.warn('Synchronous XMLHttpRequest is not supported; the request runs asynchronously.');
            if (this.__id) global.__abort(this.__id);
            this.__method = String(method).toUpperCase();
            this.__url = new URL(String(url), baseUrl()).href;
            this.__headers = [];
            this.__response = null;
            this.status = 0;
            this.__send = false;
            this.__setState(1);
        }
        setRequestHeader(name, value) {
            if (this.__state !== 1 || this.__send) throw new DOMException('The object is in an invalid state.', 'InvalidStateError');
            this.__headers.push(String(name), String(value));
        }
        overrideMimeType(type) { this.__mime = type; }
        send(body = null) {
            if (this.__state !== 1 || this.__send) throw new DOMException('The object is in an invalid state.', 'InvalidStateError');
            this.__send = true;
            let bytes = null;
            const headers = new Headers();
            for (let i = 0; i + 1 < this.__headers.length; i += 2) headers.append(this.__headers[i], this.__headers[i + 1]);
            if (body !== null && this.__method !== 'GET' && this.__method !== 'HEAD') {
                if (body instanceof FormData) {
                    const m = multipart(body);
                    bytes = m.bytes;
                    if (!headers.has('content-type')) headers.set('content-type', m.type);
                } else if (body instanceof Document) {
                    bytes = encoder.encode(body.documentElement ? body.documentElement.outerHTML : '');
                } else {
                    bytes = bodyBytes(body);
                    const type = contentTypeFor(body);
                    if (type && !headers.has('content-type')) headers.set('content-type', type);
                }
            }
            const list = [];
            for (const [k, v] of headers) list.push(k, v);
            this.__fire('loadstart', { loaded: 0, total: 0 });
            const credentials = this.withCredentials || sameOrigin(this.__url);
            let timer = 0;
            this.__id = global.__load(this.__method, this.__url, list, bytes, credentials,
                (status, statusText, headerList, data, url, redirected, error) => {
                    clearTimeout(timer);
                    this.__id = 0;
                    if (error) {
                        this.__state = 4;
                        this.__fire('readystatechange');
                        this.__fire('error', { loaded: 0, total: 0 });
                        this.__fire('loadend', { loaded: 0, total: 0 });
                        return;
                    }
                    this.status = status;
                    this.statusText = statusText;
                    this.responseURL = url;
                    this.__responseHeaders = headerList;
                    this.__response = data;
                    this.__setState(2);
                    this.__setState(3);
                    this.__setState(4);
                    const p = { lengthComputable: true, loaded: data.length, total: data.length };
                    this.__fire('progress', p);
                    this.__fire('load', p);
                    this.__fire('loadend', p);
                });
            if (this.timeout > 0) {
                timer = setTimeout(() => {
                    if (!this.__id) return;
                    global.__abort(this.__id);
                    this.__id = 0;
                    this.__state = 4;
                    this.__fire('readystatechange');
                    this.__fire('timeout', { loaded: 0, total: 0 });
                    this.__fire('loadend', { loaded: 0, total: 0 });
                }, this.timeout);
            }
        }
        abort() {
            if (this.__id) {
                global.__abort(this.__id);
                this.__id = 0;
                this.__state = 4;
                this.__fire('readystatechange');
                this.__fire('abort', { loaded: 0, total: 0 });
                this.__fire('loadend', { loaded: 0, total: 0 });
            }
            this.__state = 0;
        }
        getResponseHeader(name) {
            name = String(name).toLowerCase();
            const values = [];
            for (let i = 0; i + 1 < this.__responseHeaders.length; i += 2)
                if (this.__responseHeaders[i] === name) values.push(this.__responseHeaders[i + 1]);
            return values.length ? values.join(', ') : null;
        }
        getAllResponseHeaders() {
            let out = '';
            for (let i = 0; i + 1 < this.__responseHeaders.length; i += 2)
                out += this.__responseHeaders[i] + ': ' + this.__responseHeaders[i + 1] + '\r\n';
            return out;
        }
        get responseText() {
            if (this.responseType !== '' && this.responseType !== 'text')
                throw new DOMException('responseText is only for the text response type.', 'InvalidStateError');
            return this.__response ? global.__decode(this.__response, '') : '';
        }
        get responseXML() {
            if (!this.__response) return null;
            return new DOMParser().parseFromString(this.responseText, 'text/html');
        }
        get response() {
            if (this.__state !== 4 || !this.__response) return this.responseType === '' || this.responseType === 'text' ? '' : null;
            switch (this.responseType) {
            case 'arraybuffer': return this.__response.slice().buffer;
            case 'blob': return new Blob([this.__response], { type: this.getResponseHeader('content-type') || '' });
            case 'json': try { return JSON.parse(global.__decode(this.__response, '')); } catch { return null; }
            case 'document': return this.responseXML;
            default: return global.__decode(this.__response, '');
            }
        }
    }
    for (const [name, value] of [['UNSENT', 0], ['OPENED', 1], ['HEADERS_RECEIVED', 2], ['LOADING', 3], ['DONE', 4]]) {
        XMLHttpRequest[name] = value;
        XMLHttpRequest.prototype[name] = value;
    }
    define('XMLHttpRequest', XMLHttpRequest);
    define('XMLHttpRequestEventTarget', XMLHttpRequestEventTarget);
});

// -------------------------------------------------------------------------------------------- DOMParser ---
class DOMParser {
    parseFromString(text, type) {
        const doc = document.implementation.createHTMLDocument('');
        if (type === 'image/svg+xml') {
            // The HTML parser reads <svg> as SVG content: its first element becomes the document element.
            doc.body.innerHTML = String(text);
            const root = doc.body.firstElementChild;
            if (root)
                doc.replaceChild(root, doc.documentElement);
            return doc;
        }
        doc.documentElement.innerHTML = String(text).replace(/^\s*<!DOCTYPE[^>]*>/i, '');
        return doc;
    }
}
define('DOMParser', DOMParser);
class XMLSerializer {
    serializeToString(node) { return node.nodeType === 9 ? node.documentElement.outerHTML : node.outerHTML ?? node.textContent; }
}
define('XMLSerializer', XMLSerializer);

// --------------------------------------------------------------------------------------- Range, Selection ---
class Range {
    constructor() {
        this.startContainer = document; this.startOffset = 0;
        this.endContainer = document; this.endOffset = 0;
    }
    get collapsed() { return this.startContainer === this.endContainer && this.startOffset === this.endOffset; }
    get commonAncestorContainer() {
        let n = this.startContainer;
        while (n && !n.contains(this.endContainer)) n = n.parentNode;
        return n;
    }
    setStart(node, offset) { this.startContainer = node; this.startOffset = offset; }
    setEnd(node, offset) { this.endContainer = node; this.endOffset = offset; }
    setStartBefore(node) { this.setStart(node.parentNode, [...node.parentNode.childNodes].indexOf(node)); }
    setStartAfter(node) { this.setStart(node.parentNode, [...node.parentNode.childNodes].indexOf(node) + 1); }
    setEndBefore(node) { this.setEnd(node.parentNode, [...node.parentNode.childNodes].indexOf(node)); }
    setEndAfter(node) { this.setEnd(node.parentNode, [...node.parentNode.childNodes].indexOf(node) + 1); }
    selectNode(node) { this.setStartBefore(node); this.setEndAfter(node); }
    selectNodeContents(node) {
        this.setStart(node, 0);
        this.setEnd(node, node.nodeType === 3 ? node.data.length : node.childNodes.length);
    }
    collapse(toStart) {
        if (toStart) this.setEnd(this.startContainer, this.startOffset);
        else this.setStart(this.endContainer, this.endOffset);
    }
    cloneRange() { const r = new Range(); r.setStart(this.startContainer, this.startOffset); r.setEnd(this.endContainer, this.endOffset); return r; }
    detach() {}
    createContextualFragment(html) {
        const t = document.createElement('template');
        t.innerHTML = html;
        return t.content;
    }
    getBoundingClientRect() {
        // The box around the rectangles that have an area; around all of them when none has.
        let rects = this.getClientRects();
        const solid = rects.filter(r => r.width > 0 && r.height > 0);
        if (solid.length) rects = solid;
        if (!rects.length) return new DOMRect();
        const left = Math.min(...rects.map(r => r.left)), top = Math.min(...rects.map(r => r.top));
        return new DOMRect(left, top, Math.max(...rects.map(r => r.right)) - left, Math.max(...rects.map(r => r.bottom)) - top);
    }
    getClientRects() {
        // The text in the range, and the elements that are whole in it and whose parent is not.
        const out = [];
        const sc = this.startContainer, ec = this.endContainer;
        const first = sc.nodeType === 1 || sc.nodeType === 9 || sc.nodeType === 11 ? sc.childNodes[this.startOffset] : sc;
        const next = (n, skipChildren) => {
            if (!skipChildren && n.firstChild) return n.firstChild;
            for (; n; n = n.parentNode) if (n.nextSibling) return n.nextSibling;
            return null;
        };
        // (The first node after the range.)
        const stop = ec.nodeType === 3 ? null : ec.childNodes[this.endOffset] || next(ec, true);
        let n = first || next(sc, true);
        const whole = new Set();
        while (n && n !== stop) {
            if (n.nodeType === 3) {
                const from = n === sc ? this.startOffset : 0, to = n === ec ? this.endOffset : n.data.length;
                out.push(...n.__rects(from, to));
            } else if (n.nodeType === 1 && !n.contains(ec)) {
                if (!whole.has(n.parentNode)) out.push(...n.getClientRects());
                whole.add(n);
            }
            if (n === ec && n.nodeType === 3) break;
            n = next(n, false);
        }
        return out;
    }
    toString() {
        if (this.startContainer === this.endContainer && this.startContainer.nodeType === 3)
            return this.startContainer.data.slice(this.startOffset, this.endOffset);
        return this.commonAncestorContainer ? this.commonAncestorContainer.textContent : '';
    }
    deleteContents() {
        if (this.startContainer === this.endContainer && this.startContainer.nodeType === 3)
            this.startContainer.deleteData(this.startOffset, this.endOffset - this.startOffset);
    }
    insertNode(node) {
        const c = this.startContainer;
        if (c.nodeType === 3) {
            const rest = c.splitText(this.startOffset);
            c.parentNode.insertBefore(node, rest);
        } else {
            c.insertBefore(node, c.childNodes[this.startOffset] || null);
        }
    }
    compareBoundaryPoints() { return 0; }
}
for (const [name, value] of [['START_TO_START', 0], ['START_TO_END', 1], ['END_TO_END', 2], ['END_TO_START', 3]]) Range[name] = value;
define('Range', Range);
define('StaticRange', Range);
Document.prototype.createRange = function () { return new Range(); };
class Selection {
    constructor() { hidden(this, '__ranges', []); }
    get rangeCount() { return this.__ranges.length; }
    get isCollapsed() { return !this.__ranges.length || this.__ranges[0].collapsed; }
    get anchorNode() { return this.__ranges[0]?.startContainer ?? null; }
    get anchorOffset() { return this.__ranges[0]?.startOffset ?? 0; }
    get focusNode() { return this.__ranges[0]?.endContainer ?? null; }
    get focusOffset() { return this.__ranges[0]?.endOffset ?? 0; }
    get type() { return !this.__ranges.length ? 'None' : this.isCollapsed ? 'Caret' : 'Range'; }
    getRangeAt(i) {
        if (!this.__ranges[i]) throw new DOMException('The index is not in the allowed range.', 'IndexSizeError');
        return this.__ranges[i];
    }
    addRange(r) { this.__ranges = [r]; }
    removeRange() { this.__ranges = []; }
    removeAllRanges() { this.__ranges = []; }
    empty() { this.__ranges = []; }
    collapse(node, offset = 0) { const r = new Range(); r.setStart(node, offset); r.setEnd(node, offset); this.__ranges = [r]; }
    selectAllChildren(node) { const r = new Range(); r.selectNodeContents(node); this.__ranges = [r]; }
    extend(node, offset = 0) { if (this.__ranges[0]) this.__ranges[0].setEnd(node, offset); }
    containsNode() { return false; }
    toString() { return this.__ranges.map(String).join(''); }
}
const selection = new Selection();
define('Selection', Selection);
define('getSelection', () => selection);

// ---------------------------------------------------------------------------------- TreeWalker, NodeIterator ---
lazy(['NodeFilter', 'TreeWalker', 'NodeIterator'], () => {
    const NodeFilter = {
        FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1, SHOW_ATTRIBUTE: 0x2,
        SHOW_TEXT: 0x4, SHOW_CDATA_SECTION: 0x8, SHOW_PROCESSING_INSTRUCTION: 0x40, SHOW_COMMENT: 0x80,
        SHOW_DOCUMENT: 0x100, SHOW_DOCUMENT_TYPE: 0x200, SHOW_DOCUMENT_FRAGMENT: 0x400,
    };
    define('NodeFilter', NodeFilter);
    function acceptNode(walker, node) {
        if (!(walker.whatToShow & (1 << (node.nodeType - 1)))) return NodeFilter.FILTER_SKIP;
        const f = walker.filter;
        if (!f) return NodeFilter.FILTER_ACCEPT;
        return typeof f === 'function' ? f(node) : f.acceptNode(node);
    }
    class TreeWalker {
        constructor(root, whatToShow = NodeFilter.SHOW_ALL, filter = null) {
            this.root = root; this.whatToShow = whatToShow >>> 0; this.filter = filter; this.currentNode = root;
        }
        __next(node, skipChildren) {
            if (!skipChildren && node.firstChild) return node.firstChild;
            while (node && node !== this.root) {
                if (node.nextSibling) return node.nextSibling;
                node = node.parentNode;
            }
            return null;
        }
        nextNode() {
            let node = this.currentNode, skip = false;
            for (;;) {
                node = this.__next(node, skip);
                if (!node) return null;
                const r = acceptNode(this, node);
                skip = r === NodeFilter.FILTER_REJECT;
                if (r === NodeFilter.FILTER_ACCEPT) return (this.currentNode = node);
            }
        }
        previousNode() {
            let node = this.currentNode;
            while (node && node !== this.root) {
                let prev = node.previousSibling;
                if (prev) {
                    while (prev.lastChild && acceptNode(this, prev) !== NodeFilter.FILTER_REJECT) prev = prev.lastChild;
                    node = prev;
                } else {
                    node = node.parentNode;
                }
                if (node && acceptNode(this, node) === NodeFilter.FILTER_ACCEPT) return (this.currentNode = node);
            }
            return null;
        }
        parentNode() {
            let node = this.currentNode;
            while (node && node !== this.root) {
                node = node.parentNode;
                if (node && acceptNode(this, node) === NodeFilter.FILTER_ACCEPT) return (this.currentNode = node);
            }
            return null;
        }
        firstChild() {
            for (let c = this.currentNode.firstChild; c; c = c.nextSibling)
                if (acceptNode(this, c) === NodeFilter.FILTER_ACCEPT) return (this.currentNode = c);
            return null;
        }
        lastChild() {
            for (let c = this.currentNode.lastChild; c; c = c.previousSibling)
                if (acceptNode(this, c) === NodeFilter.FILTER_ACCEPT) return (this.currentNode = c);
            return null;
        }
        nextSibling() {
            for (let c = this.currentNode.nextSibling; c; c = c.nextSibling)
                if (acceptNode(this, c) === NodeFilter.FILTER_ACCEPT) return (this.currentNode = c);
            return null;
        }
        previousSibling() {
            for (let c = this.currentNode.previousSibling; c; c = c.previousSibling)
                if (acceptNode(this, c) === NodeFilter.FILTER_ACCEPT) return (this.currentNode = c);
            return null;
        }
    }
    class NodeIterator extends TreeWalker {
        constructor(root, whatToShow, filter) { super(root, whatToShow, filter); hidden(this, '__first', true); }
        nextNode() {
            if (this.__first) {
                this.__first = false;
                if (acceptNode(this, this.root) === NodeFilter.FILTER_ACCEPT) return this.root;
            }
            return super.nextNode();
        }
        get referenceNode() { return this.currentNode; }
        detach() {}
    }
    define('TreeWalker', TreeWalker);
    define('NodeIterator', NodeIterator);
});
Document.prototype.createTreeWalker = function (root, what, filter) { return new TreeWalker(root, what, filter); };
Document.prototype.createNodeIterator = function (root, what, filter) { return new NodeIterator(root, what, filter); };

// --------------------------------------------------------------------- Intersection and resize observers ---
const intersectionObservers = new Set();
const resizeObservers = new Set();
class IntersectionObserverEntry {
    constructor(init) { Object.assign(this, init); }
}
class IntersectionObserver {
    constructor(callback, options = {}) {
        if (typeof callback !== 'function') throw new TypeError('IntersectionObserver: the callback is not a function');
        hidden(this, '__callback', callback);
        hidden(this, '__targets', new Map());
        this.root = options.root || null;
        this.rootMargin = options.rootMargin || '0px';
        const t = options.threshold ?? 0;
        this.thresholds = Array.isArray(t) ? t.slice().sort() : [t];
    }
    observe(target) {
        if (!this.__targets.has(target)) this.__targets.set(target, null);
        intersectionObservers.add(this);
        scheduleObservers();
    }
    unobserve(target) { this.__targets.delete(target); }
    disconnect() { this.__targets.clear(); intersectionObservers.delete(this); }
    takeRecords() { return []; }
    __check() {
        const margin = parseFloat(this.rootMargin) || 0;
        // (A document as the root: the viewport.)
        const root = this.root && this.root.nodeType !== 9 ? this.root.getBoundingClientRect()
            : { left: 0, top: 0, right: innerWidth, bottom: innerHeight, width: innerWidth, height: innerHeight };
        const rl = root.left - margin, rt = root.top - margin, rr = root.right + margin, rb = root.bottom + margin;
        const entries = [];
        for (const [target, last] of this.__targets) {
            const r = target.getBoundingClientRect();
            const connected = target.isConnected;
            const l = Math.max(r.left, rl), t = Math.max(r.top, rt), ri = Math.min(r.right, rr), b = Math.min(r.bottom, rb);
            const area = r.width * r.height;
            const visible = connected && ri >= l && b >= t && (area > 0 || (ri >= l && b >= t));
            const inter = visible ? Math.max(0, ri - l) * Math.max(0, b - t) : 0;
            const ratio = area > 0 ? inter / area : visible ? 1 : 0;
            let band = -1;
            for (const th of this.thresholds) if (visible && ratio >= th) band++;
            const state = visible + ':' + band;
            if (state === last) continue;
            this.__targets.set(target, state);
            entries.push(new IntersectionObserverEntry({
                target, time: performance.now(), isIntersecting: visible, intersectionRatio: ratio,
                boundingClientRect: r, intersectionRect: new DOMRect(l, t, Math.max(0, ri - l), Math.max(0, b - t)),
                rootBounds: new DOMRect(rl, rt, rr - rl, rb - rt), isVisible: visible,
            }));
        }
        if (entries.length) this.__callback.call(this, entries, this);
    }
}
class ResizeObserver {
    constructor(callback) {
        if (typeof callback !== 'function') throw new TypeError('ResizeObserver: the callback is not a function');
        hidden(this, '__callback', callback);
        hidden(this, '__targets', new Map());
    }
    observe(target) { this.__targets.set(target, null); resizeObservers.add(this); scheduleObservers(); }
    unobserve(target) { this.__targets.delete(target); }
    disconnect() { this.__targets.clear(); resizeObservers.delete(this); }
    __check() {
        const entries = [];
        for (const [target, last] of this.__targets) {
            const width = target.clientWidth, height = target.clientHeight;
            const key = width + 'x' + height;
            if (key === last) continue;
            this.__targets.set(target, key);
            const size = [{ inlineSize: width, blockSize: height }];
            entries.push({ target, contentRect: new DOMRect(0, 0, width, height), contentBoxSize: size, borderBoxSize: size, devicePixelContentBoxSize: size });
        }
        if (entries.length) this.__callback.call(this, entries, this);
    }
}
let observersScheduled = false;
function scheduleObservers() {
    if (observersScheduled) return;
    observersScheduled = true;
    requestAnimationFrame(() => { observersScheduled = false; runObservers(); });
}
function runObservers() {
    for (const o of [...resizeObservers]) o.__check();
    for (const o of [...intersectionObservers]) o.__check();
}
hidden(global, '__layoutDone', () => {
    if (intersectionObservers.size || resizeObservers.size) runObservers();
    if (mediaLists.size) checkMediaLists();
});
define('IntersectionObserver', IntersectionObserver);
define('IntersectionObserverEntry', IntersectionObserverEntry);
define('ResizeObserver', ResizeObserver);
define('PerformanceObserver', class PerformanceObserver {
    constructor() {}
    observe() {}
    disconnect() {}
    takeRecords() { return []; }
    static get supportedEntryTypes() { return []; }
});
define('ReportingObserver', class ReportingObserver { observe() {} disconnect() {} });

// --------------------------------------------------------------------------------- performance, viewport ---
const marks = [];
const entryKey = {};
class PerformanceEntry {
    #name;
    #entryType;
    #startTime;
    #duration;
    constructor(key, name, entryType, startTime, duration) {
        if (key !== entryKey) throw new TypeError('Illegal constructor');
        this.#name = String(name);
        this.#entryType = entryType;
        this.#startTime = startTime;
        this.#duration = duration;
    }
    get name() { return this.#name; }
    get entryType() { return this.#entryType; }
    get startTime() { return this.#startTime; }
    get duration() { return this.#duration; }
    toJSON() { return { name: this.name, entryType: this.entryType, startTime: this.startTime, duration: this.duration }; }
}
class PerformanceMark extends PerformanceEntry {
    #detail;
    constructor(name, options = {}) {
        const startTime = options?.startTime ?? performance.now();
        if (startTime < 0) throw new TypeError('The start time of a mark cannot be negative.');
        super(entryKey, name, 'mark', +startTime, 0);
        this.#detail = options?.detail === undefined ? null : structuredClone(options.detail);
    }
    get detail() { return this.#detail; }
    toJSON() { return { ...super.toJSON(), detail: this.detail }; }
}
class PerformanceMeasure extends PerformanceEntry {
    #detail;
    constructor(key, name, start, end, detail) {
        super(key, name, 'measure', start, end - start);
        this.#detail = detail === undefined ? null : structuredClone(detail);
    }
    get detail() { return this.#detail; }
    toJSON() { return { ...super.toJSON(), detail: this.detail }; }
}
// The entry of the navigation to this document: the network times are not known (0); the document's are.
const navTimes = { domInteractive: 0, domContentLoadedEventStart: 0, domContentLoadedEventEnd: 0, domComplete: 0, loadEventStart: 0, loadEventEnd: 0 };
document.addEventListener('readystatechange', () => {
    navTimes[document.readyState === 'interactive' ? 'domInteractive' : 'domComplete'] = performance.now();
});
document.addEventListener('DOMContentLoaded', () => { navTimes.domContentLoadedEventStart = navTimes.domContentLoadedEventEnd = performance.now(); });
addEventListener('load', () => { navTimes.loadEventStart = navTimes.loadEventEnd = performance.now(); });
class PerformanceResourceTiming extends PerformanceEntry {
    constructor(key, name, entryType) { super(key, name, entryType, 0, 0); }
}
const resourceFields = ['workerStart', 'redirectStart', 'redirectEnd', 'fetchStart', 'domainLookupStart', 'domainLookupEnd', 'connectStart',
    'connectEnd', 'secureConnectionStart', 'requestStart', 'responseStart', 'responseEnd', 'transferSize', 'encodedBodySize', 'decodedBodySize'];
for (const name of resourceFields)
    Object.defineProperty(PerformanceResourceTiming.prototype, name, { get() { return 0; }, enumerable: true, configurable: true });
Object.defineProperties(PerformanceResourceTiming.prototype, {
    initiatorType: { get() { return 'navigation'; }, enumerable: true, configurable: true },
    nextHopProtocol: { get() { return ''; }, enumerable: true, configurable: true },
    serverTiming: { get() { return []; }, enumerable: true, configurable: true },
});
class PerformanceNavigationTiming extends PerformanceResourceTiming {
    constructor(key) { super(key, location.href, 'navigation'); }
    get duration() { return navTimes.loadEventEnd; }
    get type() { return ['navigate', 'reload', 'back_forward'][performance.navigation.type] ?? 'navigate'; }
    get redirectCount() { return 0; }
    get unloadEventStart() { return 0; }
    get unloadEventEnd() { return 0; }
    toJSON() {
        const o = super.toJSON();
        for (const name of [...resourceFields, 'initiatorType', 'nextHopProtocol', 'type', 'redirectCount', ...Object.keys(navTimes)]) o[name] = this[name];
        return o;
    }
}
for (const name of Object.keys(navTimes))
    Object.defineProperty(PerformanceNavigationTiming.prototype, name, { get() { return navTimes[name]; }, enumerable: true, configurable: true });
let navigationEntry = null;
const navigationEntries = () => [navigationEntry ??= new PerformanceNavigationTiming(entryKey)];
define('PerformanceEntry', PerformanceEntry);
define('PerformanceMark', PerformanceMark);
define('PerformanceMeasure', PerformanceMeasure);
define('PerformanceResourceTiming', PerformanceResourceTiming);
define('PerformanceNavigationTiming', PerformanceNavigationTiming);
performance.mark = (name, options) => {
    const entry = new PerformanceMark(name, options);
    marks.push(entry);
    return entry;
};
// measure(name, [start mark or time | options], [end mark or time]): a mark that does not exist is a SyntaxError.
performance.measure = (name, startOrOptions, endMark) => {
    const time = m => {
        if (typeof m === 'number') return m;
        if (m === 'navigationStart') return 0;
        const mark = marks.findLast(x => x.entryType === 'mark' && x.name === String(m));
        if (!mark) throw new DOMException(`The mark '${m}' does not exist.`, 'SyntaxError');
        return mark.startTime;
    };
    const o = typeof startOrOptions === 'object' && startOrOptions !== null ? startOrOptions : null;
    let start, end;
    if (o) {
        const has = k => o[k] !== undefined;
        end = has('end') ? time(o.end) : has('start') && has('duration') ? time(o.start) + o.duration : performance.now();
        start = has('start') ? time(o.start) : has('duration') && has('end') ? end - o.duration : 0;
    } else {
        start = startOrOptions === undefined ? 0 : time(startOrOptions);
        end = endMark === undefined ? performance.now() : time(endMark);
    }
    const entry = new PerformanceMeasure(entryKey, name, start, end, o?.detail);
    marks.push(entry);
    return entry;
};
performance.getEntries = () => navigationEntries().concat(marks);
performance.getEntriesByType = (type) => performance.getEntries().filter((m) => m.entryType === type);
performance.getEntriesByName = (name, type) => performance.getEntries().filter((m) => m.name === name && (!type || m.entryType === type));
performance.clearMarks = (name) => { for (let i = marks.length - 1; i >= 0; --i) if (marks[i].entryType === 'mark' && (!name || marks[i].name === name)) marks.splice(i, 1); };
// No resource timing entries are kept.
performance.setResourceTimingBufferSize = () => {};
performance.clearResourceTimings = () => {};
performance.clearMeasures = (name) => { for (let i = marks.length - 1; i >= 0; --i) if (marks[i].entryType === 'measure' && (!name || marks[i].name === name)) marks.splice(i, 1); };
// The old Navigation Timing interfaces: scripts read the type of navigation and compare it with the constants. The
// times are milliseconds since 1970: the network ones are not known (the start of the navigation), a time of the
// document is 0 until it comes.
const timingFields = ['navigationStart', 'unloadEventStart', 'unloadEventEnd', 'redirectStart', 'redirectEnd', 'fetchStart',
    'domainLookupStart', 'domainLookupEnd', 'connectStart', 'connectEnd', 'secureConnectionStart', 'requestStart', 'responseStart',
    'responseEnd', 'domLoading', ...Object.keys(navTimes)];
class PerformanceTiming {
    toJSON() { return Object.fromEntries(timingFields.map((name) => [name, this[name]])); }
}
for (const name of timingFields) {
    const get = name in navTimes ? () => (navTimes[name] ? Math.round(performance.timeOrigin + navTimes[name]) : 0)
        : /^(unload|redirect|secure)/.test(name) ? () => 0 : () => Math.round(performance.timeOrigin);
    Object.defineProperty(PerformanceTiming.prototype, name, { get, enumerable: true, configurable: true });
}
class PerformanceNavigation { toJSON() { return { type: this.type, redirectCount: this.redirectCount }; } }
for (const [name, value] of [['TYPE_NAVIGATE', 0], ['TYPE_RELOAD', 1], ['TYPE_BACK_FORWARD', 2], ['TYPE_RESERVED', 255]]) {
    Object.defineProperty(PerformanceNavigation, name, { value, enumerable: true });
    Object.defineProperty(PerformanceNavigation.prototype, name, { value, enumerable: true });
}
define('PerformanceTiming', PerformanceTiming);
define('PerformanceNavigation', PerformanceNavigation);
performance.timing = Object.create(PerformanceTiming.prototype);
performance.navigation = Object.assign(Object.create(PerformanceNavigation.prototype), { type: 0, redirectCount: 0 });
performance.toJSON = () => ({ timeOrigin: performance.timeOrigin });
const viewport = new EventTarget();
for (const [name, get] of [['width', () => innerWidth], ['height', () => innerHeight], ['scale', () => 1],
    ['offsetLeft', () => 0], ['offsetTop', () => 0], ['pageLeft', () => scrollX], ['pageTop', () => scrollY]])
    Object.defineProperty(viewport, name, { get, enumerable: true });
define('visualViewport', viewport);

// ------------------------------------------------------------------------------------------- navigator ---
const clipboardWrite = global.__clipboardWrite;
delete global.__clipboardWrite;
navigator.clipboard = clipboardWrite ? {
    // (WEBKIT_WITH_CLIPBOARD: the text goes to the clipboard of the system. No page reads it: the user pastes.)
    writeText: async (text) => {
        if (!clipboardWrite(String(text))) throw new DOMException('Write permission denied: no click or key of the user came before.', 'NotAllowedError');
    },
    write: async (items) => {
        const item = [...items].find((i) => i.types.includes('text/plain'));
        if (!item) throw new DOMException('Only text/plain can be written to the clipboard.', 'NotAllowedError');
        const text = await (await item.getType('text/plain')).text();
        return navigator.clipboard.writeText(text);
    },
    readText: async () => { throw new DOMException('Read permission denied.', 'NotAllowedError'); },
    read: async () => { throw new DOMException('Read permission denied.', 'NotAllowedError'); },
} : {
    writeText: (text) => { hidden(navigator.clipboard, '__text', String(text)); return Promise.resolve(); },
    readText: () => Promise.resolve(navigator.clipboard.__text || ''),
    write: () => Promise.resolve(),
    read: () => Promise.resolve([]),
};
if (clipboardWrite)
    define('ClipboardItem', class ClipboardItem {
        constructor(items) { hidden(this, '__items', { ...items }); }
        get types() { return Object.freeze(Object.keys(this.__items)); }
        static supports(type) { return type === 'text/plain'; }
        async getType(type) {
            if (!(type in this.__items)) throw new DOMException(`The type '${type}' was not found.`, 'NotFoundError');
            const data = await this.__items[type];
            return data instanceof Blob ? data : new Blob([String(data)], { type });
        }
    });
navigator.permissions = { query: (d) => Promise.resolve({ name: d?.name, state: 'prompt', onchange: null }) };
navigator.storage = { estimate: () => Promise.resolve({ quota: 10 << 20, usage: 0 }), persist: () => Promise.resolve(false), persisted: () => Promise.resolve(false) };
navigator.userActivation = { hasBeenActive: true, isActive: false };
navigator.share = () => Promise.reject(new DOMException('Sharing is not supported.', 'NotAllowedError'));
navigator.canShare = () => false;
navigator.getGamepads = () => [];
navigator.registerProtocolHandler = () => {};
// Service workers do not run without WEBKIT_WITH_SERVICE_WORKERS (service_worker.js replaces this): no page has a controller or a registration, and register() is refused. Pages take the
// container as given in a secure context.
class ServiceWorkerContainer extends EventTarget {
    constructor(key) {
        if (key !== entryKey) throw new TypeError('Illegal constructor');
        super();
        this.oncontrollerchange = this.onmessage = this.onmessageerror = null;
        hidden(this, '__ready', new Promise(() => {}));
    }
    get controller() { return null; }
    get ready() { return this.__ready; }
    register() { return Promise.reject(new DOMException('Service workers are not available.', 'SecurityError')); }
    getRegistration() { return Promise.resolve(undefined); }
    getRegistrations() { return Promise.resolve([]); }
    startMessages() {}
}
define('ServiceWorkerContainer', ServiceWorkerContainer);
if (isSecureContext) navigator.serviceWorker = new ServiceWorkerContainer(entryKey);

// ------------------------------------------------------------------------------------------ checkVisibility ---
// False when the element has no box (display: none on it or above it in the flat tree, display: contents); with the
// options, also when it or an element above it has opacity 0, or when it is not visible.
hidden(Element.prototype, 'checkVisibility', function checkVisibility(options) {
    if (!this.isConnected) return false;
    const opacity = !!(options?.checkOpacity || options?.opacityProperty);
    const style = getComputedStyle(this);
    if (style.display === 'contents') return false;
    for (let e = this; e; e = e.assignedSlot ?? e.parentElement ?? e.getRootNode().host) {
        const s = e === this ? style : getComputedStyle(e);
        if (s.display === 'none' || (opacity && s.opacity === '0')) return false;
    }
    return !(options?.checkVisibilityCSS || options?.visibilityProperty) || style.visibility === 'visible';
});

// ----------------------------------------------------------------------------------------------- popovers ---
// The Popover API: showPopover, hidePopover, togglePopover, the toggle events, buttons with popovertarget, and light
// dismiss of auto popovers (a click outside them, Escape).
{
    const state = global.__popoverOpen;
    delete global.__popoverOpen;
    const autoStack = [];  // the open auto popovers, the last on top
    const pending = new Map();  // element -> the toggle event to fire
    class ToggleEvent extends Event {
        #oldState;
        #newState;
        constructor(type, init = {}) {
            super(type, init);
            this.#oldState = String(init.oldState ?? '');
            this.#newState = String(init.newState ?? '');
        }
        get oldState() { return this.#oldState; }
        get newState() { return this.#newState; }
    }
    define('ToggleEvent', ToggleEvent);
    // The popover attribute: missing → null; '' or auto → auto; anything else but hint → manual.
    const kind = el => {
        const v = el.getAttribute('popover');
        if (v === null) return null;
        const l = v.toLowerCase();
        return l === '' || l === 'auto' ? 'auto' : l === 'hint' ? 'hint' : 'manual';
    };
    const queueToggle = (el, oldState, newState) => {
        const was = pending.get(el);
        if (was) { was.newState = newState; return; }
        const entry = { oldState, newState };
        pending.set(el, entry);
        setTimeout(() => {
            pending.delete(el);
            el.dispatchEvent(new ToggleEvent('toggle', entry));
        }, 0);
    };
    const check = (el, open) => {
        if (kind(el) === null) throw new DOMException('The element is not a popover.', 'NotSupportedError');
        if (!el.isConnected) throw new DOMException('The popover is not in a document.', 'InvalidStateError');
        return state(el) !== open;
    };
    const hide = (el, events = true) => {
        if (!state(el)) return;
        // Auto popovers above it close first.
        const at = autoStack.indexOf(el);
        if (at >= 0) {
            while (autoStack.length > at + 1) hide(autoStack[autoStack.length - 1], events);
            autoStack.splice(at, 1);
        }
        if (events) el.dispatchEvent(new ToggleEvent('beforetoggle', { oldState: 'open', newState: 'closed' }));
        if (!state(el)) return;
        state(el, false);
        if (events) queueToggle(el, 'open', 'closed');
    };
    const show = (el, invoker) => {
        if (!el.dispatchEvent(new ToggleEvent('beforetoggle', { cancelable: true, oldState: 'closed', newState: 'open' })))
            return;
        if (state(el) || !el.isConnected || kind(el) === null) return;
        if (kind(el) === 'auto') {
            // Auto popovers that hold neither this one nor its invoker close.
            for (let i = autoStack.length - 1; i >= 0; --i) {
                const p = autoStack[i];
                if (!p.contains(el) && !(invoker && p.contains(invoker))) hide(p);
            }
            autoStack.push(el);
        }
        state(el, true);
        queueToggle(el, 'closed', 'open');
    };
    const proto = HTMLElement.prototype;
    Object.defineProperties(proto, {
        popover: {
            get() { return kind(this); },
            set(v) { if (v === null) this.removeAttribute('popover'); else this.setAttribute('popover', v); },
            configurable: true,
            enumerable: true,
        },
        showPopover: {
            value: function showPopover(options) {
                if (check(this, true)) show(this, options?.source);
            },
            writable: true,
            configurable: true,
        },
        hidePopover: {
            value: function hidePopover() {
                if (check(this, false)) hide(this);
            },
            writable: true,
            configurable: true,
        },
        togglePopover: {
            value: function togglePopover(force) {
                const open = typeof force === 'object' && force !== null ? force.force : force;
                const want = open === undefined ? !state(this) : !!open;
                if (check(this, want)) want ? show(this, force?.source) : hide(this);
                return state(this);
            },
            writable: true,
            configurable: true,
        },
    });
    // Buttons that open, close or toggle a popover.
    for (const C of [HTMLButtonElement, HTMLInputElement]) {
        Object.defineProperties(C.prototype, {
            popoverTargetElement: {
                get() {
                    const id = this.getAttribute('popovertarget');
                    return id ? this.getRootNode().getElementById?.(id) ?? document.getElementById(id) : null;
                },
                set(el) {
                    if (el === null) this.removeAttribute('popovertarget');
                    else {
                        if (!el.id) throw new TypeError('The popover target has no id.');
                        this.setAttribute('popovertarget', el.id);
                    }
                },
                configurable: true,
                enumerable: true,
            },
            popoverTargetAction: {
                get() {
                    const v = (this.getAttribute('popovertargetaction') ?? '').toLowerCase();
                    return v === 'show' || v === 'hide' ? v : 'toggle';
                },
                set(v) { this.setAttribute('popovertargetaction', v); },
                configurable: true,
                enumerable: true,
            },
        });
    }
    addEventListener('click', e => {
        if (e.defaultPrevented) return;
        const button = e.target?.closest?.('button[popovertarget], input[popovertarget]');
        if (button && !button.disabled && !(button.form && (button.type === 'submit' || button.type === 'image' || button.type === 'reset'))) {
            const el = button.popoverTargetElement;
            if (el && kind(el) !== null && el.isConnected) {
                const action = button.popoverTargetAction;
                if (state(el) && action !== 'show') hide(el);
                else if (!state(el) && action !== 'hide') show(el, button);
                return;
            }
        }
        // A click outside the open auto popovers closes them (not the ones that hold the target).
        for (let i = autoStack.length - 1; i >= 0; --i) {
            const p = autoStack[i];
            if (p && !p.contains(e.target)) hide(p);
            else break;
        }
    });
    addEventListener('keydown', e => {
        if (e.key === 'Escape' && autoStack.length) hide(autoStack[autoStack.length - 1]);
    });
}

// ------------------------------------------------------------------------------------------- media tracks ---
// Media do not play: each media element has empty lists of tracks (one of each kind, for its listeners).
{
    const key = {};
    for (const [prop, name] of [['textTracks', 'TextTrackList'], ['audioTracks', 'AudioTrackList'], ['videoTracks', 'VideoTrackList']]) {
        const lists = new WeakMap();
        const List = { [name]: class extends EventTarget {
            constructor(k) {
                if (k !== key) throw new TypeError('Illegal constructor');
                super();
                this.onchange = this.onaddtrack = this.onremovetrack = null;
            }
            get length() { return 0; }
            getTrackById() { return null; }
            *[Symbol.iterator]() {}
            get [Symbol.toStringTag]() { return name; }
        } }[name];
        define(name, List);
        Object.defineProperty(HTMLMediaElement.prototype, prop, {
            get() {
                let l = lists.get(this);
                if (!l) lists.set(this, (l = new List(key)));
                return l;
            },
            configurable: true,
            enumerable: true,
        });
    }
    // requestVideoFrameCallback: at the next frame of the page after the video went on.
    let frames = 0, shown = 0;
    const waiting = new Map();
    hidden(HTMLVideoElement.prototype, 'requestVideoFrameCallback', function requestVideoFrameCallback(callback) {
        const id = ++frames, tick = (now) => {
            if (this.readyState < 2 || this.currentTime === this.__shownTime) return void waiting.set(id, requestAnimationFrame(tick));
            waiting.delete(id);
            hidden(this, '__shownTime', this.currentTime);
            callback.call(this, now, { presentationTime: now, expectedDisplayTime: now, width: this.videoWidth, height: this.videoHeight,
                mediaTime: this.currentTime, presentedFrames: ++shown });
        };
        waiting.set(id, requestAnimationFrame(tick));
        return id;
    });
    hidden(HTMLVideoElement.prototype, 'cancelVideoFrameCallback', function cancelVideoFrameCallback(id) {
        cancelAnimationFrame(waiting.get(id));
        waiting.delete(id);
    });
    // One range from 0: to the end of what is loaded (buffered), to the duration (seekable). played is empty.
    class TimeRanges {
        #end;
        constructor(k, end) { if (k !== key) throw new TypeError('Illegal constructor'); this.#end = end > 0 ? end : 0; }
        get length() { return this.#end > 0 ? 1 : 0; }
        start(i) { if (i !== 0 || !this.#end) throw new DOMException('The index ' + i + ' is not in the ranges.', 'IndexSizeError'); return 0; }
        end(i) { if (i !== 0 || !this.#end) throw new DOMException('The index ' + i + ' is not in the ranges.', 'IndexSizeError'); return this.#end; }
        get [Symbol.toStringTag]() { return 'TimeRanges'; }
    }
    define('TimeRanges', TimeRanges);
    const rangeEnd = { buffered: (m) => m.__buffered, played: () => 0, seekable: (m) => (m.readyState ? m.duration : 0) };
    for (const prop of ['buffered', 'played', 'seekable'])
        Object.defineProperty(HTMLMediaElement.prototype, prop, { get() { return new TimeRanges(key, rangeEnd[prop](this)); }, configurable: true, enumerable: true });
    // play(): the promise is done when the play starts; it fails when the file cannot play or a pause comes first.
    Object.defineProperty(HTMLMediaElement.prototype, 'play', {
        value: function play() {
            if (!this.__play()) return Promise.reject(new DOMException('The element has no supported sources.', 'NotSupportedError'));
            if (this.readyState >= 3) return Promise.resolve();
            return new Promise((resolve, reject) => {
                const types = ['playing', 'error', 'pause'];
                const done = (event) => {
                    for (const type of types) this.removeEventListener(type, done);
                    if (event.type === 'playing') resolve();
                    else if (event.type === 'error') reject(new DOMException('The element has no supported sources.', 'NotSupportedError'));
                    else reject(new DOMException('The play() request was interrupted by a call to pause().', 'AbortError'));
                };
                for (const type of types) this.addEventListener(type, done);
            });
        },
        writable: true, configurable: true, enumerable: true,
    });
    for (const [name, value] of Object.entries({ HAVE_NOTHING: 0, HAVE_METADATA: 1, HAVE_CURRENT_DATA: 2, HAVE_FUTURE_DATA: 3, HAVE_ENOUGH_DATA: 4,
                                                 NETWORK_EMPTY: 0, NETWORK_IDLE: 1, NETWORK_LOADING: 2, NETWORK_NO_SOURCE: 3 })) {
        Object.defineProperty(HTMLMediaElement, name, { value, enumerable: true });
        Object.defineProperty(HTMLMediaElement.prototype, name, { value, enumerable: true });
    }
}

// ------------------------------------------------------------------------------------------- web authentication ---
// No authenticator: PublicKeyCredential says so, and scripts that test for it take their other way.
class PublicKeyCredential {
    constructor() { throw new TypeError('Illegal constructor'); }
    static isUserVerifyingPlatformAuthenticatorAvailable() { return Promise.resolve(false); }
    static isConditionalMediationAvailable() { return Promise.resolve(false); }
    static getClientCapabilities() { return Promise.resolve({}); }
    get [Symbol.toStringTag]() { return 'PublicKeyCredential'; }
}
define('PublicKeyCredential', PublicKeyCredential);

// ------------------------------------------------------------------------------------------- cookieStore ---
// The Cookie Store API on document.cookie: the names and values of the cookies that the page can read.
lazy(['CookieChangeEvent', 'CookieStore', 'cookieStore'], () => {
    const key = {};
    const options = (name, value) => (typeof name === 'object' && name !== null ? name : { name, value });
    const write = o => {
        let text = String(o.name) + '=' + String(o.value) + '; path=' + (o.path == null ? '/' : String(o.path));
        if (o.domain != null) text += '; domain=' + o.domain;
        if (o.expires != null) text += '; expires=' + new Date(o.expires).toUTCString();
        if (o.sameSite) text += '; samesite=' + o.sameSite;
        document.cookie = text;
    };
    class CookieChangeEvent extends Event {
        #changed;
        #deleted;
        constructor(type, init = {}) {
            super(type, init);
            this.#changed = Object.freeze([...(init.changed || [])]);
            this.#deleted = Object.freeze([...(init.deleted || [])]);
        }
        get changed() { return this.#changed; }
        get deleted() { return this.#deleted; }
    }
    class CookieStore extends EventTarget {
        constructor(k) {
            if (k !== key) throw new TypeError('Illegal constructor');
            super();
        }
        async get(name) {
            const list = await this.getAll(name);
            return list.length ? list[0] : null;
        }
        async getAll(name) {
            const wanted = name === undefined ? undefined : String(options(name).name);
            const out = [];
            for (const part of document.cookie.split(';')) {
                const s = part.trim();
                if (!s) continue;
                const eq = s.indexOf('=');
                const item = eq < 0 ? { name: '', value: s } : { name: s.slice(0, eq), value: s.slice(eq + 1) };
                if (wanted === undefined || item.name === wanted) out.push(item);
            }
            return out;
        }
        async set(name, value) {
            const o = options(name, value);
            write(o);
            const item = { name: String(o.name), value: String(o.value) };
            this.dispatchEvent(new CookieChangeEvent('change', { changed: [item] }));
        }
        async delete(name) {
            const o = options(name);
            write({ ...o, value: '', expires: 0 });
            this.dispatchEvent(new CookieChangeEvent('change', { deleted: [{ name: String(o.name) }] }));
        }
    }
    define('CookieChangeEvent', CookieChangeEvent);
    define('CookieStore', CookieStore);
    define('cookieStore', new CookieStore(key));
});

// -------------------------------------------------------------------------------------- the rest, small ---
define('BroadcastChannel', class BroadcastChannel extends EventTarget {
    constructor(name) { super(); this.name = name; this.onmessage = null; }
    postMessage() {}
    close() {}
});
let makePort;
{
    const key = {};
    class MessagePort extends EventTarget {
        constructor(k) {
            if (k !== key) throw new TypeError('Illegal constructor');
            super();
            this.onmessage = null;
        }
        postMessage(data, transfer) {
            const to = this.__other;
            if (to.__remote) {
                // The other port is in a worker, or in the page of this worker.
                to.__remote(...encodeMessage(data, transfer, to.__remote));
                return;
            }
            setTimeout(() => fireAt(to, new MessageEvent('message', { data })), 0);
        }
        start() {}
        close() {}
    }
    makePort = () => new MessagePort(key);
    define('MessagePort', MessagePort);
    define('MessageChannel', class MessageChannel {
        constructor() {
            this.port1 = new MessagePort(key);
            this.port2 = new MessagePort(key);
            hidden(this.port1, '__other', this.port2);
            hidden(this.port2, '__other', this.port1);
        }
    });
}
// ---------------------------------------------------------------------------------------------------- workers ---
// A message to or from a worker: JSON text with tags, and its buffers apart (they go as bytes). An object is
// {"$": kind, ...}; the objects count in the order of the walk, and {"$": "r", "i": n} is the n-th again.
const workerNatives = {
    start: global.__workerStart, post: global.__workerPost, terminate: global.__workerTerminate,
    toOwner: global.__workerPostToOwner, close: global.__workerClose, load: global.__workerImport,
};
for (const name of ['__workerStart', '__workerPost', '__workerTerminate', '__workerPostToOwner', '__workerClose', '__workerImport'])
    delete global[name];
// A port that goes to the other side stays in the table of this side under an id, with the other port of its pair:
// its messages to the other side go with 'P<id>\n' before the JSON, and the message that takes ports has
// 'Q<[[id, id of the other port], ...]>\n' before it.
const portTable = new Map();
const portTag = Math.random().toString(36).slice(2);
let portCount = 0;
const portId = (port) => port.__id ?? hidden(port, '__id', portTag + '-' + ++portCount).__id;
// The message `json` to the port `id` of this side: to its listeners, or on to the side where the port is now.
const toPort = (json, buffers, back) => {
    const nl = json.indexOf('\n');
    const port = portTable.get(json.slice(1, nl));
    if (!port) return;
    if (port.__remote) {
        port.__remote(json.slice(nl + 1), buffers, []);
        return;
    }
    fireAt(port, messageFrom(json.slice(nl + 1), buffers, back));
};
function encodeMessage(value, transfer, via) {
    const list = transfer === undefined ? [] : Array.isArray(transfer) ? transfer : [...(transfer?.transfer ?? [])];
    for (const t of list)
        if (!(t instanceof ArrayBuffer) && !(via && t instanceof MessagePort && !t.__remote))
            throw new DOMException(`${Object.prototype.toString.call(t)} could not be transferred.`, 'DataCloneError');
    const ports = list.filter((t) => t instanceof MessagePort);
    const seen = new Map(), buffers = [], moved = [];
    const bufferAt = (b, move) => { buffers.push(b); moved.push(move); return buffers.length - 1; };
    const walk = (v) => {
        switch (typeof v) {
        case 'undefined': return { $: 'u' };
        case 'number': return Number.isFinite(v) && !Object.is(v, -0) ? v : { $: 'f', v: Object.is(v, -0) ? '-0' : String(v) };
        case 'bigint': return { $: 'n', v: String(v) };
        case 'string': case 'boolean': return v;
        case 'function': throw notCloneable(v.name || 'A function');
        case 'symbol': throw notCloneable(String(v));
        }
        if (v === null) return null;
        if (seen.has(v)) return { $: 'r', i: seen.get(v) };
        seen.set(v, seen.size);
        if (v instanceof Boolean) return { $: 'B', v: v.valueOf() };
        if (v instanceof Number) return { $: 'N', v: walk(v.valueOf()) };
        if (v instanceof String) return { $: 'S', v: v.valueOf() };
        if (v instanceof Date) return { $: 'd', v: walk(v.getTime()) };
        if (v instanceof RegExp) return { $: 'x', s: v.source, f: v.flags };
        if (v instanceof ArrayBuffer) return { $: 'b', i: bufferAt(v, list.includes(v)) };
        if (v instanceof DataView) return { $: 'v', b: walk(v.buffer), o: v.byteOffset, l: v.byteLength };
        if (ArrayBuffer.isView(v)) return { $: 't', T: typedArrays.find((T) => v instanceof T).name, b: walk(v.buffer), o: v.byteOffset, l: v.length };
        if (v instanceof Blob) {
            const out = { $: 'L', t: v.type, b: bufferAt(v.__bytes.slice().buffer, false) };
            if (v instanceof File) Object.assign(out, { $: 'F', n: v.name, m: v.lastModified });
            return out;
        }
        if (v instanceof ImageData) return { $: 'I', w: v.width, h: v.height, d: walk(v.data) };
        if (v instanceof Map) return { $: 'm', v: [...v].map(([k, x]) => [walk(k), walk(x)]) };
        if (v instanceof Set) return { $: 's', v: [...v].map(walk) };
        if (v instanceof Error) return { $: 'e', n: v.name, m: String(v.message), k: v.stack === undefined ? undefined : String(v.stack) };
        if (v instanceof MessagePort && ports.includes(v)) return { $: 'P', i: ports.indexOf(v) };
        if (v instanceof EventTarget || v instanceof Promise || v instanceof WeakMap || v instanceof WeakSet || v instanceof WeakRef)
            throw notCloneable(Object.prototype.toString.call(v));
        if (Array.isArray(v)) {
            const a = new Array(v.length);
            for (let i = 0; i < v.length; ++i) a[i] = walk(v[i]);
            return { $: 'a', v: a };
        }
        const o = Object.create(null);
        for (const k of Object.keys(v)) o[k] = walk(v[k]);
        return { $: 'o', v: o };
    };
    const json = JSON.stringify(walk(value));
    if (!ports.length)
        return [json, buffers, moved];
    // The ports go: their messages from the other port of their pair go to the other side.
    const pairs = ports.map((port) => {
        const id = portId(port), other = port.__other;
        portTable.set(portId(other), other);
        hidden(port, '__remote', (j, b, m) => via('P' + id + '\n' + j, b, m));
        return [id, other.__id];
    });
    return ['Q' + JSON.stringify(pairs) + '\n' + json, buffers, moved];
}
// `back` sends a message to the side that sent this one; the ports of the message go to `ports`.
function decodeMessage(json, buffers, back, ports = []) {
    if (json[0] === 'Q') {
        const nl = json.indexOf('\n');
        for (const [id, otherId] of JSON.parse(json.slice(1, nl))) {
            const port = makePort();
            hidden(port, '__id', id);
            hidden(port, '__other', { __remote: (j, b, m) => back('P' + otherId + '\n' + j, b, m) });
            portTable.set(id, port);
            ports.push(port);
        }
        json = json.slice(nl + 1);
    }
    const made = [];
    const keep = (x) => { made.push(x); return x; };
    // An object made from its parts: its place first (the parts come after it in the walk).
    const later = (make) => { const at = made.push(null) - 1; return (made[at] = make()); };
    const read = (n) => {
        if (n === null || typeof n !== 'object') return n;
        switch (n.$) {
        case 'u': return undefined;
        case 'f': return n.v === '-0' ? -0 : Number(n.v);
        case 'n': return BigInt(n.v);
        case 'r': return made[n.i];
        case 'B': return keep(Object(n.v));
        case 'N': return keep(Object(read(n.v)));
        case 'S': return keep(Object(n.v));
        case 'd': return keep(new Date(read(n.v)));
        case 'x': return keep(new RegExp(n.s, n.f));
        case 'b': return keep(buffers[n.i]);
        case 'v': return later(() => new DataView(read(n.b), n.o, n.l));
        case 't': return later(() => new (typedArrays.find((T) => T.name === n.T))(read(n.b), n.o, n.l));
        case 'L': return keep(new Blob([new Uint8Array(buffers[n.b])], { type: n.t }));
        case 'F': return keep(new File([new Uint8Array(buffers[n.b])], n.n, { type: n.t, lastModified: n.m }));
        case 'I': return later(() => new ImageData(read(n.d), n.w, n.h));
        case 'm': { const m = keep(new Map()); for (const [k, x] of n.v) m.set(read(k), read(x)); return m; }
        case 's': { const s = keep(new Set()); for (const x of n.v) s.add(read(x)); return s; }
        case 'e': {
            const e = keep(new (Object.hasOwn(errorTypes, n.n) ? errorTypes[n.n] : Error)(n.m));
            if (n.k !== undefined) hidden(e, 'stack', n.k);
            return e;
        }
        case 'a': { const a = keep(new Array(n.v.length)); for (let i = 0; i < n.v.length; ++i) a[i] = read(n.v[i]); return a; }
        case 'P': return keep(ports[n.i]);
        default: {
            const o = keep({});
            for (const k of Object.keys(n.v))
                Object.defineProperty(o, k, { value: read(n.v[k]), writable: true, enumerable: true, configurable: true });
            return o;
        }
        }
    };
    return read(JSON.parse(json));
}
// `from`: the origin and the source of a message from another frame.
const messageFrom = (json, buffers, back, from = undefined) => {
    try {
        const ports = [];
        const e = new MessageEvent('message', { data: decodeMessage(json, buffers, back, ports) });
        if (ports.length) Object.defineProperty(e, 'ports', { value: Object.freeze(ports), enumerable: true });
        for (const k in from) Object.defineProperty(e, k, { value: from[k], enumerable: true });
        return e;
    } catch {
        return new MessageEvent('messageerror');
    }
};
class Worker extends EventTarget {
    #id;
    constructor(url, options = {}) {
        super();
        if (arguments.length < 1) throw new TypeError("Failed to construct 'Worker': 1 argument required, but only 0 present.");
        const href = new URL(String(url), baseUrl()).href;
        this.onmessage = this.onerror = this.onmessageerror = null;
        this.#id = workerNatives.start(href, options?.type === 'module', String(options?.name ?? ''),
            (json, buffers) => {
                const back = (j, b, m) => workerNatives.post(this.#id, j, b, m);
                if (json[0] === 'P') toPort(json, buffers, back);
                else fireAt(this, messageFrom(json, buffers, back));
            },
            (message, filename, lineno, colno) => fireAt(this, message === undefined ? new Event('error', { cancelable: true })
                : new ErrorEvent('error', { message, filename, lineno, colno, cancelable: true })));
    }
    postMessage(message, transfer) {
        const via = (j, b, m) => workerNatives.post(this.#id, j, b, m);
        via(...encodeMessage(message, transfer, via));
    }
    terminate() { workerNatives.terminate(this.#id); }
}
define('Worker', Worker);
// ----------------------------------------------------------------------------------------------------- frames ---
// The window of another frame is a proxy: it posts messages to the frame and navigates it. A frame of another
// origin has its document in another script context, out of reach: `document` is a SecurityError and
// contentDocument is null. A frame of this origin has a realm in this context: all else the proxy reads from and
// writes to the global object of that realm. Frames go by the id of their page; the proxy of a frame that went is
// closed.
{
    const N = { self: global.__frameSelf, info: global.__frameInfo, of: global.__frameOfElement, post: global.__framePost,
                go: global.__frameNavigate, listen: global.__frameListen, win: global.__frameWindow, kids: global.__frameChildren };
    for (const name of ['__frameSelf', '__frameInfo', '__frameOfElement', '__framePost', '__frameNavigate', '__frameListen', '__frameWindow', '__frameChildren'])
        delete global[name];
    // What the proxy answers itself for a frame of this origin too: the windows around the frame are proxies, and a
    // message must say which frame sent it.
    const ownKeys = new Set(['postMessage', 'parent', 'top', 'frames', 'self', 'window', 'globalThis', 'closed']);
    // The methods of an event target ask for the target as `this`: the proxy is none.
    const targetMethods = new Set(['addEventListener', 'removeEventListener', 'dispatchEvent']);
    // Listeners and properties that a script gave the window of a frame whose document has not come yet (the frame
    // shows its first, empty document), by frame: the window of the first document of this origin gets them (the
    // document tells this window when it is there). In a browser that window is the same object.
    const waiting = new Map();
    const carried = new Map();
    const blank = (id) => { const i = N.info(id); return !i || i[4]; };
    hidden(global, '__frameReady', (id) => {
        const g = !blank(id) && N.win(id);
        if (!g) return;
        const list = waiting.get(id), props = carried.get(id);
        waiting.delete(id);
        carried.delete(id);
        if (props) for (const [k, v] of props) g[k] = v;
        if (list) for (const args of list) g.addEventListener(...args);
    });
    const selfId = N.self ? N.self() : 0;
    const proxies = new Map();
    // `window[i]`: the window of frame i of a window.
    const isIndex = (k) => typeof k === 'string' && /^(0|[1-9][0-9]*)$/.test(k);
    const frameAt = (id, i) => {
        const ids = N.kids(id);
        return i < ids.length ? windowOf(ids[i]) : undefined;
    };
    const windowOf = (id) => {
        if (!id) return null;
        if (id === selfId) return global;
        let w = proxies.get(id);
        if (!w) proxies.set(id, (w = frameWindow(id)));
        return w;
    };
    const targetOf = (targetOrigin) => {
        const t = targetOrigin === undefined ? '/' : String(targetOrigin);
        if (t === '*') return t;
        if (t === '/') return location.origin;
        try {
            return new URL(t).origin;
        } catch {
            throw new DOMException(`Invalid target origin '${t}' in a call to 'postMessage'.`, 'SyntaxError');
        }
    };
    const crossOrigin = () => new DOMException(`Blocked a frame with origin "${location.origin}" from accessing a cross-origin frame.`, 'SecurityError');
    class FrameLocation {
        #id;
        constructor(id) { this.#id = id; }
        get href() {
            const info = N.info(this.#id);
            if (info && info[3] && new URL(info[3]).origin !== location.origin) throw crossOrigin();
            return info ? info[3] : '';
        }
        set href(url) { N.go(this.#id, String(url)); }
        assign(url) { N.go(this.#id, String(url)); }
        replace(url) { N.go(this.#id, String(url)); }
        toString() { return this.href; }
    }
    function frameWindow(id) {
        const info = () => N.info(id);
        const where = new FrameLocation(id);
        const w = {
            postMessage(message, options, transfer) {
                const o = options !== null && typeof options === 'object' ? options : { targetOrigin: options, transfer };
                const target = targetOf(o.targetOrigin);
                const via = (j, b, m) => N.post(id, j, b, m, '*');
                const [json, buffers, moved] = encodeMessage(message, o.transfer, via);
                N.post(id, json, buffers, moved, target);
            },
            get location() { return where; },
            set location(url) { N.go(id, String(url)); },
            get parent() { const i = info(); return i ? windowOf(i[0]) ?? p : null; },
            get top() { const i = info(); return i ? windowOf(i[1]) : null; },
            get frames() { return p; },
            get self() { return p; },
            get window() { return p; },
            get globalThis() { return p; },
            get length() { const i = info(); return i ? i[2] : 0; },
            get closed() { return !info(); },
            get opener() { return null; },
            get document() { throw crossOrigin(); },
            addEventListener(...args) {
                const list = waiting.get(id);
                if (list) list.push(args);
                else waiting.set(id, [args]);
            },
            removeEventListener(type, listener) {
                const list = waiting.get(id);
                if (list) waiting.set(id, list.filter((a) => a[0] !== type || a[1] !== listener));
            },
            focus() {},
            blur() {},
            close() {},
        };
        Object.defineProperty(w, Symbol.toStringTag, { value: 'Window', configurable: true });
        const bound = new Map();
        const p = new Proxy(w, {
            get(t, k) {
                if (isIndex(k)) return frameAt(id, +k);
                const g = N.win(id);
                if (!g || ownKeys.has(k) || ((k === 'addEventListener' || k === 'removeEventListener') && blank(id))) return Reflect.get(t, k);
                const v = g[k];
                if (typeof v !== 'function' || !targetMethods.has(k)) return v;
                let b = bound.get(k);
                if (!b || b.of !== v) bound.set(k, (b = { of: v, fn: v.bind(g) }));
                return b.fn;
            },
            set(t, k, v) {
                const g = N.win(id);
                if (!g) return Reflect.set(t, k, v);
                g[k] = v;
                if (blank(id)) (carried.get(id) ?? carried.set(id, new Map()).get(id)).set(k, v);
                return true;
            },
            has(t, k) {
                if (isIndex(k)) return +k < N.kids(id).length;
                const g = N.win(id);
                return g ? k in g : k in t;
            },
            deleteProperty(t, k) { const g = N.win(id); return g ? delete g[k] : delete t[k]; },
            defineProperty(t, k, d) {
                const g = N.win(id);
                if (!g) return Reflect.defineProperty(t, k, d);
                Object.defineProperty(g, k, d);
                return true;
            },
            getOwnPropertyDescriptor(t, k) {
                const g = N.win(id);
                if (!g) return Reflect.getOwnPropertyDescriptor(t, k);
                const d = Object.getOwnPropertyDescriptor(g, k);
                if (d) d.configurable = true;  // (the proxy's own object has no such property)
                return d;
            },
            ownKeys(t) { const g = N.win(id); return g ? Reflect.ownKeys(g) : Reflect.ownKeys(t); },
            getPrototypeOf(t) { const g = N.win(id); return g ? Object.getPrototypeOf(g) : Object.getPrototypeOf(t); },
        });
        return p;
    }
    if (selfId) {
        Object.defineProperty(global, 'parent', { get() { return windowOf(N.info(selfId)[0]) ?? global; }, configurable: true, enumerable: true });
        Object.defineProperty(global, 'top', { get() { return windowOf(N.info(selfId)[1]); }, configurable: true, enumerable: true });
        Object.defineProperty(global, 'length', { get() { return N.info(selfId)[2]; }, configurable: true });
        // The page tells this window when it has another number of frames: the window has a property for each index.
        let indexed = 0;
        hidden(global, '__framesChanged', (count) => {
            for (; indexed < count; ++indexed) {
                const i = indexed;
                Object.defineProperty(global, i, { get() { return frameAt(selfId, i); }, configurable: true });
            }
            while (indexed > count) delete global[--indexed];
        });
        global.__framesChanged(N.info(selfId)[2]);
        Object.defineProperty(HTMLIFrameElement.prototype, 'contentWindow', {
            get() { return windowOf(N.of(this)); }, configurable: true, enumerable: true,
        });
        // (After the bindings of this document are in place: the parent finds this window then.)
        const up = N.win(N.info(selfId)[0]);
        if (up && up.__frameReady) queueMicrotask(() => up.__frameReady(selfId));
        N.listen((json, buffers, origin, source) => {
            const back = (j, b, m) => N.post(source, j, b, m, '*');
            if (json[0] === 'P') toPort(json, buffers, back);
            else global.dispatchEvent(messageFrom(json, buffers, back, { origin, source: windowOf(source) }));
        });
    }
}
// The global of a worker: no document and no window; postMessage, close and importScripts of a worker.
hidden(global, '__setUpWorker', (name, scope = 'DedicatedWorkerGlobalScope') => {
    delete global.__setUpWorker;
    for (const n of ['document', 'window', 'parent', 'top', 'frames', 'opener', 'frameElement', 'alert', 'confirm', 'prompt',
        'print', 'open', 'localStorage', 'sessionStorage', 'customElements', 'history', 'visualViewport', 'getComputedStyle',
        'getSelection', 'matchMedia', 'requestAnimationFrame', 'cancelAnimationFrame', 'Image', 'Audio', 'Option', 'webkit',
        'scrollTo', 'scroll', 'scrollBy', 'innerWidth', 'innerHeight', 'outerWidth', 'outerHeight', 'scrollX', 'scrollY',
        'pageXOffset', 'pageYOffset', 'screen', 'devicePixelRatio', 'focus', 'blur', 'stop'])
        Reflect.deleteProperty(global, n);
    // No elements by name: the named properties object goes from under Window.prototype.
    Object.setPrototypeOf(Window.prototype, Object.getPrototypeOf(Object.getPrototypeOf(Window.prototype)));
    class WorkerGlobalScope extends EventTarget { constructor() { throw new TypeError('Illegal constructor'); } }
    const Scope = { [scope]: class extends WorkerGlobalScope {} }[scope];
    for (const C of [WorkerGlobalScope, Scope]) {
        Object.defineProperty(C, Symbol.hasInstance, { value: (o) => o === global });
        define(C.name, C);
    }
    Object.defineProperty(global, Symbol.toStringTag, { value: scope, configurable: true });
    define('name', String(name));
    define('postMessage', function postMessage(message, transfer) { workerNatives.toOwner(...encodeMessage(message, transfer, workerNatives.toOwner)); });
    define('close', function close() { workerNatives.close(); });
    define('importScripts', function importScripts(...urls) {
        for (const url of urls) workerNatives.load(new URL(String(url), location.href).href);
    });
});
hidden(global, '__workerReceive', (json, buffers) => {
    if (json[0] === 'P') toPort(json, buffers, workerNatives.toOwner);
    else global.dispatchEvent(messageFrom(json, buffers, workerNatives.toOwner));
});
// WebSocket, on the page's network thread (bindings_window.cpp, __wsOpen).
{
    const wsOpen = global.__wsOpen, wsSend = global.__wsSend, wsClose = global.__wsClose;
    delete global.__wsOpen;
    delete global.__wsSend;
    delete global.__wsClose;
    const fail = (what, message, name = 'SyntaxError') => new DOMException(`Failed to ${what}: ${message}`, name);
    class CloseEvent extends Event {
        #code; #reason; #wasClean;
        constructor(type, init = {}) {
            super(type, init);
            this.#code = Number(init.code ?? 0) & 0xffff;
            this.#reason = String(init.reason ?? '');
            this.#wasClean = !!init.wasClean;
        }
        get code() { return this.#code; }
        get reason() { return this.#reason; }
        get wasClean() { return this.#wasClean; }
    }
    class WebSocket extends EventTarget {
        #id = 0; #url; #state = 0; #protocol = ''; #extensions = ''; #binaryType = 'blob';
        constructor(url, protocols = []) {
            super();
            const what = "construct 'WebSocket'";
            let u;
            try {
                u = new URL(String(url), location.href);
            } catch {
                throw fail(what, `The URL '${url}' is invalid.`);
            }
            if (u.protocol === 'http:' || u.protocol === 'https:') u = new URL('ws' + u.href.slice(4));
            if (u.protocol !== 'ws:' && u.protocol !== 'wss:')
                throw fail(what, `The URL's scheme must be either 'http', 'https', 'ws', or 'wss'. '${u.protocol.slice(0, -1)}' is not allowed.`);
            if (u.hash) throw fail(what, `The URL contains a fragment identifier ('${u.hash}'). Fragment identifiers are not allowed in WebSocket URLs.`);
            const list = typeof protocols === 'string' ? [protocols] : [...protocols].map(String);
            for (let i = 0; i < list.length; i++) {
                if (!/^[!#$%&'*+.^_`|~0-9A-Za-z-]+$/.test(list[i])) throw fail(what, `The subprotocol '${list[i]}' is invalid.`);
                if (list.indexOf(list[i]) !== i) throw fail(what, `The subprotocol '${list[i]}' is duplicated.`);
            }
            this.#url = u.href;
            this.onopen = this.onmessage = this.onerror = this.onclose = null;
            this.#id = wsOpen(this.#url, list, (type, a, b, c) => this.#event(type, a, b, c));
        }
        #event(type, a, b, c) {
            if (type === 'open') {
                this.#state = 1;
                this.#protocol = a;
                this.#extensions = b;
                fireAt(this, new Event('open'));
            } else if (type === 'message') {
                if (this.#state !== 1) return;
                const data = typeof a === 'string' || this.#binaryType === 'arraybuffer' ? a : new Blob([a]);
                const e = new MessageEvent('message', { data });
                Object.defineProperty(e, 'origin', { value: new URL(this.#url).origin, enumerable: true });
                fireAt(this, e);
            } else if (type === 'close') {
                this.#state = 3;
                if (!c) fireAt(this, new Event('error'));
                fireAt(this, new CloseEvent('close', { code: a, reason: b, wasClean: c }));
            }
        }
        get url() { return this.#url; }
        get readyState() { return this.#state; }
        get protocol() { return this.#protocol; }
        get extensions() { return this.#extensions; }
        get bufferedAmount() { return 0; }
        get binaryType() { return this.#binaryType; }
        set binaryType(value) { if (value === 'blob' || value === 'arraybuffer') this.#binaryType = value; }
        send(data) {
            if (this.#state === 0) throw fail("execute 'send' on 'WebSocket'", 'Still in CONNECTING state.', 'InvalidStateError');
            if (this.#state !== 1) return;
            if (data instanceof Blob) data = data.__bytes;
            else if (!(data instanceof ArrayBuffer || ArrayBuffer.isView(data))) data = String(data);
            wsSend(this.#id, data);
        }
        close(code, reason) {
            const what = "execute 'close' on 'WebSocket'";
            if (code !== undefined && code !== 1000 && !(code >= 3000 && code <= 4999))
                throw fail(what, `The close code must be either 1000, or between 3000 and 4999. ${code} is neither.`, 'InvalidAccessError');
            reason = reason === undefined ? '' : String(reason);
            if (new TextEncoder().encode(reason).length > 123) throw fail(what, 'The message must not be greater than 123 bytes.');
            if (this.#state >= 2) return;
            // (While it connects: the handshake stops, and the close that follows is not clean.)
            this.#state = 2;
            wsClose(this.#id, code ?? 1000, reason);
        }
    }
    for (const [k, v] of [['CONNECTING', 0], ['OPEN', 1], ['CLOSING', 2], ['CLOSED', 3]]) {
        Object.defineProperty(WebSocket, k, { value: v, enumerable: true });
        Object.defineProperty(WebSocket.prototype, k, { value: v, enumerable: true });
    }
    define('WebSocket', WebSocket);
    define('CloseEvent', CloseEvent);
}
define('EventSource', class EventSource extends EventTarget {
    constructor(url) { super(); this.url = String(url); this.readyState = 2; this.withCredentials = false; }
    close() {}
});
define('TouchEvent', class TouchEvent extends UIEvent {});
define('ClipboardEvent', class ClipboardEvent extends Event {});
define('BeforeUnloadEvent', class BeforeUnloadEvent extends Event {});
define('SecurityPolicyViolationEvent', class SecurityPolicyViolationEvent extends Event {});
define('trustedTypes', undefined);
define('scheduler', {
    postTask: (fn, options = {}) => new Promise((resolve, reject) =>
        setTimeout(() => { try { resolve(fn()); } catch (e) { reject(e); } }, options.delay || 0)),
    yield: () => new Promise((resolve) => setTimeout(resolve, 0)),
});
// ------------------------------------------------------------------------------------------- structuredClone ---
// The native copy is fast, for plain objects and arrays of a usual size. The rest of the algorithm is here: other
// built-in types, many shared objects, cycles, and objects with many properties.
const fastClone = global.structuredClone;
const typedArrays = [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array,
    Float32Array, Float64Array, BigInt64Array, BigUint64Array];
const errorTypes = { Error, EvalError, RangeError, ReferenceError, SyntaxError, TypeError, URIError };
const notCloneable = (what) => new DOMException(`${what} could not be cloned.`, 'DataCloneError');
function cloneValue(value, memory) {
    if (typeof value === 'symbol' || typeof value === 'function')
        throw notCloneable(String(typeof value === 'function' ? value.name || 'A function' : 'A symbol'));
    if (value === null || typeof value !== 'object')
        return value;
    if (memory.has(value))
        return memory.get(value);
    let copy;
    const keep = (made) => { memory.set(value, made); return made; };
    if (value instanceof Boolean || value instanceof Number || value instanceof String || value instanceof BigInt)
        return keep(Object(value.valueOf()));
    if (value instanceof Date)
        return keep(new Date(value.getTime()));
    if (value instanceof RegExp)
        return keep(new RegExp(value.source, value.flags));
    if (value instanceof ArrayBuffer)
        return keep(value.slice(0));
    if (value instanceof DataView)
        return keep(new DataView(cloneValue(value.buffer, memory), value.byteOffset, value.byteLength));
    if (ArrayBuffer.isView(value)) {
        const Type = typedArrays.find((T) => value instanceof T);
        return keep(new Type(cloneValue(value.buffer, memory), value.byteOffset, value.length));
    }
    if (value instanceof Blob)
        return value;  // (it cannot change)
    if (value instanceof Map) {
        copy = keep(new Map());
        for (const [k, v] of value) copy.set(cloneValue(k, memory), cloneValue(v, memory));
        return copy;
    }
    if (value instanceof Set) {
        copy = keep(new Set());
        for (const v of value) copy.add(cloneValue(v, memory));
        return copy;
    }
    if (value instanceof Error) {
        const Type = Object.hasOwn(errorTypes, value.name) ? errorTypes[value.name] : Error;
        copy = keep(new Type(String(value.message)));
        if (value.stack !== undefined) hidden(copy, 'stack', String(value.stack));
        if (Object.hasOwn(value, 'cause')) hidden(copy, 'cause', cloneValue(value.cause, memory));
        return copy;
    }
    if (value instanceof EventTarget || value instanceof Promise || value instanceof WeakMap ||
        value instanceof WeakSet || value instanceof WeakRef)
        throw notCloneable(Object.prototype.toString.call(value));
    copy = keep(Array.isArray(value) ? new Array(value.length) : {});
    for (const k of Object.keys(value)) copy[k] = cloneValue(value[k], memory);
    return copy;
}
define('structuredClone', function structuredClone(value) {
    try {
        return fastClone(value);
    } catch {
        return cloneValue(value, new Map());
    }
});

// --------------------------------------------------------------------------------------------- SubtleCrypto ---
// On libcrypt (bindings_crypto.cpp): digest (SHA-1, SHA-256, SHA-384, SHA-512); HMAC; AES-GCM (an iv of 12 bytes, a
// tag of 128 bits), AES-CTR and AES-CBC, with keys of 128 or 256 bits; Ed25519; X25519; the verification of ECDSA (P-256 with
// SHA-256, P-384 with SHA-384, P-521 with SHA-512) and of RSASSA-PKCS1-v1_5 (SHA-256, SHA-512); PBKDF2 and HKDF. Each
// key takes the formats raw, jwk, spki and pkcs8 as the standard gives them. Other algorithms (AES-KW, ECDH,
// RSA-PSS, RSA-OAEP), the signing of ECDSA and RSA, and their key generation reject with NotSupportedError.
{
    const native = global.__crypto;
    delete global.__crypto;
    let subtle = null;
    const load = lazy(['CryptoKey', 'SubtleCrypto'], () => {
        const fail = (name, message) => new DOMException(message, name);
        const notSupported = (what) => fail('NotSupportedError', `${what} is not supported.`);
        const dataError = () => fail('DataError', 'The key data is not valid.');
        const access = (what) => fail('InvalidAccessError', what);
        const copy = (data) => {
            if (data instanceof ArrayBuffer) return new Uint8Array(data.slice(0));
            if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength));
            throw new TypeError('The data is not an ArrayBuffer or a view of one.');
        };
        const blockBits = { 'SHA-1': 512, 'SHA-256': 512, 'SHA-384': 1024, 'SHA-512': 1024 };
        const hashBits = { 'SHA-1': 160, 'SHA-256': 256, 'SHA-384': 384, 'SHA-512': 512 };
        const supported = ['AES-GCM', 'AES-CTR', 'AES-CBC', 'HMAC', 'Ed25519', 'X25519', 'ECDSA', 'RSASSA-PKCS1-v1_5', 'PBKDF2', 'HKDF'];
        const names = {};
        for (const n of [...supported, ...Object.keys(blockBits)]) names[n.toUpperCase()] = n;
        const hashOf = (h) => {
            if (h === undefined) throw new TypeError('The algorithm has no hash.');
            const n = names[String(typeof h === 'object' && h !== null ? h.name : h).toUpperCase()];
            if (!(n in blockBits)) throw notSupported(`The hash '${h?.name ?? h}'`);
            return n;
        };
        // An algorithm as a dictionary with its canonical name (and its hash, by name), of one of `supported`.
        const normalize = (algorithm) => {
            const a = typeof algorithm === 'string' ? { name: algorithm } : algorithm;
            if (a === null || typeof a !== 'object') throw new TypeError('The algorithm is not an object or a name.');
            const name = names[String(a.name).toUpperCase()];
            if (!supported.includes(name)) throw notSupported(`The algorithm '${a.name}'`);
            const r = { ...a, name };
            if (a.hash !== undefined) r.hash = hashOf(a.hash);
            return r;
        };

        // Keys. The bytes of each are in `material`, out of the reach of scripts.
        const token = Symbol();
        const material = new WeakMap();
        class CryptoKey {
            #type; #extractable; #algorithm; #usages;
            constructor(t, type, extractable, algorithm, usages, data) {
                if (t !== token) throw new TypeError('Illegal constructor');
                this.#type = type;
                this.#extractable = !!extractable;
                this.#algorithm = algorithm;
                this.#usages = usages;
                material.set(this, data);
            }
            get type() { return this.#type; }
            get extractable() { return this.#extractable; }
            get algorithm() { return this.#algorithm; }
            get usages() { return this.#usages; }
        }
        const usagesOf = {
            'AES-GCM': { secret: ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'] },
            'AES-CTR': { secret: ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'] },
            'AES-CBC': { secret: ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'] },
            HMAC: { secret: ['sign', 'verify'] },
            Ed25519: { private: ['sign'], public: ['verify'] },
            X25519: { private: ['deriveKey', 'deriveBits'], public: [] },
            ECDSA: { public: ['verify'] },
            'RSASSA-PKCS1-v1_5': { public: ['verify'] },
            PBKDF2: { secret: ['deriveKey', 'deriveBits'] },
            HKDF: { secret: ['deriveKey', 'deriveBits'] },
        };
        const makeKey = (type, extractable, algorithm, usages, data) => {
            usages = [...new Set([...usages].map(String))];
            const ok = usagesOf[algorithm.name][type] ?? [];
            for (const u of usages) if (!ok.includes(u)) throw fail('SyntaxError', `Cannot create a key with the usage '${u}'.`);
            if (type !== 'public' && usages.length === 0) throw fail('SyntaxError', 'Usages cannot be empty when creating a key.');
            return new CryptoKey(token, type, extractable, algorithm, usages, data);
        };
        // The key for an operation: of the algorithm `name` and with `usage`.
        const keyFor = (key, name, usage) => {
            if (!(key instanceof CryptoKey)) throw new TypeError('The key is not a CryptoKey.');
            if (key.algorithm.name !== name) throw access(`The key is not a key of ${name}.`);
            if (!key.usages.includes(usage)) throw access(`The key does not permit the operation '${usage}'.`);
            return material.get(key);
        };

        // Base64url (JWK) and DER (spki and pkcs8).
        const b64u = (b) => btoa(String.fromCharCode(...b)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
        const unb64u = (s) => {
            if (typeof s !== 'string' || /[^A-Za-z0-9_-]/.test(s)) throw dataError();
            return Uint8Array.from(atob(s.replace(/-/g, '+').replace(/_/g, '/')), (c) => c.charCodeAt(0));
        };
        const hex = (b) => Array.from(b, (x) => x.toString(16).padStart(2, '0')).join('');
        const unhex = (s) => Uint8Array.from(s.match(/../g), (h) => parseInt(h, 16));
        const der = (b) => {  // the elements in `b`: [tag, content]
            const r = [];
            for (let at = 0; at < b.length;) {
                if (at + 2 > b.length) throw dataError();
                const tag = b[at];
                let size = b[at + 1], start = at + 2;
                if (size & 0x80) {
                    const n = size & 0x7f;
                    if (n < 1 || n > 3) throw dataError();
                    size = 0;
                    for (let i = 0; i < n; i++) size = size * 256 + (b[start++] ?? 0);
                }
                if (start + size > b.length) throw dataError();
                r.push([tag, b.subarray(start, start + size)]);
                at = start + size;
            }
            return r;
        };
        const tlv = (tag, ...parts) => {
            const size = parts.reduce((n, p) => n + p.length, 0);
            const head = size < 128 ? [tag, size] : size < 256 ? [tag, 0x81, size] : [tag, 0x82, size >> 8, size & 255];
            const r = new Uint8Array(head.length + size);
            r.set(head);
            let at = head.length;
            for (const p of parts) r.set(p, (at += p.length) - p.length);
            return r;
        };
        const one = (b, tag) => {
            const items = der(b);
            if (items.length !== 1 || items[0][0] !== tag) throw dataError();
            return items[0][1];
        };
        const stripZeros = (b) => { let i = 0; while (i < b.length - 1 && b[i] === 0) i++; return b.slice(i); };
        const integer = (b) => { b = stripZeros(b); return tlv(2, ...(b[0] & 0x80 ? [Uint8Array.of(0)] : []), b); };
        const oids = { '2b6570': 'Ed25519', '2b656e': 'X25519', '2a8648ce3d0201': 'ECDSA', '2a864886f70d010101': 'RSASSA-PKCS1-v1_5' };
        const curves = { 'P-256': '2a8648ce3d030107', 'P-384': '2b81040022', 'P-521': '2b81040023' };
        const pointBytes = { 'P-256': 65, 'P-384': 97, 'P-521': 133 };
        const spkiOf = (b) => {
            const [[algTag, alg], [bitsTag, bits], ...rest] = der(one(b, 0x30));
            const [[oidTag, oid], param] = der(alg);
            if (algTag !== 0x30 || bitsTag !== 3 || oidTag !== 6 || rest.length || bits[0] !== 0) throw dataError();
            return { name: oids[hex(oid)], curve: param?.[0] === 6 ? hex(param[1]) : '', key: bits.subarray(1) };
        };
        const spki = (name, key, curve) => {
            const oid = Object.keys(oids).find((k) => oids[k] === name);
            const param = name === 'ECDSA' ? [tlv(6, unhex(curves[curve]))] : name === 'RSASSA-PKCS1-v1_5' ? [Uint8Array.of(5, 0)] : [];
            return tlv(0x30, tlv(0x30, tlv(6, unhex(oid)), ...param), tlv(3, Uint8Array.of(0), key));
        };
        const pkcs8Of = (b, name) => {
            const [[vTag], [algTag, alg], [keyTag, key]] = der(one(b, 0x30));
            if (vTag !== 2 || algTag !== 0x30 || keyTag !== 4 || oids[hex(one(alg, 6))] !== name) throw dataError();
            const secret = one(key, 4);
            if (secret.length !== 32) throw dataError();
            return secret;
        };
        const pkcs8 = (name, secret) => {
            const oid = Object.keys(oids).find((k) => oids[k] === name);
            return tlv(0x30, Uint8Array.of(2, 1, 0), tlv(0x30, tlv(6, unhex(oid))), tlv(4, tlv(4, secret)));
        };

        // importKey, the part of each algorithm: → the key.
        const jwkAlg = {
            'AES-GCM': (bits) => `A${bits}GCM`, 'AES-CTR': (bits) => `A${bits}CTR`, 'AES-CBC': (bits) => `A${bits}CBC`,
            HMAC: (bits, hash) => 'HS' + hash.slice(4),
            'RSASSA-PKCS1-v1_5': (bits, hash) => 'RS' + hash.slice(4),
        };
        const importAs = (a, format, data, extractable, usages) => {
            const name = a.name;
            const jwk = format === 'jwk' ? data : null;
            if (jwk) {
                if (jwk.ext === false && extractable) throw dataError();
                if (Array.isArray(jwk.key_ops) && usages.some((u) => !jwk.key_ops.includes(u))) throw dataError();
            }
            const want = (kty) => { if (jwk.kty !== kty) throw dataError(); };
            if (name === 'AES-GCM' || name === 'AES-CTR' || name === 'AES-CBC' || name === 'HMAC') {
                if (format !== 'raw' && format !== 'jwk') throw notSupported(`The format '${format}' for ${name}`);
                if (name === 'HMAC' && a.hash === undefined) throw new TypeError('The algorithm has no hash.');
                if (jwk) want('oct');
                const bytes = jwk ? unb64u(jwk.k) : data;
                const bits = bytes.length * 8;
                if (jwk && jwk.alg !== undefined && jwk.alg !== jwkAlg[name](bits, a.hash)) throw dataError();
                if (name === 'HMAC') {
                    const length = a.length === undefined ? bits : Number(a.length);
                    if (bits === 0 || length > bits || length <= bits - 8) throw dataError();
                    return makeKey('secret', extractable, { name, hash: { name: a.hash }, length }, usages, { bytes });
                }
                if (bits === 192) throw notSupported('An AES key of 192 bits');
                if (bits !== 128 && bits !== 256) throw dataError();
                return makeKey('secret', extractable, { name, length: bits }, usages, { bytes });
            }
            if (name === 'PBKDF2' || name === 'HKDF') {
                if (format !== 'raw') throw notSupported(`The format '${format}' for ${name}`);
                if (extractable) throw fail('SyntaxError', `A key of ${name} cannot be extractable.`);
                return makeKey('secret', false, { name }, usages, { bytes: data });
            }
            if (name === 'Ed25519' || name === 'X25519') {
                const publicOf = (secret) => new Uint8Array(native(name === 'Ed25519' ? 'ed25519-public' : 'x25519-public', secret));
                let pub, secret;
                if (format === 'raw') pub = data;
                else if (format === 'spki') {
                    const s = spkiOf(data);
                    if (s.name !== name) throw dataError();
                    pub = s.key;
                } else if (format === 'pkcs8') {
                    secret = pkcs8Of(data, name);
                } else {
                    want('OKP');
                    if (jwk.crv !== name) throw dataError();
                    pub = unb64u(jwk.x);
                    if (jwk.d !== undefined) {
                        secret = unb64u(jwk.d);
                        if (secret.length !== 32 || hex(publicOf(secret)) !== hex(pub)) throw dataError();
                    }
                }
                if (secret) return makeKey('private', extractable, { name }, usages, { secret, pub: publicOf(secret) });
                if (pub.length !== 32) throw dataError();
                return makeKey('public', true, { name }, usages, { pub: pub.slice() });
            }
            if (name === 'ECDSA') {
                const curve = a.namedCurve;
                if (!(curve in curves)) throw curve === undefined ? new TypeError('The algorithm has no namedCurve.') : notSupported(`The curve '${curve}'`);
                let point;
                if (format === 'raw') point = data;
                else if (format === 'spki') {
                    const s = spkiOf(data);
                    if (s.name !== name || s.curve !== curves[curve]) throw dataError();
                    point = s.key;
                } else if (format === 'jwk') {
                    want('EC');
                    if (jwk.crv !== curve) throw dataError();
                    if (jwk.d !== undefined) throw notSupported('A private key of ECDSA');
                    const x = unb64u(jwk.x), y = unb64u(jwk.y);
                    point = Uint8Array.of(4, ...x, ...y);
                } else throw notSupported('A private key of ECDSA');
                if (point[0] !== 4) throw notSupported('A compressed point');
                if (point.length !== pointBytes[curve]) throw dataError();
                return makeKey('public', true, { name, namedCurve: curve }, usages, { point: point.slice() });
            }
            // RSASSA-PKCS1-v1_5
            if (a.hash === undefined) throw new TypeError('The algorithm has no hash.');
            if (a.hash !== 'SHA-256' && a.hash !== 'SHA-512') throw notSupported(`RSA with the hash ${a.hash}`);
            let n, e;
            if (format === 'spki') {
                const s = spkiOf(data);
                if (s.name !== name) throw dataError();
                const [[nTag, nb], [eTag, eb]] = der(one(s.key, 0x30));
                if (nTag !== 2 || eTag !== 2) throw dataError();
                n = stripZeros(nb);
                e = stripZeros(eb);
            } else if (format === 'jwk') {
                want('RSA');
                if (jwk.d !== undefined) throw notSupported('A private key of RSA');
                if (jwk.alg !== undefined && jwk.alg !== jwkAlg[name](0, a.hash)) throw dataError();
                n = stripZeros(unb64u(jwk.n));
                e = stripZeros(unb64u(jwk.e));
            } else throw notSupported(`The format '${format}' for ${name}`);
            return makeKey('public', true, { name, modulusLength: n.length * 8, publicExponent: e, hash: { name: a.hash } }, usages,
                           { n, e });
        };
        const importKey = (format, keyData, algorithm, extractable, usages) => {
            const a = normalize(algorithm);
            if (format === 'jwk') {
                if (keyData === null || typeof keyData !== 'object') throw new TypeError('The key data is not a JsonWebKey.');
            } else if (format === 'raw' || format === 'spki' || format === 'pkcs8') {
                keyData = copy(keyData);
            } else {
                throw new TypeError(`The format '${format}' is not one of raw, spki, pkcs8 and jwk.`);
            }
            try {
                return importAs(a, format, keyData, extractable, [...usages].map(String));
            } catch (e) {
                throw e instanceof DOMException || e instanceof TypeError && /algorithm|format/.test(e.message) ? e : dataError();
            }
        };

        const exportKey = (format, key) => {
            if (!(key instanceof CryptoKey)) throw new TypeError('The key is not a CryptoKey.');
            if (!key.extractable) throw access('The key is not extractable.');
            const m = material.get(key), a = key.algorithm, name = a.name;
            const no = () => notSupported(`The format '${format}' for this key`);
            if (format === 'jwk') {
                const r = { key_ops: key.usages.slice(), ext: true };
                if (m.bytes) Object.assign(r, { kty: 'oct', k: b64u(m.bytes), alg: jwkAlg[name](m.bytes.length * 8, a.hash?.name) });
                else if (m.pub) Object.assign(r, { kty: 'OKP', crv: name, x: b64u(m.pub) }, m.secret ? { d: b64u(m.secret) } : {});
                else if (m.point) {
                    const half = (m.point.length - 1) / 2;
                    Object.assign(r, { kty: 'EC', crv: a.namedCurve, x: b64u(m.point.subarray(1, 1 + half)), y: b64u(m.point.subarray(1 + half)) });
                } else Object.assign(r, { kty: 'RSA', n: b64u(m.n), e: b64u(m.e), alg: jwkAlg[name](0, a.hash.name) });
                return r;
            }
            let out;
            if (format === 'raw') {
                if (key.type === 'private') throw no();
                out = m.bytes ?? m.pub ?? m.point;
                if (!out) throw no();
            } else if (format === 'spki') {
                if (key.type !== 'public') throw no();
                out = m.point ? spki(name, m.point, a.namedCurve) : m.pub ? spki(name, m.pub) : spki(name, tlv(0x30, integer(m.n), integer(m.e)));
            } else if (format === 'pkcs8') {
                if (key.type !== 'private') throw no();
                out = pkcs8(name, m.secret);
            } else {
                throw new TypeError(`The format '${format}' is not one of raw, spki, pkcs8 and jwk.`);
            }
            return out.slice().buffer;
        };

        const generateKey = (algorithm, extractable, usages) => {
            const a = normalize(algorithm), name = a.name;
            usages = [...usages].map(String);
            const random = (bytes) => new Uint8Array(native('random', bytes));
            if (name === 'AES-GCM' || name === 'AES-CTR' || name === 'AES-CBC') {
                const bits = Number(a.length);
                if (bits === 192) throw notSupported('An AES key of 192 bits');
                if (bits !== 128 && bits !== 256) throw fail('OperationError', 'The length of an AES key must be 128, 192 or 256 bits.');
                return importAs(a, 'raw', random(bits / 8), extractable, usages);
            }
            if (name === 'HMAC') {
                const bits = a.length === undefined ? blockBits[hashOf(a.hash)] : Number(a.length);
                if (!bits) throw fail('OperationError', 'The length of an HMAC key cannot be 0.');
                if (bits % 8) throw notSupported('An HMAC key of a length that is not whole bytes');
                return importAs(a, 'raw', random(bits / 8), extractable, usages);
            }
            if (name === 'Ed25519' || name === 'X25519') {
                const ok = usagesOf[name];
                for (const u of usages)
                    if (!ok.private.includes(u) && !ok.public.includes(u)) throw fail('SyntaxError', `Cannot create a key with the usage '${u}'.`);
                const secret = random(32);
                const pub = new Uint8Array(native(name === 'Ed25519' ? 'ed25519-public' : 'x25519-public', secret));
                return {
                    publicKey: makeKey('public', true, { name }, usages.filter((u) => ok.public.includes(u)), { pub }),
                    privateKey: makeKey('private', extractable, { name }, usages.filter((u) => ok.private.includes(u)), { secret, pub }),
                };
            }
            throw notSupported(`Generating a key of ${name}`);
        };

        const sign = (algorithm, key, data) => {
            const a = normalize(algorithm), m = keyFor(key, a.name, 'sign');
            data = copy(data);
            if (a.name === 'HMAC') return native('hmac', key.algorithm.hash.name, m.bytes, data);
            if (a.name === 'Ed25519') return native('ed25519-sign', m.secret, data);
            throw notSupported(`Signing with ${a.name}`);
        };
        const curveHash = { 'P-256': 'SHA-256', 'P-384': 'SHA-384', 'P-521': 'SHA-512' };
        const verify = (algorithm, key, signature, data) => {
            const a = normalize(algorithm), m = keyFor(key, a.name, 'verify');
            signature = copy(signature);
            data = copy(data);
            if (a.name === 'HMAC') return native('hmac-verify', key.algorithm.hash.name, m.bytes, data, signature);
            if (a.name === 'Ed25519') return native('ed25519-verify', m.pub, data, signature);
            if (a.name === 'ECDSA') {
                const curve = key.algorithm.namedCurve;
                if (hashOf(a.hash) !== curveHash[curve]) throw notSupported(`ECDSA on ${curve} with ${a.hash}`);
                return native('ecdsa-verify', curve, m.point, data, signature);
            }
            if (a.name === 'RSASSA-PKCS1-v1_5') return native('rsa-verify', key.algorithm.hash.name, m.n, m.e, data, signature);
            throw notSupported(`Verifying with ${a.name}`);
        };

        // encrypt and decrypt, and wrapKey and unwrapKey on them: `usage` is the one the key needs.
        const cipher = (algorithm, key, data, usage, seal) => {
            const a = normalize(algorithm), m = keyFor(key, a.name, usage);
            data = copy(data);
            if (a.name === 'AES-GCM') {
                const iv = copy(a.iv);
                if (iv.length !== 12) throw notSupported('An iv of other than 12 bytes');
                if (a.tagLength !== undefined && Number(a.tagLength) !== 128) throw notSupported('A tag of other than 128 bits');
                const extra = a.additionalData === undefined ? new Uint8Array(0) : copy(a.additionalData);
                if (seal) return native('gcm-seal', m.bytes, iv, extra, data);
                const r = data.length < 16 ? null : native('gcm-open', m.bytes, iv, extra, data);
                if (r === null) throw fail('OperationError', 'The data could not be decrypted.');
                return r;
            }
            if (a.name === 'AES-CTR') {
                const counter = copy(a.counter), length = Number(a.length);
                if (counter.length !== 16 || !(length >= 1 && length <= 128)) throw fail('OperationError', 'The counter or its length is not valid.');
                return native('ctr', m.bytes, counter, length, data);
            }
            if (a.name === 'AES-CBC') {
                const iv = copy(a.iv);
                if (iv.length !== 16) throw fail('OperationError', 'The iv must have 16 bytes.');
                const r = native(seal ? 'cbc-encrypt' : 'cbc-decrypt', m.bytes, iv, data);
                if (r === null) throw fail('OperationError', 'The data could not be decrypted.');
                return r;
            }
            throw notSupported(`Encryption with ${a.name}`);
        };

        // deriveBits, and deriveKey on it.
        const derive = (algorithm, key, length, usage) => {
            const a = normalize(algorithm), m = keyFor(key, a.name, usage);
            const whole = () => {
                if (length === null || length === undefined || length % 8) throw fail('OperationError', 'The length must be a multiple of 8.');
            };
            if (a.name === 'PBKDF2') {
                whole();
                const iterations = Number(a.iterations);
                if (!(iterations >= 1)) throw fail('OperationError', 'The iterations must be at least 1.');
                return native('pbkdf2', hashOf(a.hash), m.bytes, copy(a.salt), iterations, length / 8);
            }
            if (a.name === 'HKDF') {
                whole();
                const hash = hashOf(a.hash);
                if (length > 255 * hashBits[hash]) throw fail('OperationError', 'The length is too large.');
                return native('hkdf', hash, m.bytes, copy(a.salt), copy(a.info), length / 8);
            }
            if (a.name === 'X25519') {
                const peer = a.public;
                if (!(peer instanceof CryptoKey) || peer.type !== 'public' || peer.algorithm.name !== 'X25519')
                    throw access('The public key is not a public key of X25519.');
                const shared = native('x25519', m.secret, material.get(peer).pub);
                if (shared === null) throw fail('OperationError', 'The shared secret is zero.');
                if (length === null || length === undefined) return shared;
                if (length > 256) throw fail('OperationError', 'The length is too large.');
                const r = new Uint8Array(shared, 0, Math.ceil(length / 8)).slice();
                if (length % 8) r[r.length - 1] &= 0xff << (8 - length % 8);
                return r.buffer;
            }
            throw notSupported(`Deriving with ${a.name}`);
        };
        const lengthOf = (algorithm) => {
            const a = normalize(algorithm);
            if (a.name === 'AES-GCM' || a.name === 'AES-CTR' || a.name === 'AES-CBC') return Number(a.length);
            if (a.name === 'HMAC') return a.length === undefined ? blockBits[hashOf(a.hash)] : Number(a.length);
            throw notSupported(`Deriving a key of ${a.name}`);
        };

        const later = (fn) => new Promise((resolve) => resolve(fn()));
        class SubtleCrypto {
            digest(algorithm, data) {
                return later(() => global.__digest(typeof algorithm === 'object' ? algorithm?.name : algorithm, data));
            }
            importKey(format, keyData, algorithm, extractable, usages) {
                return later(() => importKey(format, keyData, algorithm, extractable, usages));
            }
            exportKey(format, key) { return later(() => exportKey(format, key)); }
            generateKey(algorithm, extractable, usages) { return later(() => generateKey(algorithm, extractable, usages)); }
            sign(algorithm, key, data) { return later(() => sign(algorithm, key, data)); }
            verify(algorithm, key, signature, data) { return later(() => verify(algorithm, key, signature, data)); }
            encrypt(algorithm, key, data) { return later(() => cipher(algorithm, key, data, 'encrypt', true)); }
            decrypt(algorithm, key, data) { return later(() => cipher(algorithm, key, data, 'decrypt', false)); }
            deriveBits(algorithm, baseKey, length = null) { return later(() => derive(algorithm, baseKey, length, 'deriveBits')); }
            deriveKey(algorithm, baseKey, derivedKeyType, extractable, usages) {
                return later(() => importKey('raw', derive(algorithm, baseKey, lengthOf(derivedKeyType), 'deriveKey'), derivedKeyType,
                                             extractable, usages));
            }
            wrapKey(format, key, wrappingKey, wrapAlgorithm) {
                return later(() => {
                    const out = exportKey(format, key);
                    return cipher(wrapAlgorithm, wrappingKey, format === 'jwk' ? new TextEncoder().encode(JSON.stringify(out)) : out,
                                  'wrapKey', true);
                });
            }
            unwrapKey(format, wrappedKey, unwrappingKey, unwrapAlgorithm, unwrappedKeyAlgorithm, extractable, usages) {
                return later(() => {
                    const bytes = cipher(unwrapAlgorithm, unwrappingKey, wrappedKey, 'unwrapKey', false);
                    let data = bytes;
                    if (format === 'jwk') {
                        try {
                            data = JSON.parse(new TextDecoder().decode(bytes));
                        } catch {
                            throw dataError();
                        }
                    }
                    return importKey(format, data, unwrappedKeyAlgorithm, extractable, usages);
                });
            }
        }
        define('CryptoKey', CryptoKey);
        define('SubtleCrypto', SubtleCrypto);
        subtle = new SubtleCrypto();
    });
    Object.defineProperty(global.crypto, 'subtle', { get() { load(); return subtle; }, configurable: true, enumerable: true });
}

// ------------------------------------------------------------------------------------------------- geometry ---
// DOMPoint and DOMMatrix. A matrix is 16 numbers by column (m11 m12 m13 m14 m21 ...), as matrix3d() writes them: a
// point (x, y, z, w) goes to x' = m11 x + m21 y + m31 z + m41 w, and so on.
lazy(['DOMPointReadOnly', 'DOMPoint', 'DOMMatrixReadOnly', 'DOMMatrix', 'WebKitCSSMatrix'], () => {
    class DOMPointReadOnly {
        constructor(x = 0, y = 0, z = 0, w = 1) { this.__set(+x, +y, +z, +w); }
        __set(x, y, z, w) { hidden(this, '__p', [x, y, z, w]); }
        get x() { return this.__p[0]; }
        get y() { return this.__p[1]; }
        get z() { return this.__p[2]; }
        get w() { return this.__p[3]; }
        static fromPoint(p = {}) { return new this(p.x ?? 0, p.y ?? 0, p.z ?? 0, p.w ?? 1); }
        matrixTransform(matrix) { return DOMMatrixReadOnly.fromMatrix(matrix).transformPoint(this); }
        toJSON() { return { x: this.x, y: this.y, z: this.z, w: this.w }; }
    }
    class DOMPoint extends DOMPointReadOnly {
        get x() { return this.__p[0]; } set x(v) { this.__p[0] = +v; }
        get y() { return this.__p[1]; } set y(v) { this.__p[1] = +v; }
        get z() { return this.__p[2]; } set z(v) { this.__p[2] = +v; }
        get w() { return this.__p[3]; } set w(v) { this.__p[3] = +v; }
    }
    const identity = () => [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    // a × b: b applies first.
    const product = (a, b) => {
        const c = new Array(16);
        for (let j = 0; j < 4; ++j)
            for (let i = 0; i < 4; ++i)
                c[j * 4 + i] = a[i] * b[j * 4] + a[4 + i] * b[j * 4 + 1] + a[8 + i] * b[j * 4 + 2] + a[12 + i] * b[j * 4 + 3];
        return c;
    };
    const radians = (deg) => deg * Math.PI / 180;
    const rotation = (x, y, z, deg) => {
        // About the axis (x, y, z).
        const len = Math.hypot(x, y, z);
        if (!len) return identity();
        x /= len; y /= len; z /= len;
        const a = radians(deg), s = Math.sin(a), c = Math.cos(a), t = 1 - c;
        return [t * x * x + c, t * x * y + s * z, t * x * z - s * y, 0, t * x * y - s * z, t * y * y + c, t * y * z + s * x, 0,
            t * x * z + s * y, t * y * z - s * x, t * z * z + c, 0, 0, 0, 0, 1];
    };
    const translation = (x, y, z) => [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1];
    const scaling = (x, y, z) => [x, 0, 0, 0, 0, y, 0, 0, 0, 0, z, 0, 0, 0, 0, 1];
    const skewing = (ax, ay) => [1, Math.tan(radians(ay)), 0, 0, Math.tan(radians(ax)), 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    // A transform list as CSS writes it ("none", "matrix(1, 0, 0, 1, 10, 0)", "translateX(5px) rotate(45deg)").
    const parseTransform = (text) => {
        text = String(text).trim();
        let m = identity(), flat = true;
        if (text === '' || text === 'none') return [m, flat];
        const bad = () => { throw new DOMException(`Failed to parse '${text}'.`, 'SyntaxError'); };
        const angle = (a) => {
            const v = /^([-+]?[\d.]+(?:e[-+]?\d+)?)(deg|rad|grad|turn)?$/i.exec(a);
            if (!v || (!v[2] && +v[1] !== 0)) bad();
            const n = +v[1], u = (v[2] || 'deg').toLowerCase();
            return u === 'rad' ? n * 180 / Math.PI : u === 'grad' ? n * 0.9 : u === 'turn' ? n * 360 : n;
        };
        const length = (a) => {
            const v = /^([-+]?[\d.]+(?:e[-+]?\d+)?)(px)?$/i.exec(a);
            if (!v || (!v[2] && +v[1] !== 0)) bad();
            return +v[1];
        };
        const re = /\s*([a-zA-Z0-9]+)\(([^)]*)\)\s*/y;
        let at = 0;
        while (at < text.length) {
            re.lastIndex = at;
            const f = re.exec(text);
            if (!f) bad();
            at = re.lastIndex;
            const name = f[1].toLowerCase(), args = f[2].split(/\s*,\s*|\s+/).filter((a) => a !== '');
            const nums = () => args.map((a) => { const n = Number(a); if (Number.isNaN(n)) bad(); return n; });
            let t;
            switch (name) {
            case 'matrix': { const v = nums(); if (v.length !== 6) bad(); t = [v[0], v[1], 0, 0, v[2], v[3], 0, 0, 0, 0, 1, 0, v[4], v[5], 0, 1]; break; }
            case 'matrix3d': t = nums(); if (t.length !== 16) bad(); flat = false; break;
            case 'translate': t = translation(length(args[0] ?? bad()), args[1] ? length(args[1]) : 0, 0); break;
            case 'translatex': t = translation(length(args[0] ?? bad()), 0, 0); break;
            case 'translatey': t = translation(0, length(args[0] ?? bad()), 0); break;
            case 'translatez': t = translation(0, 0, length(args[0] ?? bad())); flat = false; break;
            case 'translate3d': if (args.length !== 3) bad(); t = translation(length(args[0]), length(args[1]), length(args[2])); flat = false; break;
            case 'scale': { const v = nums(); t = scaling(v[0] ?? bad(), v[1] ?? v[0], 1); break; }
            case 'scalex': t = scaling(nums()[0] ?? bad(), 1, 1); break;
            case 'scaley': t = scaling(1, nums()[0] ?? bad(), 1); break;
            case 'scalez': t = scaling(1, 1, nums()[0] ?? bad()); flat = false; break;
            case 'scale3d': { const v = nums(); if (v.length !== 3) bad(); t = scaling(v[0], v[1], v[2]); flat = false; break; }
            case 'rotate': case 'rotatez': t = rotation(0, 0, 1, angle(args[0] ?? bad())); break;
            case 'rotatex': t = rotation(1, 0, 0, angle(args[0] ?? bad())); flat = false; break;
            case 'rotatey': t = rotation(0, 1, 0, angle(args[0] ?? bad())); flat = false; break;
            case 'rotate3d': if (args.length !== 4) bad(); t = rotation(+args[0], +args[1], +args[2], angle(args[3])); flat = false; break;
            case 'skew': t = skewing(angle(args[0] ?? bad()), args[1] ? angle(args[1]) : 0); break;
            case 'skewx': t = skewing(angle(args[0] ?? bad()), 0); break;
            case 'skewy': t = skewing(0, angle(args[0] ?? bad())); break;
            case 'perspective': { const d = length(args[0] ?? bad()); t = identity(); if (d) t[11] = -1 / d; flat = false; break; }
            default: bad();
            }
            m = product(m, t);
        }
        return [m, flat];
    };
    const inverse = (m) => {
        const inv = new Array(16);
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
        const det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
        return det ? inv.map((v) => v / det) : null;
    };
    const matrixNames = ['m11', 'm12', 'm13', 'm14', 'm21', 'm22', 'm23', 'm24', 'm31', 'm32', 'm33', 'm34', 'm41', 'm42', 'm43', 'm44'];
    class DOMMatrixReadOnly {
        constructor(init = undefined) {
            let m = identity(), flat = true;
            if (typeof init === 'string') {
                [m, flat] = parseTransform(init);
            } else if (init !== undefined && init !== null) {
                const v = Array.from(init, Number);
                if (v.length === 6) m = [v[0], v[1], 0, 0, v[2], v[3], 0, 0, 0, 0, 1, 0, v[4], v[5], 0, 1];
                else if (v.length === 16) { m = v; flat = false; }
                else throw new TypeError('A DOMMatrix takes 6 or 16 numbers.');
            }
            hidden(this, '__m', m);
            hidden(this, '__2d', flat);
        }
        static fromMatrix(other = {}) {
            if (other instanceof DOMMatrixReadOnly) {
                const r = new this();
                r.__m = other.__m.slice();
                r.__2d = other.__2d;
                return r;
            }
            const g = (k, a, d) => other[k] ?? other[a] ?? d;
            const r = new this([g('m11', 'a', 1), g('m12', 'b', 0), g('m21', 'c', 0), g('m22', 'd', 1), g('m41', 'e', 0), g('m42', 'f', 0)]);
            if (other.is2D === false)
                for (const k of ['m13', 'm14', 'm23', 'm24', 'm31', 'm32', 'm33', 'm34', 'm43', 'm44'])
                    if (k in other) { r.__m[matrixNames.indexOf(k)] = +other[k]; r.__2d = false; }
            return r;
        }
        static fromFloat32Array(a) { return new this(a); }
        static fromFloat64Array(a) { return new this(a); }
        get a() { return this.__m[0]; } get b() { return this.__m[1]; } get c() { return this.__m[4]; }
        get d() { return this.__m[5]; } get e() { return this.__m[12]; } get f() { return this.__m[13]; }
        get is2D() { return this.__2d; }
        get isIdentity() { return this.__m.every((v, i) => v === (i % 5 === 0 ? 1 : 0)); }
        __copy() { return DOMMatrix.fromMatrix(this); }
        translate(tx = 0, ty = 0, tz = 0) { return this.__copy().translateSelf(tx, ty, tz); }
        scale(sx = 1, sy = sx, sz = 1, ox = 0, oy = 0, oz = 0) { return this.__copy().scaleSelf(sx, sy, sz, ox, oy, oz); }
        scale3d(s = 1, ox = 0, oy = 0, oz = 0) { return this.__copy().scale3dSelf(s, ox, oy, oz); }
        scaleNonUniform(sx = 1, sy = 1) { return this.__copy().scaleSelf(sx, sy, 1); }
        rotate(x = 0, y = undefined, z = undefined) { return this.__copy().rotateSelf(x, y, z); }
        rotateAxisAngle(x = 0, y = 0, z = 0, a = 0) { return this.__copy().rotateAxisAngleSelf(x, y, z, a); }
        rotateFromVector(x = 0, y = 0) { return this.__copy().rotateFromVectorSelf(x, y); }
        skewX(a = 0) { return this.__copy().skewXSelf(a); }
        skewY(a = 0) { return this.__copy().skewYSelf(a); }
        multiply(other) { return this.__copy().multiplySelf(other); }
        flipX() { return this.__copy().multiplySelf(new DOMMatrix([-1, 0, 0, 1, 0, 0])); }
        flipY() { return this.__copy().multiplySelf(new DOMMatrix([1, 0, 0, -1, 0, 0])); }
        inverse() { return this.__copy().invertSelf(); }
        transformPoint(p = {}) {
            const m = this.__m, x = p.x ?? 0, y = p.y ?? 0, z = p.z ?? 0, w = p.w ?? 1;
            return new DOMPoint(m[0] * x + m[4] * y + m[8] * z + m[12] * w, m[1] * x + m[5] * y + m[9] * z + m[13] * w,
                m[2] * x + m[6] * y + m[10] * z + m[14] * w, m[3] * x + m[7] * y + m[11] * z + m[15] * w);
        }
        toFloat32Array() { return new Float32Array(this.__m); }
        toFloat64Array() { return new Float64Array(this.__m); }
        toJSON() {
            const o = { a: this.a, b: this.b, c: this.c, d: this.d, e: this.e, f: this.f };
            matrixNames.forEach((k, i) => { o[k] = this.__m[i]; });
            o.is2D = this.is2D;
            o.isIdentity = this.isIdentity;
            return o;
        }
        toString() {
            const m = this.__m;
            return this.__2d ? `matrix(${[m[0], m[1], m[4], m[5], m[12], m[13]].join(', ')})` : `matrix3d(${m.join(', ')})`;
        }
    }
    matrixNames.forEach((k, i) => Object.defineProperty(DOMMatrixReadOnly.prototype, k, { get() { return this.__m[i]; }, configurable: true }));
    class DOMMatrix extends DOMMatrixReadOnly {
        multiplySelf(other) {
            const o = DOMMatrixReadOnly.fromMatrix(other);
            this.__m = product(this.__m, o.__m);
            this.__2d = this.__2d && o.__2d;
            return this;
        }
        preMultiplySelf(other) {
            const o = DOMMatrixReadOnly.fromMatrix(other);
            this.__m = product(o.__m, this.__m);
            this.__2d = this.__2d && o.__2d;
            return this;
        }
        translateSelf(tx = 0, ty = 0, tz = 0) {
            this.__m = product(this.__m, translation(+tx, +ty, +tz));
            this.__2d = this.__2d && !+tz;
            return this;
        }
        scaleSelf(sx = 1, sy = sx, sz = 1, ox = 0, oy = 0, oz = 0) {
            this.translateSelf(ox, oy, oz);
            this.__m = product(this.__m, scaling(+sx, +sy, +sz));
            this.__2d = this.__2d && +sz === 1;
            return this.translateSelf(-ox, -oy, -oz);
        }
        scale3dSelf(s = 1, ox = 0, oy = 0, oz = 0) { return this.scaleSelf(s, s, s, ox, oy, oz); }
        rotateSelf(x = 0, y = undefined, z = undefined) {
            if (y === undefined && z === undefined) { z = x; x = 0; y = 0; }
            x = +x; y = +(y ?? 0); z = +(z ?? 0);
            this.__m = product(product(product(this.__m, rotation(0, 0, 1, z)), rotation(0, 1, 0, y)), rotation(1, 0, 0, x));
            this.__2d = this.__2d && !x && !y;
            return this;
        }
        rotateAxisAngleSelf(x = 0, y = 0, z = 0, a = 0) {
            this.__m = product(this.__m, rotation(+x, +y, +z, +a));
            this.__2d = this.__2d && !+x && !+y;
            return this;
        }
        rotateFromVectorSelf(x = 0, y = 0) { return this.rotateSelf(x || y ? Math.atan2(y, x) * 180 / Math.PI : 0); }
        skewXSelf(a = 0) { this.__m = product(this.__m, skewing(+a, 0)); return this; }
        skewYSelf(a = 0) { this.__m = product(this.__m, skewing(0, +a)); return this; }
        invertSelf() {
            const inv = inverse(this.__m);
            if (!inv) { this.__m = this.__m.map(() => NaN); this.__2d = false; } else this.__m = inv;
            return this;
        }
        setMatrixValue(text) {
            [this.__m, this.__2d] = parseTransform(text);
            return this;
        }
    }
    ['a', 'b', 'c', 'd', 'e', 'f'].forEach((k, i) => {
        const at = [0, 1, 4, 5, 12, 13][i];
        Object.defineProperty(DOMMatrix.prototype, k, { get() { return this.__m[at]; }, set(v) { this.__m[at] = +v; }, configurable: true });
    });
    matrixNames.forEach((k, i) => Object.defineProperty(DOMMatrix.prototype, k, {
        get() { return this.__m[i]; },
        set(v) {
            this.__m[i] = +v;
            // A value off the 2D places, other than that of the identity there, makes the matrix 3D.
            if (![0, 1, 4, 5, 12, 13].includes(i) && +v !== (i === 10 || i === 15 ? 1 : 0)) this.__2d = false;
        },
        configurable: true,
    }));
    define('DOMPointReadOnly', DOMPointReadOnly);
    define('DOMPoint', DOMPoint);
    define('DOMMatrixReadOnly', DOMMatrixReadOnly);
    define('DOMMatrix', DOMMatrix);
    define('WebKitCSSMatrix', DOMMatrix);
});

// ------------------------------------------------------------------------------------------------ IndexedDB ---
// The databases of the origin live in the page; a committed change writes the database as text (__idbWrite) for the
// next runs. The transactions of a database run one after the other; each request runs in a task of its own, and a
// transaction commits when its task finds no request left (the handlers and their promises can add requests until then).
class DOMStringList extends Array {
    static get [Symbol.species]() { return Array; }
    item(i) { return this[i] ?? null; }
    contains(s) { return this.includes(String(s)); }
    get [Symbol.toStringTag]() { return 'DOMStringList'; }
}
define('DOMStringList', DOMStringList);
{
    const natives = { read: global.__idbRead, write: global.__idbWrite, names: global.__idbNames };
    const task = global.__task;
    for (const n of ['__idbRead', '__idbWrite', '__idbNames', '__task'])
        delete global[n];
    lazy(['IDBFactory', 'IDBDatabase', 'IDBTransaction', 'IDBRequest', 'IDBOpenDBRequest', 'IDBObjectStore',
          'IDBIndex', 'IDBCursor', 'IDBCursorWithValue', 'IDBKeyRange', 'IDBVersionChangeEvent', 'indexedDB'], () => {
        const key = {};
        const illegal = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
        const error = (name, message) => new DOMException(message, name);
        const names = (list) => DOMStringList.from([...list].sort());

        // Keys: numbers, dates, strings, binary and arrays of keys, in this order.
        const toKey = (v, seen) => {
            if (typeof v === 'number') return Number.isNaN(v) ? undefined : v;
            if (typeof v === 'string') return v;
            if (v instanceof Date) return Number.isNaN(v.getTime()) ? undefined : new Date(v.getTime());
            if (v instanceof ArrayBuffer) return v.slice(0);
            if (ArrayBuffer.isView(v)) return v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength);
            if (!Array.isArray(v)) return undefined;
            seen ??= new Set();
            if (seen.has(v)) return undefined;
            seen.add(v);
            const out = [];
            for (let i = 0; i < v.length; ++i) {
                const k = toKey(v[i], seen);
                if (k === undefined) return undefined;
                out.push(k);
            }
            seen.delete(v);
            return out;
        };
        const needKey = (v) => {
            const k = toKey(v);
            if (k === undefined) throw error('DataError', 'The parameter is not a valid key.');
            return k;
        };
        const rank = (k) => (typeof k === 'number' ? 0 : k instanceof Date ? 1 : typeof k === 'string' ? 2 : k instanceof ArrayBuffer ? 3 : 4);
        const cmp = (a, b) => {
            const ra = rank(a), rb = rank(b);
            if (ra !== rb) return ra < rb ? -1 : 1;
            if (ra === 1) { a = a.getTime(); b = b.getTime(); }
            if (ra <= 2) return a < b ? -1 : a > b ? 1 : 0;
            if (ra === 3) {
                const x = new Uint8Array(a), y = new Uint8Array(b);
                for (let i = 0; i < x.length && i < y.length; ++i)
                    if (x[i] !== y[i]) return x[i] < y[i] ? -1 : 1;
                return x.length < y.length ? -1 : x.length > y.length ? 1 : 0;
            }
            for (let i = 0; i < a.length && i < b.length; ++i) {
                const c = cmp(a[i], b[i]);
                if (c) return c;
            }
            return a.length < b.length ? -1 : a.length > b.length ? 1 : 0;
        };
        const outKey = (k) => (typeof k === 'object' ? structuredClone(k) : k);

        // Key paths: a string of names with dots ('' is the value), or an array of such strings.
        const validPath = (p) => typeof p === 'string' && (p === '' || p.split('.').every((s) => /^[\p{L}\p{Nl}$_][\p{L}\p{Nl}\p{Mn}\p{Mc}\p{Nd}\p{Pc}$_\u200c\u200d]*$/u.test(s)));
        const checkPath = (p) => {
            if (p === null || p === undefined) return null;
            if (Array.isArray(p) ? p.length && p.every((s) => validPath(String(s))) : validPath(String(p)))
                return Array.isArray(p) ? p.map(String) : String(p);
            throw error('SyntaxError', 'The keyPath argument contains an invalid key path.');
        };
        const evaluate = (value, path) => {
            if (Array.isArray(path)) {
                const out = [];
                for (const p of path) {
                    const k = toKey(evaluate(value, p));
                    if (k === undefined) return undefined;
                    out.push(k);
                }
                return out;
            }
            if (path === '') return value;
            let v = value;
            for (const name of path.split('.')) {
                if (typeof v === 'string' && name === 'length') v = v.length;
                else if (v !== null && typeof v === 'object' && (Object.hasOwn(v, name) || (Array.isArray(v) && name === 'length') ||
                         (v instanceof Blob && (name === 'size' || name === 'type')) || (v instanceof File && (name === 'name' || name === 'lastModified'))))
                    v = v[name];
                else return undefined;
            }
            return v;
        };
        // The keys of an index for a value: none, one, or each key of an array (multiEntry).
        const indexKeys = (index, value) => {
            const v = evaluate(value, index.keyPath);
            if (index.multiEntry && Array.isArray(v)) {
                const out = [];
                for (const x of v) {
                    const k = toKey(x);
                    if (k !== undefined && !out.some((o) => cmp(o, k) === 0)) out.push(k);
                }
                return out;
            }
            const k = toKey(v);
            return k === undefined ? [] : [k];
        };

        class IDBKeyRange {
            #lower; #upper; #lowerOpen; #upperOpen;
            constructor(k, lower, upper, lowerOpen, upperOpen) {
                illegal(k);
                this.#lower = lower; this.#upper = upper; this.#lowerOpen = !!lowerOpen; this.#upperOpen = !!upperOpen;
            }
            get lower() { return outKey(this.#lower); }
            get upper() { return outKey(this.#upper); }
            get lowerOpen() { return this.#lowerOpen; }
            get upperOpen() { return this.#upperOpen; }
            includes(k) {
                k = needKey(k);
                if (this.#lower !== undefined) { const c = cmp(k, this.#lower); if (c < 0 || (c === 0 && this.#lowerOpen)) return false; }
                if (this.#upper !== undefined) { const c = cmp(k, this.#upper); if (c > 0 || (c === 0 && this.#upperOpen)) return false; }
                return true;
            }
            static only(v) { v = needKey(v); return new IDBKeyRange(key, v, v, false, false); }
            static lowerBound(v, open) { return new IDBKeyRange(key, needKey(v), undefined, open, true); }
            static upperBound(v, open) { return new IDBKeyRange(key, undefined, needKey(v), true, open); }
            static bound(l, u, lo, uo) {
                l = needKey(l); u = needKey(u);
                const c = cmp(l, u);
                if (c > 0 || (c === 0 && (lo || uo))) throw error('DataError', 'The lower key is greater than the upper key.');
                return new IDBKeyRange(key, l, u, lo, uo);
            }
            get [Symbol.toStringTag]() { return 'IDBKeyRange'; }
        }
        define('IDBKeyRange', IDBKeyRange);
        // A query: a range, a key (a range of one), or nothing (all).
        const toRange = (q, required) => {
            if (q instanceof IDBKeyRange) return q;
            if (q === undefined || q === null) {
                if (required) throw error('DataError', 'No key or key range specified.');
                return null;
            }
            return IDBKeyRange.only(q);
        };
        const inRange = (range, k) => range === null || range.includes(k);
        // The first place in a sorted list whose key is not below `k` (or above it, with `after`).
        const place = (list, k, after) => {
            let lo = 0, hi = list.length;
            while (lo < hi) {
                const mid = (lo + hi) >> 1, c = cmp(list[mid].k, k);
                if (c < 0 || (after && c === 0)) lo = mid + 1;
                else hi = mid;
            }
            return lo;
        };
        // An index entry: (key, primary key) in order.
        const entryPlace = (list, k, pk, after) => {
            let lo = 0, hi = list.length;
            while (lo < hi) {
                const mid = (lo + hi) >> 1;
                let c = cmp(list[mid].k, k);
                if (c === 0) c = cmp(list[mid].pk, pk);
                if (c < 0 || (after && c === 0)) lo = mid + 1;
                else hi = mid;
            }
            return lo;
        };
        const firstIn = (list, range) => (range && range.lower !== undefined ? place(list, range.lower, range.lowerOpen) : 0);
        const endIn = (list, range) => (range && range.upper !== undefined ? place(list, range.upper, !range.upperOpen) : list.length);

        // The data of the databases of this page: name → { version, stores: Map(name → store) }. A store has its records
        // { k, v } in the order of their keys; an index has its entries { k, pk } in the order of (key, primary key).
        const databases = new Map();
        const newStore = (name, keyPath, autoIncrement) => ({ name, keyPath, autoIncrement, current: 1, records: [], indexes: new Map() });
        const addEntries = (store, index) => {
            for (const r of store.records)
                for (const k of indexKeys(index, r.v)) index.entries.splice(entryPlace(index.entries, k, r.k), 0, { k, pk: r.k });
        };
        const base64 = (buffer) => {
            const bytes = new Uint8Array(buffer);
            let s = '';
            for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
            return btoa(s);
        };
        const unbase64 = (text) => Uint8Array.from(atob(text), (c) => c.charCodeAt(0)).buffer;
        const load = (name) => {
            if (databases.has(name)) return databases.get(name);
            const text = natives.read(name);
            if (text === null) return undefined;
            const saved = JSON.parse(text);
            const data = decodeMessage(saved.j, saved.b.map(unbase64));
            const db = { version: data.version, stores: new Map() };
            for (const s of data.stores) {
                const store = newStore(s.name, s.keyPath, s.autoIncrement);
                store.current = s.current;
                store.records = s.records.map(([k, v]) => ({ k, v }));
                for (const i of s.indexes) {
                    const index = { ...i, entries: [] };
                    addEntries(store, index);
                    store.indexes.set(index.name, index);
                }
                db.stores.set(s.name, store);
            }
            databases.set(name, db);
            return db;
        };
        // A committed change writes its database a second later (the writes of many transactions go as one), or when the
        // page goes. A worker (no document) writes it after the task: the page and other workers read it from there.
        const saving = new Set();
        let saveTimer = 0;
        const flush = () => {
            clearTimeout(saveTimer);
            saveTimer = 0;
            for (const name of saving) write(name);
            saving.clear();
        };
        const save = (name) => {
            saving.add(name);
            if (!saveTimer) saveTimer = setTimeout(flush, Reflect.has(global, 'document') ? 1000 : 0);
        };
        addEventListener('pagehide', flush);
        const write = (name) => {
            const db = databases.get(name);
            if (!db) return;
            const stores = [...db.stores.values()].map((s) => ({
                name: s.name, keyPath: s.keyPath, autoIncrement: s.autoIncrement, current: s.current,
                indexes: [...s.indexes.values()].map(({ name, keyPath, unique, multiEntry }) => ({ name, keyPath, unique, multiEntry })),
                records: s.records.map((r) => [r.k, r.v]),
            }));
            const [json, buffers] = encodeMessage({ version: db.version, stores });
            natives.write(name, JSON.stringify({ j: json, b: buffers.map(base64) }));
        };
        // A copy of the stores of a transaction's scope (all of them for a version change) and their indexes, to go back
        // to when it aborts.
        const snapshot = (db, scope) => {
            const stores = new Map();
            for (const [n, s] of db.stores) {
                if (scope && !scope.includes(n)) continue;
                const indexes = new Map();
                for (const [m, i] of s.indexes) indexes.set(m, { ...i, entries: i.entries.slice() });
                stores.set(n, { ...s, records: s.records.slice(), indexes });
            }
            return { version: db.version, stores, all: !scope };
        };

        // Events: error and abort go on to the transaction and the database (their target stays the request or the
        // transaction).
        const fireUp = (targets, event) => {
            for (const t of targets) {
                if (event.cancelBubble) break;
                fireAt(t, event, targets[0]);
            }
        };

        class IDBVersionChangeEvent extends Event {
            #old; #new;
            constructor(type, init = {}) { super(type, init); this.#old = init.oldVersion ?? 0; this.#new = init.newVersion ?? null; }
            get oldVersion() { return this.#old; }
            get newVersion() { return this.#new; }
        }
        define('IDBVersionChangeEvent', IDBVersionChangeEvent);

        class IDBRequest extends EventTarget {
            constructor(k, source, transaction) {
                illegal(k);
                super();
                this.onsuccess = this.onerror = null;
                hidden(this, '__state', { source, transaction, done: false, result: undefined, error: null });
            }
            get result() {
                if (!this.__state.done) throw error('InvalidStateError', 'The request has not finished.');
                return this.__state.result;
            }
            get error() {
                if (!this.__state.done) throw error('InvalidStateError', 'The request has not finished.');
                return this.__state.error;
            }
            get source() { return this.__state.source; }
            get transaction() { return this.__state.transaction; }
            get readyState() { return this.__state.done ? 'done' : 'pending'; }
            get [Symbol.toStringTag]() { return 'IDBRequest'; }
        }
        class IDBOpenDBRequest extends IDBRequest {
            constructor(k) { super(k, null, null); this.onupgradeneeded = this.onblocked = null; }
            get [Symbol.toStringTag]() { return 'IDBOpenDBRequest'; }
        }
        define('IDBRequest', IDBRequest);
        define('IDBOpenDBRequest', IDBOpenDBRequest);
        const succeed = (request, result) => {
            Object.assign(request.__state, { done: true, result, error: null });
            fireAt(request, new Event('success'));
        };

        // The transactions, opens and deletions of each database name, in the order they run: each starts when the one
        // before it calls next().
        const running = new Map();
        const enqueue = (name, start) => {
            const list = running.get(name) ?? [];
            running.set(name, list);
            list.push(start);
            if (list.length === 1) task(start);
        };
        const next = (name) => {
            const list = running.get(name);
            list.shift();
            if (list.length) task(list[0]);
            else running.delete(name);
        };
        // One request of the transaction, or its end when none is left.
        const step = (tx) => {
            const t = tx.__t;
            if (t.state === 'finished') return;
            t.state = 'active';
            const r = t.requests.shift();
            if (!r) {
                t.state = 'finished';
                if (t.mode !== 'readonly') save(t.db.name);
                fireAt(tx, new Event('complete'));
                t.done?.(true);
                next(t.db.name);
                return;
            }
            let result;
            try {
                if (t.mode !== 'readonly' && !t.before) t.before = snapshot(t.data, t.scope);
                result = r.run();
            } catch (e) {
                Object.assign(r.request.__state, { done: true, result: undefined, error: e });
                const event = new Event('error', { bubbles: true, cancelable: true });
                fireUp([r.request, tx, t.db], event);
                if (!event.defaultPrevented && t.state !== 'finished') abort(tx, e);
                else task(() => step(tx));
                return;
            }
            if (r.cursor) {
                Object.assign(r.request.__state, { done: true, result: result ? r.cursor : null, error: null });
                fireAt(r.request, new Event('success'));
            } else {
                succeed(r.request, result);
            }
            task(() => step(tx));
        };
        const abort = (tx, reason) => {
            const t = tx.__t;
            t.state = 'finished';
            t.error = reason ?? null;
            if (t.before?.all) {
                t.data.stores = t.before.stores;
                t.data.version = t.before.version;
            } else if (t.before) {
                for (const [n, s] of t.before.stores) t.data.stores.set(n, s);
            }
            for (const r of t.requests.splice(0)) {
                Object.assign(r.request.__state, { done: true, result: undefined, error: error('AbortError', 'The transaction was aborted.') });
                fireUp([r.request, tx, t.db], new Event('error', { bubbles: true, cancelable: true }));
            }
            fireUp([tx, t.db], new Event('abort', { bubbles: true }));
            t.done?.(false);
            next(t.db.name);
        };
        // A request of a transaction: `run` gives its result or throws.
        const request = (tx, source, run, cursor) => {
            const t = tx.__t;
            if (t.state === 'finished' || t.committing)
                throw error('TransactionInactiveError', 'The transaction has finished.');
            const r = new IDBRequest(key, source, tx);
            t.requests.push({ request: r, run, cursor });
            return r;
        };
        const writable = (tx) => {
            if (tx.__t.mode === 'readonly') throw error('ReadOnlyError', 'The transaction is read-only.');
        };

        class IDBTransaction extends EventTarget {
            constructor(k, db, data, scope, mode, durability) {
                illegal(k);
                super();
                this.oncomplete = this.onerror = this.onabort = null;
                hidden(this, '__t', { db, data, scope, mode, durability, state: 'active', requests: [], stores: new Map(), error: null });
            }
            get db() { return this.__t.db; }
            get mode() { return this.__t.mode; }
            get durability() { return this.__t.durability; }
            get error() { return this.__t.error; }
            get objectStoreNames() { return names(this.__t.mode === 'versionchange' ? this.__t.data.stores.keys() : this.__t.scope); }
            objectStore(name) {
                const t = this.__t;
                if (t.state === 'finished') throw error('InvalidStateError', 'The transaction has finished.');
                name = String(name);
                const data = t.data.stores.get(name);
                if (!data || (t.mode !== 'versionchange' && !t.scope.includes(name)))
                    throw error('NotFoundError', 'The object store was not found.');
                if (!t.stores.has(name)) t.stores.set(name, new IDBObjectStore(key, this, name));
                return t.stores.get(name);
            }
            abort() {
                if (this.__t.state === 'finished') throw error('InvalidStateError', 'The transaction has finished.');
                abort(this, null);
            }
            commit() {
                if (this.__t.state === 'finished') throw error('InvalidStateError', 'The transaction has finished.');
                this.__t.committing = true;
            }
            get [Symbol.toStringTag]() { return 'IDBTransaction'; }
        }
        define('IDBTransaction', IDBTransaction);

        // The records of a store or the entries of an index, in a range and a direction: [list, first, end].
        class IDBObjectStore {
            constructor(k, tx, name) { illegal(k); hidden(this, '__s', { tx, name }); }
            get __data() {
                const data = this.__s.tx.__t.data.stores.get(this.__s.name);
                if (!data) throw error('InvalidStateError', 'The object store was deleted.');
                return data;
            }
            get name() { return this.__s.name; }
            get keyPath() { const p = this.__data.keyPath; return Array.isArray(p) ? p.slice() : p; }
            get autoIncrement() { return this.__data.autoIncrement; }
            get indexNames() { return names(this.__data.indexes.keys()); }
            get transaction() { return this.__s.tx; }
            put(value, k) { return this.__write(value, k, false); }
            add(value, k) { return this.__write(value, k, true); }
            __write(value, k, noOverwrite) {
                const tx = this.__s.tx;
                writable(tx);
                const store = this.__data;
                if (store.keyPath !== null && k !== undefined) throw error('DataError', 'The object store uses in-line keys and the key parameter was provided.');
                if (store.keyPath === null && !store.autoIncrement && k === undefined) throw error('DataError', 'The object store uses out-of-line keys and has no key generator and the key parameter was not provided.');
                if (k !== undefined) k = needKey(k);
                const clone = structuredClone(value);
                if (store.keyPath !== null) {
                    k = toKey(evaluate(clone, store.keyPath));
                    if (k === undefined && (!store.autoIncrement || evaluate(clone, store.keyPath) !== undefined))
                        throw error('DataError', 'Evaluating the object store\'s key path did not yield a value.');
                    if (k === undefined && (clone === null || typeof clone !== 'object'))
                        throw error('DataError', 'The key cannot go into a value that is not an object.');
                }
                return request(tx, this, () => {
                    const s = this.__data;
                    if (k === undefined) {
                        if (s.current > 2 ** 53) throw error('ConstraintError', 'The key generator has reached its maximum.');
                        k = s.current++;
                        if (s.keyPath !== null) {
                            // The new key goes into the value at the key path.
                            const parts = s.keyPath.split('.');
                            let o = clone;
                            for (const p of parts.slice(0, -1)) o = Object.hasOwn(o, p) ? o[p] : (o[p] = {});
                            o[parts[parts.length - 1]] = k;
                        }
                    } else if (s.autoIncrement && typeof k === 'number' && k >= s.current) {
                        s.current = Math.floor(Math.min(k, 2 ** 53)) + 1;
                    }
                    const at = place(s.records, k);
                    const exists = at < s.records.length && cmp(s.records[at].k, k) === 0;
                    if (exists && noOverwrite) throw error('ConstraintError', 'A record with the key already exists.');
                    const keys = [];
                    for (const index of s.indexes.values()) {
                        const ks = indexKeys(index, clone);
                        if (index.unique)
                            for (const ik of ks) {
                                const i = place(index.entries, ik);
                                if (i < index.entries.length && cmp(index.entries[i].k, ik) === 0 && cmp(index.entries[i].pk, k) !== 0)
                                    throw error('ConstraintError', `Unable to add a key to the index '${index.name}': at least one key does not satisfy the uniqueness requirements.`);
                            }
                        keys.push([index, ks]);
                    }
                    if (exists) removeEntries(s, s.records[at]);
                    s.records.splice(at, exists ? 1 : 0, { k, v: clone });
                    for (const [index, ks] of keys)
                        for (const ik of ks) index.entries.splice(entryPlace(index.entries, ik, k), 0, { k: ik, pk: k });
                    return outKey(k);
                });
            }
            get(q) { const range = toRange(q, true); return request(this.__s.tx, this, () => { const s = this.__data, i = firstIn(s.records, range); return i < endIn(s.records, range) ? structuredClone(s.records[i].v) : undefined; }); }
            getKey(q) { const range = toRange(q, true); return request(this.__s.tx, this, () => { const s = this.__data, i = firstIn(s.records, range); return i < endIn(s.records, range) ? outKey(s.records[i].k) : undefined; }); }
            getAll(q, count) { return this.__all(q, count, (r) => structuredClone(r.v)); }
            getAllKeys(q, count) { return this.__all(q, count, (r) => outKey(r.k)); }
            __all(q, count, map) {
                const range = toRange(q, false);
                count = count === undefined || count === 0 ? Infinity : count >>> 0;
                return request(this.__s.tx, this, () => {
                    const s = this.__data, end = endIn(s.records, range), out = [];
                    for (let i = firstIn(s.records, range); i < end && out.length < count; ++i) out.push(map(s.records[i]));
                    return out;
                });
            }
            count(q) { const range = toRange(q, false); return request(this.__s.tx, this, () => { const s = this.__data; return Math.max(0, endIn(s.records, range) - firstIn(s.records, range)); }); }
            delete(q) {
                writable(this.__s.tx);
                const range = toRange(q, true);
                return request(this.__s.tx, this, () => {
                    const s = this.__data, first = firstIn(s.records, range), end = endIn(s.records, range);
                    for (let i = first; i < end; ++i) removeEntries(s, s.records[i]);
                    if (end > first) s.records.splice(first, end - first);
                });
            }
            clear() {
                writable(this.__s.tx);
                return request(this.__s.tx, this, () => {
                    const s = this.__data;
                    s.records = [];
                    for (const index of s.indexes.values()) index.entries = [];
                });
            }
            openCursor(q, direction) { return openCursor(this, toRange(q, false), direction, true); }
            openKeyCursor(q, direction) { return openCursor(this, toRange(q, false), direction, false); }
            index(name) {
                if (this.__s.tx.__t.state === 'finished') throw error('InvalidStateError', 'The transaction has finished.');
                if (!this.__data.indexes.has(String(name))) throw error('NotFoundError', 'The index was not found.');
                return new IDBIndex(key, this, String(name));
            }
            createIndex(name, keyPath, options = {}) {
                const tx = this.__s.tx;
                if (tx.__t.mode !== 'versionchange') throw error('InvalidStateError', 'Indexes are made in a versionchange transaction.');
                name = String(name);
                const s = this.__data;
                if (s.indexes.has(name)) throw error('ConstraintError', `An index named '${name}' already exists.`);
                keyPath = checkPath(keyPath);
                if (keyPath === null) throw error('SyntaxError', 'The keyPath argument contains an invalid key path.');
                if (Array.isArray(keyPath) && options.multiEntry) throw error('InvalidAccessError', 'A multiEntry index cannot have an array key path.');
                if (!tx.__t.before) tx.__t.before = snapshot(tx.__t.data);
                const index = { name, keyPath, unique: !!options.unique, multiEntry: !!options.multiEntry, entries: [] };
                addEntries(s, index);
                s.indexes.set(name, index);
                if (index.unique && index.entries.some((e, i) => i && cmp(index.entries[i - 1].k, e.k) === 0))
                    task(() => { if (tx.__t.state !== 'finished') abort(tx, error('ConstraintError', 'The index cannot be unique: keys repeat.')); });
                return new IDBIndex(key, this, name);
            }
            deleteIndex(name) {
                const tx = this.__s.tx;
                if (tx.__t.mode !== 'versionchange') throw error('InvalidStateError', 'Indexes are deleted in a versionchange transaction.');
                if (!this.__data.indexes.has(String(name))) throw error('NotFoundError', 'The index was not found.');
                if (!tx.__t.before) tx.__t.before = snapshot(tx.__t.data);
                this.__data.indexes.delete(String(name));
            }
            get [Symbol.toStringTag]() { return 'IDBObjectStore'; }
        }
        define('IDBObjectStore', IDBObjectStore);
        const removeEntries = (s, record) => {
            for (const index of s.indexes.values())
                for (const ik of indexKeys(index, record.v)) {
                    const i = entryPlace(index.entries, ik, record.k);
                    if (i < index.entries.length && cmp(index.entries[i].k, ik) === 0 && cmp(index.entries[i].pk, record.k) === 0)
                        index.entries.splice(i, 1);
                }
        };

        class IDBIndex {
            constructor(k, store, name) { illegal(k); hidden(this, '__i', { store, name }); }
            get __data() {
                const data = this.__i.store.__data.indexes.get(this.__i.name);
                if (!data) throw error('InvalidStateError', 'The index was deleted.');
                return data;
            }
            get name() { return this.__i.name; }
            get objectStore() { return this.__i.store; }
            get keyPath() { const p = this.__data.keyPath; return Array.isArray(p) ? p.slice() : p; }
            get unique() { return this.__data.unique; }
            get multiEntry() { return this.__data.multiEntry; }
            __value(pk) { const s = this.__i.store.__data; return structuredClone(s.records[place(s.records, pk)].v); }
            get(q) { const range = toRange(q, true); return request(this.__i.store.__s.tx, this, () => { const e = this.__data.entries, i = firstIn(e, range); return i < endIn(e, range) ? this.__value(e[i].pk) : undefined; }); }
            getKey(q) { const range = toRange(q, true); return request(this.__i.store.__s.tx, this, () => { const e = this.__data.entries, i = firstIn(e, range); return i < endIn(e, range) ? outKey(e[i].pk) : undefined; }); }
            getAll(q, count) { return this.__all(q, count, (e) => this.__value(e.pk)); }
            getAllKeys(q, count) { return this.__all(q, count, (e) => outKey(e.pk)); }
            __all(q, count, map) {
                const range = toRange(q, false);
                count = count === undefined || count === 0 ? Infinity : count >>> 0;
                return request(this.__i.store.__s.tx, this, () => {
                    const e = this.__data.entries, end = endIn(e, range), out = [];
                    for (let i = firstIn(e, range); i < end && out.length < count; ++i) out.push(map(e[i]));
                    return out;
                });
            }
            count(q) { const range = toRange(q, false); return request(this.__i.store.__s.tx, this, () => { const e = this.__data.entries; return Math.max(0, endIn(e, range) - firstIn(e, range)); }); }
            openCursor(q, direction) { return openCursor(this, toRange(q, false), direction, true); }
            openKeyCursor(q, direction) { return openCursor(this, toRange(q, false), direction, false); }
            get [Symbol.toStringTag]() { return 'IDBIndex'; }
        }
        define('IDBIndex', IDBIndex);

        // A cursor goes from its position (key and primary key) to the next record in its range and direction.
        class IDBCursor {
            constructor(k, source, range, direction, request) {
                illegal(k);
                hidden(this, '__c', { source, range, direction, request, key: undefined, pk: undefined, value: undefined, got: false });
            }
            get source() { return this.__c.source; }
            get direction() { return this.__c.direction; }
            get key() { return outKey(this.__c.key); }
            get primaryKey() { return outKey(this.__c.pk); }
            get request() { return this.__c.request; }
            __again(run) {
                const c = this.__c;
                if (!c.got) throw error('InvalidStateError', 'The cursor is being iterated or has iterated past its end.');
                c.got = false;
                const tx = c.request.transaction, t = tx.__t;
                if (t.state === 'finished') throw error('TransactionInactiveError', 'The transaction has finished.');
                c.request.__state.done = false;
                t.requests.push({ request: c.request, run, cursor: this });
            }
            continue(k) {
                if (k !== undefined) {
                    k = needKey(k);
                    const c = cmp(k, this.__c.key);
                    if (this.__c.direction.startsWith('next') ? c <= 0 : c >= 0) throw error('DataError', 'The key is not after the position of the cursor.');
                }
                this.__again(() => move(this, k, undefined));
            }
            continuePrimaryKey(k, pk) {
                k = needKey(k); pk = needKey(pk);
                this.__again(() => move(this, k, pk));
            }
            advance(n) {
                n = Number(n);
                if (!(n >= 1)) throw new TypeError('The count must be at least 1.');
                this.__again(() => { for (let i = 0; i < n; ++i) if (!move(this)) return false; return true; });
            }
            update(value) {
                const c = this.__c, store = c.source instanceof IDBIndex ? c.source.objectStore : c.source;
                if (!c.got) throw error('InvalidStateError', 'The cursor is being iterated or has iterated past its end.');
                if (store.keyPath !== null) {
                    const k = toKey(evaluate(structuredClone(value), store.__data.keyPath));
                    if (k === undefined || cmp(k, c.pk) !== 0) throw error('DataError', 'The key of the value does not match the position of the cursor.');
                    return store.put(value);
                }
                return store.put(value, c.pk);
            }
            delete() {
                const c = this.__c, store = c.source instanceof IDBIndex ? c.source.objectStore : c.source;
                if (!c.got) throw error('InvalidStateError', 'The cursor is being iterated or has iterated past its end.');
                return store.delete(c.pk);
            }
            get [Symbol.toStringTag]() { return 'IDBCursor'; }
        }
        class IDBCursorWithValue extends IDBCursor {
            get value() { return this.__c.value; }
            get [Symbol.toStringTag]() { return 'IDBCursorWithValue'; }
        }
        define('IDBCursor', IDBCursor);
        define('IDBCursorWithValue', IDBCursorWithValue);
        // To the next position after the cursor's (at or after `k` and `pk` when given); false at the end.
        const move = (cursor, k, pk) => {
            const c = cursor.__c, isIndex = c.source instanceof IDBIndex;
            const list = isIndex ? c.source.__data.entries : c.source.__data.records;
            const forward = c.direction.startsWith('next'), unique = c.direction.endsWith('unique');
            const first = firstIn(list, c.range), end = endIn(list, c.range);
            const pkOf = (e) => (isIndex ? e.pk : e.k);
            let i;
            if (forward) {
                i = first;
                if (c.key !== undefined)
                    i = Math.max(i, isIndex && !unique ? entryPlace(list, c.key, c.pk, true) : place(list, c.key, true));
                if (k !== undefined) i = Math.max(i, pk !== undefined && isIndex ? entryPlace(list, k, pk, false) : place(list, k, false));
                if (i >= end) i = -1;
            } else {
                i = end - 1;
                if (c.key !== undefined)
                    i = Math.min(i, (isIndex && !unique ? entryPlace(list, c.key, c.pk, false) : place(list, c.key, false)) - 1);
                if (k !== undefined) i = Math.min(i, (pk !== undefined && isIndex ? entryPlace(list, k, pk, true) : place(list, k, true)) - 1);
                // prevunique: the first entry of its key.
                if (unique && i >= first) i = Math.max(first, place(list, list[i].k, false));
                if (i < first) i = -1;
            }
            if (i < 0) {
                Object.assign(c, { key: undefined, pk: undefined, value: undefined, got: false });
                return false;
            }
            const e = list[i];
            c.key = e.k;
            c.pk = pkOf(e);
            if (cursor instanceof IDBCursorWithValue) {
                const records = isIndex ? c.source.objectStore.__data.records : list;
                c.value = structuredClone(isIndex ? records[place(records, c.pk)].v : e.v);
            }
            c.got = true;
            return true;
        };
        const openCursor = (source, range, direction = 'next', withValue) => {
            if (!['next', 'nextunique', 'prev', 'prevunique'].includes(direction))
                throw new TypeError(`The provided value '${direction}' is not a valid enum value of type IDBCursorDirection.`);
            const tx = source instanceof IDBIndex ? source.objectStore.transaction : source.transaction;
            let cursor;
            const r = request(tx, source, () => move(cursor), true);
            cursor = new (withValue ? IDBCursorWithValue : IDBCursor)(key, source, range, direction, r);
            tx.__t.requests[tx.__t.requests.length - 1].cursor = cursor;
            return r;
        };

        class IDBDatabase extends EventTarget {
            constructor(k, name, data) {
                illegal(k);
                super();
                this.onabort = this.onclose = this.onerror = this.onversionchange = null;
                hidden(this, '__db', { name, data, closed: false, upgrade: null });
            }
            get name() { return this.__db.name; }
            get version() { return this.__db.data.version; }
            get objectStoreNames() { return names(this.__db.data.stores.keys()); }
            transaction(storeNames, mode = 'readonly', options = {}) {
                const d = this.__db;
                if (d.closed) throw error('InvalidStateError', 'The database connection is closing.');
                if (d.upgrade && d.upgrade.__t.state !== 'finished') throw error('InvalidStateError', 'A version change transaction is running.');
                if (!['readonly', 'readwrite'].includes(mode))
                    throw new TypeError(`The provided value '${mode}' is not a valid enum value of type IDBTransactionMode.`);
                const scope = [...new Set(typeof storeNames === 'string' ? [storeNames] : [...storeNames].map(String))];
                if (!scope.length) throw error('InvalidAccessError', 'The storeNames parameter was empty.');
                for (const n of scope)
                    if (!d.data.stores.has(n)) throw error('NotFoundError', 'One of the specified object stores was not found.');
                const tx = new IDBTransaction(key, this, d.data, scope, mode, options?.durability ?? 'default');
                enqueue(d.name, () => step(tx));
                return tx;
            }
            createObjectStore(name, options = {}) {
                const up = this.__db.upgrade;
                if (!up || up.__t.state === 'finished') throw error('InvalidStateError', 'Object stores are made in a versionchange transaction.');
                name = String(name);
                const data = this.__db.data;
                if (data.stores.has(name)) throw error('ConstraintError', `An object store named '${name}' already exists.`);
                const keyPath = checkPath(options?.keyPath);
                const autoIncrement = !!options?.autoIncrement;
                if (autoIncrement && (keyPath === '' || Array.isArray(keyPath)))
                    throw error('InvalidAccessError', 'An auto-increment store cannot have an empty or array key path.');
                if (!up.__t.before) up.__t.before = snapshot(data);
                data.stores.set(name, newStore(name, keyPath, autoIncrement));
                return up.objectStore(name);
            }
            deleteObjectStore(name) {
                const up = this.__db.upgrade;
                if (!up || up.__t.state === 'finished') throw error('InvalidStateError', 'Object stores are deleted in a versionchange transaction.');
                if (!this.__db.data.stores.has(String(name))) throw error('NotFoundError', 'The object store was not found.');
                if (!up.__t.before) up.__t.before = snapshot(this.__db.data);
                this.__db.data.stores.delete(String(name));
                up.__t.stores.delete(String(name));
            }
            close() {
                this.__db.closed = true;
                connections.delete(this);
            }
            get [Symbol.toStringTag]() { return 'IDBDatabase'; }
        }
        define('IDBDatabase', IDBDatabase);
        const connections = new Set();
        // Open connections hear of a new version (or of the deletion): they should close.
        const tellOthers = (name, oldVersion, newVersion) => {
            for (const db of [...connections])
                if (db.__db.name === name && !db.__db.closed)
                    fireAt(db, new IDBVersionChangeEvent('versionchange', { oldVersion, newVersion }));
        };

        const checkOrigin = () => {
            if (!natives.read) throw error('SecurityError', 'IndexedDB is not open to this document.');
        };
        class IDBFactory {
            constructor(k) { illegal(k); }
            open(name, version) {
                checkOrigin();
                if (arguments.length < 1) throw new TypeError("Failed to execute 'open' on 'IDBFactory': 1 argument required, but only 0 present.");
                name = String(name);
                if (version !== undefined) {
                    version = Number(version);
                    if (!Number.isInteger(version) || version < 1 || version > 2 ** 53 - 1) throw new TypeError('The version must be a positive integer.');
                }
                const r = new IDBOpenDBRequest(key);
                // The open waits for the transactions of the database before it; a version change runs in its place.
                enqueue(name, () => {
                    let data = load(name);
                    const fresh = !data;
                    if (fresh) data = { version: 0, stores: new Map() };
                    const newVersion = version ?? (fresh ? 1 : data.version);
                    if (newVersion < data.version) {
                        Object.assign(r.__state, { done: true, error: error('VersionError', `The requested version (${newVersion}) is less than the existing version (${data.version}).`) });
                        fireAt(r, new Event('error', { bubbles: true, cancelable: true }));
                        return next(name);
                    }
                    if (fresh) databases.set(name, data);
                    const db = new IDBDatabase(key, name, data);
                    connections.add(db);
                    if (newVersion === data.version) {
                        succeed(r, db);
                        return next(name);
                    }
                    const oldVersion = data.version;
                    tellOthers(name, oldVersion, newVersion);
                    const tx = new IDBTransaction(key, db, data, [], 'versionchange', 'default');
                    tx.__t.before = snapshot(data);
                    data.version = newVersion;
                    db.__db.upgrade = tx;
                    r.__state.transaction = tx;
                    tx.__t.done = (committed) => {
                        r.__state.transaction = null;
                        if (committed) {
                            save(name);
                            succeed(r, db);
                        } else {
                            if (fresh) databases.delete(name);
                            db.__db.closed = true;
                            connections.delete(db);
                            Object.assign(r.__state, { done: true, result: undefined, error: error('AbortError', 'The version change transaction was aborted.') });
                            fireAt(r, new Event('error', { bubbles: true, cancelable: true }));
                        }
                    };
                    Object.assign(r.__state, { done: true, result: db, error: null });
                    fireAt(r, new IDBVersionChangeEvent('upgradeneeded', { oldVersion, newVersion }));
                    task(() => step(tx));
                });
                return r;
            }
            deleteDatabase(name) {
                checkOrigin();
                name = String(name);
                const r = new IDBOpenDBRequest(key);
                enqueue(name, () => {
                    const data = load(name);
                    const oldVersion = data ? data.version : 0;
                    tellOthers(name, oldVersion, null);
                    for (const db of [...connections]) if (db.__db.name === name) { db.__db.closed = true; connections.delete(db); }
                    databases.delete(name);
                    saving.delete(name);
                    natives.write(name, null);
                    Object.assign(r.__state, { done: true, result: undefined, error: null });
                    fireAt(r, new IDBVersionChangeEvent('success', { oldVersion, newVersion: null }));
                    next(name);
                });
                return r;
            }
            databases() {
                checkOrigin();
                const out = new Map();
                for (const name of natives.names()) out.set(name, JSON.parse(natives.read(name)));
                return Promise.resolve([...new Set([...out.keys(), ...databases.keys()])].map((name) => {
                    const data = databases.get(name);
                    return { name, version: data ? data.version : decodeMessage(out.get(name).j, out.get(name).b.map(unbase64)).version };
                }).filter((d) => d.version > 0));
            }
            cmp(a, b) { return cmp(needKey(a), needKey(b)); }
            get [Symbol.toStringTag]() { return 'IDBFactory'; }
        }
        define('IDBFactory', IDBFactory);
        define('indexedDB', new IDBFactory(key));
    });
}

// ------------------------------------------------------------------------------------------------ WebAssembly ---
// libwasm's WebAssembly object (wasm::js), made at its first use.
{
    const make = global.__webAssembly;  // (none when the settings turn WebAssembly off)
    delete global.__webAssembly;
    if (make) lazy(['WebAssembly'], () => define('WebAssembly', make()));
}

// --------------------------------------------------------------------------------------------- DOM lists ---
// The lists of the DOM are arrays inside (their indexes are fast), but no arrays to scripts, as in the browsers:
// Array.isArray says false (scripts tell a list from an array so).
{
    const isArray = Array.isArray, protoOf = Object.getPrototypeOf;
    const lists = new Set([NodeList, HTMLCollection, CSSRuleList, StyleSheetList, FileList, PluginArray, MimeTypeArray, DOMStringList].map((C) => C.prototype));
    Array.isArray = { isArray(value) { return isArray(value) && !lists.has(protoOf(value)); } }.isArray;
}

// ------------------------------------------------------------------------------------ named access on window ---
// An element with an id is a property of the window, and so is an embed, form, img or object with a name: the
// standard's WindowProperties object, under Window.prototype, so the window's own properties and its interface's come
// first. A bare name finds them too.
{
    const named = new Set(['embed', 'form', 'img', 'object']);
    const lookup = (key) => {
        if (typeof key !== 'string' || key === '' || !global.document)
            return null;
        const byId = document.getElementById(key);
        if (byId)
            return byId;
        for (const e of document.getElementsByName(key))
            if (named.has(e.localName))
                return e;
        return null;
    };
    const windowProperties = new Proxy(Object.create(Object.getPrototypeOf(Window.prototype)), {
        get(target, key, receiver) {
            if (key in target)
                return Reflect.get(target, key, receiver);
            return lookup(key) ?? undefined;
        },
        has(target, key) { return key in target || lookup(key) !== null; },
    });
    Object.setPrototypeOf(Window.prototype, windowProperties);
}

// ------------------------------------------------------------------------------------------- interfaces ---
// The interfaces of the single objects: their members move to the prototype, so that pages can wrap them there
// (History.prototype.pushState) and test with instanceof.
{
    const iface = (name, instance, Parent) => {
        const Interface = { [name]: function () { throw new TypeError('Illegal constructor'); } }[name];
        const proto = Object.create(Parent ? Parent.prototype : Object.prototype);
        Object.defineProperty(proto, 'constructor', { value: Interface, writable: true, configurable: true });
        Object.defineProperty(proto, Symbol.toStringTag, { value: name, configurable: true });
        Object.defineProperty(Interface, 'prototype', { value: proto, writable: false });
        if (Parent) Object.setPrototypeOf(Interface, Parent);
        for (const key of Reflect.ownKeys(instance)) {
            const d = Object.getOwnPropertyDescriptor(instance, key);
            if (!d.configurable) continue;
            Object.defineProperty(proto, key, d);
            delete instance[key];
        }
        Object.setPrototypeOf(instance, proto);
        define(name, Interface);
    };
    iface('Clipboard', navigator.clipboard);
    iface('Navigator', navigator);
    iface('History', history);
    // performance is an event target: one with the same members takes its place.
    const target = new EventTarget();
    for (const key of Reflect.ownKeys(performance))
        Object.defineProperty(target, key, Object.getOwnPropertyDescriptor(performance, key));
    define('performance', target);
    iface('Performance', performance, EventTarget);
    iface('Screen', screen);
    iface('Crypto', crypto);
    iface('VisualViewport', visualViewport, EventTarget);
}

// What service_worker.js and shared_worker.js take from here.
if (global.__serviceWorkers)
    global.__serviceWorkers.tools = { hidden, define, fireAt, encodeMessage, toPort, messageFrom, decodeMessage };
if (global.__sharedWorkers)
    global.__sharedWorkers.tools = { define, fireAt, encodeMessage, toPort, messageFrom };

// Pages test for these before they use them; leave them out, so the test fails cleanly.
delete global.__localStorage;
delete global.__sessionStorage;
})(globalThis);
