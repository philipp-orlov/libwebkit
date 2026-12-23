// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Range and Selection (WEBKIT_WITH_SELECTION), in place of the small ones of the prelude, and the copy, cut and paste
// events. The page keeps the two points of the selection (page/selection.cpp); a Range keeps its own points, which do
// not follow the changes of the tree that other code makes. Runs once in each context, after the prelude.
(function (global) {
'use strict';
const native = global.__selection;
delete global.__selection;
const hidden = (object, name, value) =>
    Object.defineProperty(object, name, { value, writable: true, configurable: true, enumerable: false });
const define = (name, value) => hidden(global, name, value);

const isText = (n) => n.nodeType === 3 || n.nodeType === 8 || n.nodeType === 4 || n.nodeType === 7;
const lengthOf = (n) => isText(n) ? n.data.length : n.childNodes.length;
const indexOf = (n) => { let i = 0; while ((n = n.previousSibling)) ++i; return i; };
const rootOf = (n) => { while (n.parentNode) n = n.parentNode; return n; };
const after = (n, scope) => {  // the next node in tree order, not in n
    for (; n && n !== scope; n = n.parentNode) if (n.nextSibling) return n.nextSibling;
    return null;
};
/// -1, 0, 1: the order of two points in one tree.
const compare = (an, ao, bn, bo) => {
    if (an === bn) return ao < bo ? -1 : ao > bo ? 1 : 0;
    const child = (up, inner) => { while (inner.parentNode !== up) inner = inner.parentNode; return inner; };
    if (an.contains(bn)) return ao <= indexOf(child(an, bn)) ? -1 : 1;
    if (bn.contains(an)) return bo <= indexOf(child(bn, an)) ? 1 : -1;
    return an.compareDocumentPosition(bn) & 4 ? -1 : 1;
};

class AbstractRange {
    get startContainer() { return this.__s[0]; }
    get startOffset() { return this.__s[1]; }
    get endContainer() { return this.__e[0]; }
    get endOffset() { return this.__e[1]; }
    get collapsed() { return this.__s[0] === this.__e[0] && this.__s[1] === this.__e[1]; }
}
class StaticRange extends AbstractRange {
    constructor(init) {
        super();
        hidden(this, '__s', [init.startContainer, init.startOffset]);
        hidden(this, '__e', [init.endContainer, init.endOffset]);
    }
}
let current = null;  // the range that getRangeAt gave last: a change of it changes the selection
class Range extends AbstractRange {
    constructor() {
        super();
        hidden(this, '__s', [document, 0]);
        hidden(this, '__e', [document, 0]);
    }
    get commonAncestorContainer() {
        let n = this.startContainer;
        while (n && !n.contains(this.endContainer)) n = n.parentNode;
        return n;
    }
    #changed() { if (current === this) native.set(...this.__s, ...this.__e); }
    #point(node, offset) {
        if (!(node instanceof Node)) throw new TypeError("Failed to set a boundary of a 'Range': parameter 1 is not of type 'Node'.");
        offset = offset >>> 0;
        if (offset > lengthOf(node)) throw new DOMException(`There is no child at offset ${offset}.`, 'IndexSizeError');
        return [node, offset];
    }
    setStart(node, offset) {
        this.__s = this.#point(node, offset);
        if (rootOf(node) !== rootOf(this.__e[0]) || compare(...this.__s, ...this.__e) > 0) this.__e = [...this.__s];
        this.#changed();
    }
    setEnd(node, offset) {
        this.__e = this.#point(node, offset);
        if (rootOf(node) !== rootOf(this.__s[0]) || compare(...this.__s, ...this.__e) > 0) this.__s = [...this.__e];
        this.#changed();
    }
    #parent(node) {
        if (!node.parentNode) throw new DOMException('The node has no parent.', 'InvalidNodeTypeError');
        return node.parentNode;
    }
    setStartBefore(node) { this.setStart(this.#parent(node), indexOf(node)); }
    setStartAfter(node) { this.setStart(this.#parent(node), indexOf(node) + 1); }
    setEndBefore(node) { this.setEnd(this.#parent(node), indexOf(node)); }
    setEndAfter(node) { this.setEnd(this.#parent(node), indexOf(node) + 1); }
    selectNode(node) { this.setStartBefore(node); this.setEndAfter(node); }
    selectNodeContents(node) { this.setStart(node, 0); this.setEnd(node, lengthOf(node)); }
    collapse(toStart = false) {
        if (toStart) this.__e = [...this.__s]; else this.__s = [...this.__e];
        this.#changed();
    }
    cloneRange() { const r = new Range(); r.__s = [...this.__s]; r.__e = [...this.__e]; return r; }
    detach() {}
    compareBoundaryPoints(how, other) {
        const a = how === 0 || how === 3 ? this.__s : this.__e, b = how === 0 || how === 1 ? other.__s : other.__e;
        if (how > 3) throw new DOMException('The comparison method is not supported.', 'NotSupportedError');
        if (rootOf(a[0]) !== rootOf(b[0])) throw new DOMException('The two ranges are in different trees.', 'WrongDocumentError');
        return compare(...a, ...b);
    }
    comparePoint(node, offset) {
        return compare(node, offset, ...this.__s) < 0 ? -1 : compare(node, offset, ...this.__e) > 0 ? 1 : 0;
    }
    isPointInRange(node, offset) { return rootOf(node) === rootOf(this.__s[0]) && this.comparePoint(node, offset) === 0; }
    intersectsNode(node) {
        if (rootOf(node) !== rootOf(this.__s[0])) return false;
        const parent = node.parentNode;
        if (!parent) return true;
        const i = indexOf(node);
        return compare(parent, i, ...this.__e) < 0 && compare(parent, i + 1, ...this.__s) > 0;
    }
    createContextualFragment(html) {
        const t = document.createElement('template');
        t.innerHTML = html;
        const f = document.createDocumentFragment();
        while (t.content.firstChild) f.appendChild(document.adoptNode(t.content.firstChild));
        return f;
    }
    /// The contents: copied, and (move) taken out of the tree.
    #take(move, copy) {
        const out = document.createDocumentFragment();
        if (this.collapsed) return out;
        const [sn, so] = this.__s, [en, eo] = this.__e;
        if (sn === en && isText(sn)) {
            if (copy) { const c = sn.cloneNode(false); c.data = sn.data.slice(so, eo); out.appendChild(c); }
            if (move) { sn.deleteData(so, eo - so); this.__e = [sn, so]; this.#changed(); }
            return out;
        }
        const common = this.commonAncestorContainer;
        // The children of the common ancestor: whole ones, and those that hold a boundary (walked the same way).
        const walk = (parent, into, from, to) => {
            // from, to: a boundary in this parent (null: from its start, to its end).
            for (let n = parent.firstChild, i = 0, next; n; n = next, ++i) {
                next = n.nextSibling;
                const hasStart = from && n.contains(from[0]) && from[0] !== parent, hasEnd = to && n.contains(to[0]) && to[0] !== parent;
                if (from && !hasStart && compare(parent, i + 1, ...from) <= 0) continue;
                if (to && !hasEnd && compare(parent, i, ...to) >= 0) break;
                if (!hasStart && !hasEnd) {
                    if (copy) into.appendChild(n.cloneNode(true));
                    if (move) gone.push(n);
                    continue;
                }
                const shell = n.cloneNode(false);
                if (isText(n)) {
                    const a = hasStart ? from[1] : 0, b = hasEnd ? to[1] : n.data.length;
                    if (copy) { shell.data = n.data.slice(a, b); into.appendChild(shell); }
                    if (move) cuts.push([n, a, b - a]);
                } else {
                    if (copy) into.appendChild(shell);
                    walk(n, shell, hasStart ? from : null, hasEnd ? to : null);
                }
            }
        };
        const cuts = [], gone = [];
        walk(common, out, this.__s, this.__e);
        if (move) {
            // Where the range is after it: at the start, or between the two parts of the common ancestor.
            let at = this.__s;
            if (!sn.contains(en)) {
                let n = sn;
                while (n.parentNode !== common && n.parentNode) n = n.parentNode;
                if (sn !== common) at = [common, indexOf(n) + 1];
            }
            for (const [n, a, count] of cuts) n.deleteData(a, count);
            for (const n of gone) n.remove();
            this.__s = [...at];
            this.__e = [...at];
            this.#changed();
        }
        return out;
    }
    cloneContents() { return this.#take(false, true); }
    extractContents() { return this.#take(true, true); }
    deleteContents() { this.#take(true, false); }
    insertNode(node) {
        const [c, o] = this.__s, collapsed = this.collapsed;
        const last = node.nodeType === 11 ? node.lastChild : node;
        if (isText(c)) {
            if (!c.parentNode) throw new DOMException('The text has no parent.', 'HierarchyRequestError');
            const end = this.__e[0] === c ? this.__e[1] - o : -1;
            const rest = c.splitText(o);
            c.parentNode.insertBefore(node, rest);
            if (end >= 0) this.__e = [rest, end];
        } else {
            const count = node.nodeType === 11 ? node.childNodes.length : 1;
            c.insertBefore(node, c.childNodes[o] || null);
            if (this.__e[0] === c) this.__e = [c, Math.min(this.__e[1] + count, c.childNodes.length)];
        }
        if (collapsed && last) this.__e = [last.parentNode, indexOf(last) + 1];
        this.#changed();
    }
    surroundContents(parent) {
        const contents = this.extractContents();
        parent.replaceChildren();
        this.insertNode(parent);
        parent.appendChild(contents);
        this.selectNode(parent);
    }
    getClientRects() {
        const out = [];
        if (this.collapsed) {
            const r = native.caretRect(...this.__s);
            return r && isText(this.__s[0]) ? [new DOMRect(r.x, r.y, 0, r.height)] : [];
        }
        const [sn, so] = this.__s, [en, eo] = this.__e;
        const stop = isText(en) ? after(en) : en.childNodes[eo] || after(en);
        let n = isText(sn) ? sn : sn.childNodes[so] || after(sn);
        let whole = null;
        while (n && n !== stop) {
            if (n.nodeType === 3) {
                if (!whole || !whole.contains(n) || n.parentNode !== whole)
                    out.push(...native.rects(n, n === sn ? so : 0, n === en ? eo : n.data.length));
                else
                    out.push(...native.rects(n, 0, n.data.length));
            } else if (n.nodeType === 1 && !n.contains(en) && !(whole && whole.contains(n))) {
                out.push(...n.getClientRects());
                whole = n;
            }
            n = n.firstChild || after(n);
        }
        return out;
    }
    getBoundingClientRect() {
        let rects = this.getClientRects();
        const solid = rects.filter((r) => r.width > 0 && r.height > 0);
        if (solid.length) rects = solid;
        if (!rects.length) return new DOMRect();
        const left = Math.min(...rects.map((r) => r.left)), top = Math.min(...rects.map((r) => r.top));
        return new DOMRect(left, top, Math.max(...rects.map((r) => r.right)) - left, Math.max(...rects.map((r) => r.bottom)) - top);
    }
    toString() {
        const [sn, so] = this.__s, [en, eo] = this.__e;
        if (sn === en && isText(sn)) return sn.data.slice(so, eo);
        let out = '';
        const stop = isText(en) ? after(en) : en.childNodes[eo] || after(en);
        for (let n = isText(sn) ? sn : sn.childNodes[so] || after(sn); n && n !== stop; n = n.firstChild || after(n))
            if (n.nodeType === 3) out += n.data.slice(n === sn ? so : 0, n === en ? eo : undefined);
        return out;
    }
}
for (const [name, value] of [['START_TO_START', 0], ['START_TO_END', 1], ['END_TO_END', 2], ['END_TO_START', 3]]) {
    Range[name] = value;
    Range.prototype[name] = value;
}
define('AbstractRange', AbstractRange);
define('StaticRange', StaticRange);
define('Range', Range);
hidden(Document.prototype, 'createRange', function createRange() { return new Range(); });

const makeRange = (sn, so, en, eo) => {
    const r = new Range();
    r.__s = [sn, so];
    r.__e = [en, eo];
    return r;
};
class Selection {
    constructor() { throw new TypeError('Illegal constructor'); }
    get rangeCount() { return native.get() ? 1 : 0; }
    get anchorNode() { return native.get()?.[0] ?? null; }
    get anchorOffset() { return native.get()?.[1] ?? 0; }
    get focusNode() { return native.get()?.[2] ?? null; }
    get focusOffset() { return native.get()?.[3] ?? 0; }
    get baseNode() { return this.anchorNode; }
    get baseOffset() { return this.anchorOffset; }
    get extentNode() { return this.focusNode; }
    get extentOffset() { return this.focusOffset; }
    get isCollapsed() { const p = native.get(); return !p || (p[0] === p[2] && p[1] === p[3]); }
    get type() { return !native.get() ? 'None' : this.isCollapsed ? 'Caret' : 'Range'; }
    get direction() {
        const p = native.get();
        const order = p ? compare(...p) : 0;
        return order === 0 ? 'none' : order < 0 ? 'forward' : 'backward';
    }
    getRangeAt(i) {
        const p = native.get();
        if (i !== 0 || !p) throw new DOMException(`${i} is not a valid index.`, 'IndexSizeError');
        const [an, ao, fn, fo] = p, ordered = compare(...p) <= 0;
        const [sn, so, en, eo] = ordered ? [an, ao, fn, fo] : [fn, fo, an, ao];
        if (!current || current.__s[0] !== sn || current.__s[1] !== so || current.__e[0] !== en || current.__e[1] !== eo)
            current = makeRange(sn, so, en, eo);
        return current;
    }
    addRange(range) {
        if (native.get() || rootOf(range.startContainer) !== document) return;
        native.set(...range.__s, ...range.__e);
        current = range;
    }
    removeRange(range) {
        if (range !== current) throw new DOMException('The range is not in the selection.', 'NotFoundError');
        this.removeAllRanges();
    }
    removeAllRanges() { current = null; native.set(null, 0, null, 0); }
    empty() { this.removeAllRanges(); }
    collapse(node, offset = 0) {
        if (!node) return this.removeAllRanges();
        this.setBaseAndExtent(node, offset, node, offset);
    }
    setPosition(node, offset) { this.collapse(node, offset); }
    collapseToStart() { const r = this.getRangeAt(0); this.collapse(r.startContainer, r.startOffset); }
    collapseToEnd() { const r = this.getRangeAt(0); this.collapse(r.endContainer, r.endOffset); }
    extend(node, offset = 0) {
        const p = native.get();
        if (!p) throw new DOMException('The selection has no range.', 'InvalidStateError');
        this.setBaseAndExtent(p[0], p[1], node, offset);
    }
    setBaseAndExtent(an, ao, fn, fo) {
        for (const [n, o] of [[an, ao], [fn, fo]])
            if (o > lengthOf(n)) throw new DOMException(`There is no child at offset ${o}.`, 'IndexSizeError');
        current = null;
        native.set(an, ao, fn, fo);
    }
    selectAllChildren(node) { this.setBaseAndExtent(node, 0, node, lengthOf(node)); }
    modify(alter, direction, unit) {
        const p = native.get();
        if (!p) return;
        const units = { character: 0, word: 1, lineboundary: 2, line: 3, documentboundary: 4, sentence: 1, paragraph: 3, paragraphboundary: 2 };
        const to = native.move(p[2], p[3], units[unit] ?? 0, direction === 'forward' || direction === 'right');
        if (alter === 'extend') native.extend(p[0], p[1], ...to, unit === 'line');
        else native.extend(...to, ...to, unit === 'line');
    }
    containsNode(node, partly = false) {
        if (!native.get() || !document.contains(node)) return false;
        const r = this.getRangeAt(0);
        if (partly) return r.intersectsNode(node);
        const parent = node.parentNode, i = indexOf(node);
        return !!parent && compare(parent, i, ...r.__s) >= 0 && compare(parent, i + 1, ...r.__e) <= 0;
    }
    deleteFromDocument() { if (native.get()) this.getRangeAt(0).deleteContents(); }
    toString() { return native.text(); }
}
Object.defineProperty(Selection.prototype, Symbol.toStringTag, { value: 'Selection', configurable: true });
Object.defineProperty(Range.prototype, Symbol.toStringTag, { value: 'Range', configurable: true });
const selection = Object.create(Selection.prototype);
define('Selection', Selection);
define('getSelection', () => selection);
hidden(Document.prototype, 'caretRangeFromPoint', function caretRangeFromPoint(x, y) {
    const p = native.caretFromPoint(x, y);
    return p ? makeRange(...p, ...p) : null;
});
hidden(Document.prototype, 'caretPositionFromPoint', function caretPositionFromPoint(x, y) {
    const p = native.caretFromPoint(x, y);
    return p ? { offsetNode: p[0], offset: p[1], getClientRect: () => native.caretRect(...p) } : null;
});

// ------------------------------------------------------------------------------------- copy, cut and paste ---
// An event that the browser makes: trusted, with members of its own.
const trusted = (event, members) => {
    for (const [name, value] of Object.entries({ isTrusted: true, ...members }))
        Object.defineProperty(event, name, { value, configurable: true });
    return event;
};
/// The event of a clipboard command. What it does: the text for the clipboard, or null when no listener canceled it.
const clipboardEvent = (type, target, text) => {
    const data = new DataTransfer();
    if (type === 'paste') data.setData('text/plain', text);
    const event = trusted(new ClipboardEvent(type, { bubbles: true, cancelable: true, composed: true }), { clipboardData: data });
    if (target.dispatchEvent(event)) return null;
    return data.getData('text/plain');
};
native.setClipboardEvent(clipboardEvent);
hidden(global, '__editing', { native, compare, indexOf, lengthOf, isText, after, trusted, makeRange, selection });
})(globalThis);
