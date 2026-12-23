// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Rich text (WEBKIT_WITH_EDITING): what the keys and document.execCommand do to the content of an editing host. Each
// change sends beforeinput, which can cancel it, and input. Undo keeps the changes of the tree that the commands made;
// a change that a script made after them ends the list, as its places are not valid any more.
(function (global) {
'use strict';
const { native, compare, indexOf, lengthOf, isText, after, trusted, makeRange, selection } = global.__editing;
const hidden = (object, name, value) =>
    Object.defineProperty(object, name, { value, writable: true, configurable: true, enumerable: false });

const blocks = new Set(('address article aside blockquote center dd details div dl dt fieldset figcaption figure footer form h1 h2 h3 h4 h5 h6 ' +
    'header hr li main nav ol p pre section table tbody td tfoot th thead tr ul').split(' '));
const isBlock = (n) => n.nodeType === 1 && blocks.has(n.localName);
const isHeading = (n) => /^h[1-6]$/.test(n.localName);
const isList = (n) => !!n && (n.localName === 'ul' || n.localName === 'ol');
const isVoid = (n) => n.nodeType === 1 && ['br', 'img', 'hr', 'input', 'video', 'audio', 'canvas', 'iframe', 'svg'].includes(n.localName);
const make = (name) => document.createElement(name);
/// The nearest block around the node in the host; the host when there is none.
const blockOf = (node, host) => {
    let n = node;
    while (n !== host && !isBlock(n)) n = n.parentNode;
    return n;
};
const closest = (node, host, test) => {
    for (let n = node; n && n !== host; n = n.parentNode) if (n.nodeType === 1 && test(n)) return n;
    return null;
};
const isEmpty = (block) => !block.textContent.replace(/[\u200b\n\t ]/g, '') && !block.querySelector('img,hr,input,video,audio,canvas,iframe,svg,table');
const keepOpen = (block) => {  // an empty block has a <br>: else it has no line for the caret
    if (isEmpty(block) && !block.querySelector('br')) block.appendChild(make('br'));
};
const inlineStyle = (element) => getComputedStyle(element);
const collapses = (node) => !/pre|break-spaces/.test(inlineStyle(node.nodeType === 1 ? node : node.parentNode).whiteSpace);

let separator = 'div', withCss = false;
let typing = null;  // the styles that a command set at a caret: they are for the next text there

// ------------------------------------------------------------------------------------------------- the range ---
const state = () => {
    const p = native.get();
    if (!p) return null;
    const host = native.host(p[2]);
    if (!host || !host.contains(p[0])) return null;
    const ordered = compare(...p) <= 0;
    return { host, range: ordered ? makeRange(...p) : makeRange(p[2], p[3], p[0], p[1]) };
};
const caret = (node, offset) => native.set(node, offset, node, offset);
const caretAtEnd = (node) => {
    while (node.lastChild && !isVoid(node.lastChild)) node = node.lastChild;
    if (isText(node)) return caret(node, node.data.length);
    const last = node.lastChild;
    caret(node, last && last.localName === 'br' ? indexOf(last) : node.childNodes.length);
};
const caretAtStart = (node) => {
    while (node.firstChild && !isVoid(node.firstChild)) node = node.firstChild;
    caret(node, 0);
};

// ---------------------------------------------------------------------------------------------------- undo ---
const undoList = [], redoList = [];
let tracker = null, trackedHost = null, lastKind = '', lastTime = 0;
const track = (host) => {
    if (trackedHost === host) {
        // Changes that no command made.
        if (tracker.takeRecords().length) undoList.length = redoList.length = 0;
        return;
    }
    tracker?.disconnect();
    undoList.length = redoList.length = 0;
    trackedHost = host;
    tracker = new MutationObserver(() => { undoList.length = redoList.length = 0; });
    tracker.observe(host, { childList: true, subtree: true, attributes: true, attributeOldValue: true, characterData: true, characterDataOldValue: true });
};
const take = () => tracker.takeRecords().map((r) => r.type === 'childList'
    ? { target: r.target, added: [...r.addedNodes], removed: [...r.removedNodes], next: r.nextSibling, previous: r.previousSibling }
    : r.type === 'attributes' ? { target: r.target, name: r.attributeName, value: r.oldValue } : { target: r.target, value: r.oldValue });
/// Takes the changes back; gives the changes that this made.
const revert = (step) => {
    for (const r of [...step.records].reverse()) {
        if (r.added) {
            for (const n of r.added) if (n.parentNode === r.target) n.remove();
            const before = r.next && r.next.parentNode === r.target ? r.next
                : r.previous && r.previous.parentNode === r.target ? r.previous.nextSibling : r.previous ? null : r.target.firstChild;
            for (const n of r.removed) r.target.insertBefore(n, before);
        } else if (r.name !== undefined) {
            if (r.value === null) r.target.removeAttribute(r.name); else r.target.setAttribute(r.name, r.value);
        } else {
            r.target.data = r.value;
        }
    }
    const back = { records: take(), before: step.after, after: step.before };
    if (step.before) native.set(...step.before);
    return back;
};

// ----------------------------------------------------------------------------------------- the changes of text ---
const event = (type, inputType, data, range) => trusted(new InputEvent(type,
    { bubbles: true, cancelable: type === 'beforeinput', composed: true, inputType, data: data ?? undefined }), {
    dataTransfer: null,
    getTargetRanges: () => range && type === 'beforeinput' ? [new StaticRange(range)] : [],
});
/// Runs `change` as one step of undo, with its events. False when a listener canceled it.
const command = (inputType, data, change, range) => {
    let s = state();
    if (!s) return false;
    if (!s.host.dispatchEvent(event('beforeinput', inputType, data, range || s.range))) return true;
    s = state();
    if (!s) return true;
    track(s.host);
    const before = native.get();
    change(s);
    const records = take();
    if (records.length) {
        const now = Date.now(), last = undoList[undoList.length - 1];
        // (Text that the user types without a pause is one step.)
        if (last && inputType === 'insertText' && lastKind === inputType && now - lastTime < 1000 && data !== ' ')
            last.records.push(...records), last.after = native.get();
        else
            undoList.push({ records, before, after: native.get() });
        if (undoList.length > 200) undoList.shift();
        redoList.length = 0;
        lastKind = inputType;
        lastTime = now;
        s.host.dispatchEvent(event('input', inputType, data));
    }
    native.reveal();
    return true;
};

/// Spaces that would collapse become no-break spaces, and those that need not be, become spaces again.
const fixSpaces = (text, at) => {
    if (!text || text.nodeType !== 3 || !collapses(text)) return;
    const d = text.data;
    let from = at, to = at;
    while (from > 0 && /[ \u00a0]/.test(d[from - 1])) --from;
    while (to < d.length && /[ \u00a0]/.test(d[to])) ++to;
    if (from === to) return;
    const run = [];
    for (let i = from; i < to; ++i) {
        const edge = (i === 0 && !text.previousSibling) || (i === d.length - 1);
        run.push(edge || run[run.length - 1] === ' ' ? '\u00a0' : ' ');
    }
    // (Two spaces: the first one is the no-break space, so that the line can end after it.)
    const next = run.join('');
    if (next !== d.slice(from, to)) {
        text.replaceData(from, to - from, next);
        caret(text, at);
    }
};

/// Takes the range out; the blocks at its two ends become one. The caret is where it was.
const remove = (host, range) => {
    if (range.collapsed) return;
    const [sn, so, en] = [range.startContainer, range.startOffset, range.endContainer];
    const first = blockOf(sn, host), last = blockOf(en, host);
    range.deleteContents();
    let node = host.contains(sn) ? sn : range.startContainer, offset = node === sn ? Math.min(so, lengthOf(sn)) : range.startOffset;
    if (first !== last && host.contains(last) && last !== host && !last.contains(first)) {
        const into = host.contains(first) ? first : null;
        if (into && !into.contains(last)) {
            while (into !== host && into.lastChild && into.lastChild.localName === 'br') into.lastChild.remove();
            if (into === host) {
                // (Lines of the host itself: the content of the block goes before it.)
                while (last.firstChild) last.parentNode.insertBefore(last.firstChild, last);
            } else {
                while (last.firstChild && !isBlock(last.firstChild)) into.appendChild(last.firstChild);
            }
            let gone = last;
            while (gone !== host && !gone.firstChild) { const up = gone.parentNode; gone.remove(); gone = up; }
        }
    }
    // Empty elements that the change left.
    while (node !== host && !isBlock(node) && lengthOf(node) === 0 && !isVoid(node)) {
        const up = node.parentNode;
        offset = indexOf(node);
        node.remove();
        node = up;
    }
    keepOpen(blockOf(node, host));
    caret(node, Math.min(offset, lengthOf(node)));
    if (isText(node)) fixSpaces(node, offset);
};
const clear = (s) => {
    remove(s.host, s.range);
    return state() || s;
};
/// A <br> that only held the line open goes when content comes.
const dropHolder = (block) => {
    const br = isEmpty(block) && block.querySelectorAll('br').length === 1 ? block.querySelector('br') : null;
    if (br && !br.nextSibling) {
        const parent = br.parentNode, i = indexOf(br);
        br.remove();
        caret(parent, i);
    }
};
/// The text node and the offset where text goes, made when there is none.
const textAt = (s) => {
    let [node, offset] = [s.range.startContainer, s.range.startOffset];
    if (isText(node)) return [node, offset];
    const before = node.childNodes[offset - 1], next = node.childNodes[offset];
    if (before && before.nodeType === 3) return [before, before.data.length];
    if (next && next.nodeType === 3) return [next, 0];
    const t = document.createTextNode('');
    node.insertBefore(t, next || null);
    return [t, 0];
};
const insertText = (s, text) => {
    if (!s.range.collapsed) s = clear(s);
    const block = blockOf(s.range.startContainer, s.host);
    dropHolder(block);
    s = state();
    if (typing) {
        const styles = typing;
        typing = null;
        const t = document.createTextNode(text);
        s.range.insertNode(t);
        native.set(t, 0, t, text.length);
        for (const [name, value] of styles) formatText(state(), name, value);
        caret(t, t.data.length);
        fixSpaces(t, t.data.length);
        return;
    }
    const [node, offset] = textAt(s);
    node.insertData(offset, text);
    caret(node, offset + text.length);
    if (collapses(node)) {
        // (Each end of the new text, and the spaces in it.)
        if (/ {2}/.test(text)) node.replaceData(offset, text.length, text.replace(/ {2}/g, '\u00a0 '));
        fixSpaces(node, offset);
        caret(node, offset + text.length);
        fixSpaces(node, offset + text.length);
        if (offset + text.length + 1 <= node.data.length) fixSpaces(node, offset + text.length);
    }
};

// -------------------------------------------------------------------------------------------- paragraphs, lines ---
/// The caret's line gets a block of its own when it is right in the host (or in a cell).
const ownBlock = (s) => {
    const block = blockOf(s.range.startContainer, s.host);
    if (block !== s.host && !['td', 'th'].includes(block.localName)) return block;
    const { startContainer: n, startOffset: o } = s.range;
    let child = n === block ? block.childNodes[o] || block.lastChild : n;
    while (child && child.parentNode !== block) child = child.parentNode;
    let from = child, to = child;
    if (child && (isBlock(child) || child.localName === 'br') && n === block && o > 0) from = to = child.previousSibling && !isBlock(child.previousSibling) ? child.previousSibling : child;
    while (from && from.previousSibling && !isBlock(from.previousSibling) && from.previousSibling.localName !== 'br') from = from.previousSibling;
    while (to && to.localName !== 'br' && to.nextSibling && !isBlock(to.nextSibling)) to = to.nextSibling;
    const box = make(separator);
    block.insertBefore(box, from || null);
    for (let x = from, next; x && !isBlock(x); x = next) {
        next = x === to ? null : x.nextSibling;
        box.appendChild(x);
    }
    if (n === block) caretAtEnd(box); else caret(n, o);
    keepOpen(box);
    return box;
};
const insertParagraph = (s) => {
    if (!s.range.collapsed) s = clear(s);
    let block = ownBlock(s);
    s = state();
    const item = closest(block, s.host, (n) => n.localName === 'li');
    if (item && isEmpty(item)) return outdent(s, item);
    if (item && block !== item && block.parentNode === item && isEmpty(block)) block = item;
    else if (item && !['p', 'div', 'pre'].includes(block.localName)) block = item;
    const { startContainer: n, startOffset: o } = s.range;
    const rest = makeRange(n, o, block, block.childNodes.length).extractContents();
    let next = block.cloneNode(false);
    next.removeAttribute('id');
    next.appendChild(rest);
    if (isHeading(block) && isEmpty(next)) {
        const plain = make(separator === 'br' ? 'div' : separator);
        while (next.firstChild) plain.appendChild(next.firstChild);
        next = plain;
    }
    block.after(next);
    for (const b of [block, next]) {
        // (An inline element with nothing in it stays only in the new line, for its style.)
        keepOpen(b);
    }
    caretAtStart(next);
};
const insertLineBreak = (s) => {
    if (!s.range.collapsed) s = clear(s);
    const br = make('br');
    s.range.insertNode(br);
    // A <br> at the end of a block shows no new line: it needs a second one.
    const block = blockOf(br, s.host);
    let n = after(br, block);
    while (n && block.contains(n) && isText(n) && !n.data) n = after(n, block);
    if (!n || !block.contains(n) || n === block || isBlock(n)) br.after(make('br'));
    caret(br.parentNode, indexOf(br) + 1);
};
const erase = (s, unit, forward) => {
    if (s.range.collapsed) {
        const { startContainer: n, startOffset: o } = s.range;
        const [to, at] = native.move(n, o, unit, forward);
        const block = blockOf(n, s.host), list = closest(block, s.host, (x) => x.localName === 'li');
        if (!s.host.contains(to) || (to === n && at === o) || (!forward && list && blockOf(to, s.host) !== block && unit !== 2)) {
            // At the start: the item leaves its list, else the block becomes a plain one.
            if (!forward && list && !native.move(n, o, 2, false).some((x, i) => x !== [n, o][i])) {
                const previous = list.previousElementSibling;
                if (!previous) return outdent(s, list);
            } else if (to === n && at === o) {
                return;
            }
        }
        s.range = forward ? makeRange(n, o, to, at) : makeRange(to, at, n, o);
    }
    remove(s.host, s.range);
};

// ------------------------------------------------------------------------------------------------ text styles ---
const fontSizes = ['', 'x-small', 'small', 'medium', 'large', 'x-large', 'xx-large', 'xxx-large'];
const decorated = (line) => (n) => (inlineStyle(n).textDecorationLine || inlineStyle(n).textDecoration || '').includes(line);
const styles = {
    bold: { tag: 'b', tags: ['b', 'strong'], css: ['font-weight', 'bold', 'normal'], on: (n) => parseInt(inlineStyle(n).fontWeight) >= 600 || inlineStyle(n).fontWeight === 'bold' },
    italic: { tag: 'i', tags: ['i', 'em'], css: ['font-style', 'italic', 'normal'], on: (n) => inlineStyle(n).fontStyle === 'italic' },
    underline: { tag: 'u', tags: ['u', 'ins'], css: ['text-decoration', 'underline', 'none'], up: decorated('underline') },
    strikethrough: { tag: 'strike', tags: ['s', 'strike', 'del'], css: ['text-decoration', 'line-through', 'none'], up: decorated('line-through') },
    subscript: { tag: 'sub', tags: ['sub'], up: (n) => n.localName === 'sub' },
    superscript: { tag: 'sup', tags: ['sup'], up: (n) => n.localName === 'sup' },
    forecolor: { css: ['color'] },
    backcolor: { css: ['background-color'] },
    fontname: { css: ['font-family'] },
    fontsize: { css: ['font-size'] },
};
const hasStyle = (name, node, host) => {
    const d = styles[name], element = node.nodeType === 1 ? node : node.parentNode;
    if (d.on) return d.on(element);
    for (let n = element; n; n = n.parentNode) {
        if (n.nodeType === 1 && d.up(n)) return true;
        if (n === host) break;
    }
    return false;
};
/// The text nodes of the range: those at its ends are split.
const textsIn = (host, range) => {
    let { startContainer: sn, startOffset: so, endContainer: en, endOffset: eo } = range;
    if (en.nodeType === 3 && eo > 0 && eo < en.data.length) en.splitText(eo);
    if (sn.nodeType === 3 && so > 0 && so < sn.data.length) {
        const rest = sn.splitText(so);
        if (en === sn) { en = rest; eo -= so; }
        sn = rest;
        so = 0;
    }
    const out = [];
    const r = makeRange(sn, so, en, eo);
    for (let n = r.commonAncestorContainer; n && (n === r.commonAncestorContainer || r.commonAncestorContainer.contains(n)); n = n.firstChild || after(n, r.commonAncestorContainer)) {
        if (n.nodeType !== 3 || !n.data) continue;
        const a = n === sn && so >= n.data.length, b = n === en && eo === 0;
        if (!a && !b && r.intersectsNode(n) && (n.data.trim() || collapses(n) === false || !isBlock(n.parentNode) || n.data.includes('\u00a0') || n.data === ' ')) out.push(n);
    }
    return out;
};
/// `element` ends around the node: the parts before and after it get copies of it.
const isolate = (element, node) => {
    for (const forward of [false, true]) {
        const part = element.cloneNode(false);
        let n = node;
        const pieces = [];
        while (n !== element) {
            const siblings = [];
            for (let x = forward ? n.nextSibling : n.previousSibling; x; x = forward ? x.nextSibling : x.previousSibling) siblings.push(x);
            pieces.push([n.parentNode, forward ? siblings : siblings.reverse()]);
            n = n.parentNode;
        }
        let inner = null;
        for (const [parent, siblings] of pieces) {
            const shell = parent === element ? part : parent.cloneNode(false);
            if (inner && forward) shell.appendChild(inner);
            for (const x of siblings) shell.appendChild(x);
            if (inner && !forward) shell.appendChild(inner);
            inner = shell.firstChild ? shell : null;
        }
        if (part.firstChild) forward ? element.after(part) : element.before(part);
    }
};
const unwrap = (element) => { while (element.firstChild) element.before(element.firstChild); element.remove(); };
const wrapText = (text, name, value) => {
    const d = styles[name];
    let box;
    if (d.tag && (!withCss || !d.css)) {
        box = make(d.tag);
    } else {
        // (A span that has only this text takes the style too.)
        const parent = text.parentNode;
        if (parent.localName === 'span' && parent.childNodes.length === 1 && !native.host(parent).isSameNode(parent)) {
            parent.style.setProperty(d.css[0], value);
            return;
        }
        box = make('span');
        box.style.setProperty(d.css[0], value);
    }
    text.before(box);
    box.appendChild(text);
    // Next to an equal element: one element.
    const p = box.previousSibling;
    if (p && p.nodeType === 1 && p.cloneNode(false).isEqualNode(box.cloneNode(false))) {
        while (box.firstChild) p.appendChild(box.firstChild);
        box.remove();
    }
};
const dropStyle = (text, name, host) => {
    const d = styles[name];
    for (let n = text.parentNode, up; n && n !== host && !isBlock(n); n = up) {
        up = n.parentNode;
        const tag = d.tags && d.tags.includes(n.localName);
        const css = d.css && n.style && n.style.getPropertyValue(d.css[0]);
        if (!tag && !css) continue;
        isolate(n, text);
        if (css) n.style.removeProperty(d.css[0]);
        if (tag || (n.localName === 'span' && !n.getAttribute('style') && n.attributes.length <= 1)) unwrap(n);
    }
};
/// `value`: null takes the style away.
const formatText = (s, name, value) => {
    const texts = textsIn(s.host, s.range);
    if (!texts.length) return;
    for (const t of texts) {
        dropStyle(t, name, s.host);
        if (value !== null) {
            if (!styles[name].tag || !hasStyle(name, t, s.host)) wrapText(t, name, value);
        } else if (styles[name].tag && styles[name].css && hasStyle(name, t, s.host)) {
            // (The style of a block or of a style sheet.)
            const box = make('span');
            box.style.setProperty(styles[name].css[0], styles[name].css[2]);
            t.before(box);
            box.appendChild(t);
        }
    }
    const first = texts[0], last = texts[texts.length - 1];
    native.set(first, 0, last, last.data.length);
};
const isOn = (name) => {
    const s = state();
    if (!s) return false;
    if (s.range.collapsed) {
        const set = typing && typing.get(name);
        return set !== undefined && set !== null ? true : typing && typing.has(name) ? false : hasStyle(name, s.range.startContainer, s.host);
    }
    let any = false;
    for (let n = s.range.startContainer; n && s.host.contains(n); n = n.firstChild || after(n, s.host)) {
        if (n.nodeType === 3 && n.data.trim() && s.range.intersectsNode(n) && !(n === s.range.startContainer && s.range.startOffset >= n.data.length) &&
            !(n === s.range.endContainer && s.range.endOffset === 0)) {
            if (!hasStyle(name, n, s.host)) return false;
            any = true;
        }
        if (n === s.range.endContainer && !n.firstChild) break;
        if (compare(n, 0, s.range.endContainer, s.range.endOffset) > 0) break;
    }
    return any;
};

// ------------------------------------------------------------------------------------------------ blocks, lists ---
/// The blocks of the range, without those that only hold other blocks.
const blocksIn = (s) => {
    ownBlock(s);
    s = state();
    const out = [];
    const add = (n) => { const b = blockOf(n, s.host); if (b !== s.host && !out.includes(b)) out.push(b); };
    add(s.range.startContainer);
    const { endContainer: en } = s.range;
    for (let n = s.range.startContainer; n && s.host.contains(n); n = n.firstChild || after(n, s.host)) {
        if (compare(n, 0, en, s.range.endOffset) > 0) break;
        if ((n.nodeType === 3 && n.data.trim()) || isVoid(n)) {
            if (blockOf(n, s.host) === s.host) {
                const r = native.get();
                caret(n.nodeType === 3 ? n : n.parentNode, n.nodeType === 3 ? 0 : indexOf(n));
                add(ownBlock(state()));
                native.set(...r);
            } else {
                add(n);
            }
        }
    }
    return out;
};
/// Runs `change` with the selection kept on its nodes.
const keeping = (change) => {
    const p = native.get();
    change();
    if (p[0].isConnected && p[2].isConnected) native.set(...p);
};
const rename = (block, name) => {
    const next = make(name);
    for (const a of [...block.attributes]) next.setAttribute(a.name, a.value);
    while (block.firstChild) next.appendChild(block.firstChild);
    block.replaceWith(next);
    return next;
};
const outdent = (s, item) => {
    const list = item.parentNode, outer = isList(list.parentNode) ? list.parentNode : list.parentNode.localName === 'li' ? list.parentNode : null;
    keeping(() => {
        const rest = list.cloneNode(false);
        while (item.nextSibling) rest.appendChild(item.nextSibling);
        if (outer) {
            (outer.localName === 'li' ? outer : list).after(item);
            if (rest.querySelector('li')) item.appendChild(rest);
        } else {
            list.after(item);
            if (rest.querySelector('li')) item.after(rest);
            const plain = [...item.childNodes].some(isBlock);
            if (plain) unwrap(item); else keepOpen(rename(item, separator));
        }
        if (!list.querySelector('li')) list.remove();
    });
    const now = native.get();
    if (!now || !s.host.contains(now[0]) || !native.host(now[0])) caretAtStart(s.host);
};
const toggleList = (s, name) => {
    const all = blocksIn(s);
    const items = all.map((b) => closest(b, s.host, (n) => n.localName === 'li'));
    s = state();
    if (items.length && items.every((i) => i && i.parentNode.localName === name)) {
        for (const i of new Set(items)) outdent(s, i);
        return;
    }
    keeping(() => {
        let list = null;
        all.forEach((block, i) => {
            if (items[i]) {
                if (items[i].parentNode.localName !== name) rename(items[i].parentNode, name);
                return;
            }
            const before = block.previousElementSibling;
            if (!list) list = before && before.localName === name && before === block.previousSibling ? before : null;
            if (!list || (list !== before)) { list = make(name); block.before(list); }
            const item = make('li');
            if (['p', 'div'].includes(block.localName)) while (block.firstChild) item.appendChild(block.firstChild);
            else { block.after(item); item.appendChild(block); }
            list.appendChild(item);
            if (block.parentNode && block.parentNode !== item) block.remove();
        });
    });
};
const indent = (s) => {
    const all = blocksIn(s);
    keeping(() => {
        for (const block of all) {
            const item = closest(block, s.host, (n) => n.localName === 'li');
            if (item) {
                const before = item.previousElementSibling;
                if (!before) continue;
                let inner = [...before.children].find((c) => c.localName === item.parentNode.localName);
                if (!inner) before.appendChild(inner = item.parentNode.cloneNode(false));
                inner.appendChild(item);
            } else {
                const quote = make('blockquote');
                quote.setAttribute('style', 'margin: 0 0 0 40px; border: none; padding: 0px;');
                block.before(quote);
                quote.appendChild(block);
            }
        }
    });
};
const outdentAll = (s) => {
    for (const block of blocksIn(s)) {
        const item = closest(block, s.host, (n) => n.localName === 'li');
        const quote = closest(block, s.host, (n) => n.localName === 'blockquote');
        if (item) {
            outdent(state(), item);
        } else if (quote) {
            keeping(() => {
                while (quote.contains(block) && block.parentNode !== quote) unwrap(block.parentNode);
                isolate(quote, block);
                unwrap(quote);
            });
        }
    }
};
const insertHtml = (s, html) => {
    if (!s.range.collapsed) s = clear(s);
    const fragment = s.range.createContextualFragment(html);
    const last = fragment.lastChild;
    if (!last) return;
    let block = blockOf(s.range.startContainer, s.host);
    if ([...fragment.childNodes].some(isBlock) && block !== s.host && !['td', 'th', 'li'].includes(block.localName)) {
        // Blocks do not go into a paragraph: it ends before them.
        const { startContainer: n, startOffset: o } = s.range;
        const next = block.cloneNode(false);
        next.appendChild(makeRange(n, o, block, block.childNodes.length).extractContents());
        block.after(next);
        next.before(fragment);
        for (const b of [block, next]) if (isEmpty(b)) b.remove();
    } else {
        dropHolder(block);
        state().range.insertNode(fragment);
    }
    if (isVoid(last) || last.nodeType !== 1) isText(last) ? caret(last, last.data.length) : caret(last.parentNode, indexOf(last) + 1);
    else caretAtEnd(last);
};
/// Plain text: each line gets a block of its own.
const insertLines = (s, text) => {
    const lines = text.replace(/\r\n?/g, '\n').split('\n');
    lines.forEach((line, i) => {
        if (i) insertParagraph(state());
        if (line) insertText(state(), collapses(state().range.startContainer) ? line.replace(/\t/g, '\u00a0\u00a0 \u00a0') : line);
    });
};

// ---------------------------------------------------------------------------------------------- the commands ---
const inputTypes = {
    bold: 'formatBold', italic: 'formatItalic', underline: 'formatUnderline', strikethrough: 'formatStrikeThrough', subscript: 'formatSubscript',
    superscript: 'formatSuperscript', forecolor: 'formatFontColor', backcolor: 'formatBackColor', fontname: 'formatFontName', fontsize: '',
};
const format = (name, value) => {
    const s = state();
    if (!s) return false;
    if (s.range.collapsed) {
        typing = typing || new Map();
        typing.set(name, value);
        return true;
    }
    return command(inputTypes[name], null, (now) => formatText(now, name, value));
};
const toggle = (name) => {
    const on = isOn(name);
    return format(name, on ? null : (styles[name].css || [])[1] ?? '');
};
const align = (value) => (v, s) => { for (const b of blocksIn(s)) b.style.textAlign = value; };

/// name: [inputType, what the command does with (value, state)].
const changes = {
    inserttext: ['insertText', (v, s) => insertText(s, v)],
    insertparagraph: ['insertParagraph', (v, s) => insertParagraph(s)],
    insertlinebreak: ['insertLineBreak', (v, s) => insertLineBreak(s)],
    delete: ['deleteContentBackward', (v, s) => erase(s, 0, false)],
    forwarddelete: ['deleteContentForward', (v, s) => erase(s, 0, true)],
    inserthtml: ['insertFromPaste', (v, s) => insertHtml(s, v)],
    insertimage: ['', (v, s) => { const i = make('img'); i.src = v; insertHtml(s, i.outerHTML); }],
    inserthorizontalrule: ['insertHorizontalRule', (v, s) => insertHtml(s, '<hr>')],
    insertorderedlist: ['insertOrderedList', (v, s) => toggleList(s, 'ol')],
    insertunorderedlist: ['insertUnorderedList', (v, s) => toggleList(s, 'ul')],
    indent: ['formatIndent', (v, s) => indent(s)],
    outdent: ['formatOutdent', (v, s) => outdentAll(s)],
    justifyleft: ['formatJustifyLeft', align('left')],
    justifycenter: ['formatJustifyCenter', align('center')],
    justifyright: ['formatJustifyRight', align('right')],
    justifyfull: ['formatJustifyFull', align('justify')],
    formatblock: ['', (v, s) => {
        const name = String(v).replace(/[<>\s]/g, '').toLowerCase();
        if (blocks.has(name)) { const all = blocksIn(s); keeping(() => { for (const b of all) if (b.localName !== 'li') rename(b, name); else { const inner = make(name); while (b.firstChild) inner.appendChild(b.firstChild); b.appendChild(inner); } }); }
    }],
    createlink: ['insertLink', (v, s) => {
        if (s.range.collapsed) return;
        const texts = textsIn(s.host, s.range);
        for (const t of texts) {
            const old = closest(t, s.host, (n) => n.localName === 'a');
            if (old) { isolate(old, t); unwrap(old); }
            const before = t.previousSibling;
            if (before && before.localName === 'a' && before.__new) { before.appendChild(t); continue; }
            const a = make('a');
            a.setAttribute('href', v);
            hidden(a, '__new', true);
            t.before(a);
            a.appendChild(t);
        }
        for (const t of texts) delete t.parentNode.__new;
        if (texts.length) native.set(texts[0], 0, texts[texts.length - 1], texts[texts.length - 1].data.length);
    }],
    unlink: ['', (v, s) => {
        const own = closest(s.range.startContainer, s.host, (n) => n.localName === 'a');
        keeping(() => {
            if (s.range.collapsed) { if (own) unwrap(own); return; }
            for (const a of [...s.host.querySelectorAll('a')]) if (s.range.intersectsNode(a)) unwrap(a);
        });
    }],
    removeformat: ['formatRemove', (v, s) => {
        const texts = textsIn(s.host, s.range);
        for (const t of texts) {
            for (const name of Object.keys(styles)) dropStyle(t, name, s.host);
            for (let n; (n = closest(t.parentNode, s.host, (x) => ['font', 'span', 'code', 'big', 'small', 'mark'].includes(x.localName)));) { isolate(n, t); unwrap(n); }
        }
        if (texts.length) native.set(texts[0], 0, texts[texts.length - 1], texts[texts.length - 1].data.length);
    }],
};
const step = (from, to, inputType) => {
    const s = state();
    if (!s) return false;
    track(s.host);
    if (!from.length || !s.host.dispatchEvent(event('beforeinput', inputType, null))) return false;
    to.push(revert(from.pop()));
    lastKind = '';
    s.host.dispatchEvent(event('input', inputType, null));
    native.reveal();
    return true;
};
const enabled = (name) => {
    if (name === 'copy' || name === 'cut') return !selection.isCollapsed;
    if (name === 'selectall' || name === 'stylewithcss' || name === 'defaultparagraphseparator') return true;
    const s = state();
    return !!s && (name === 'undo' ? undoList.length > 0 && trackedHost === s.host : name === 'redo' ? redoList.length > 0 && trackedHost === s.host : true);
};
const aliases = { hilitecolor: 'backcolor' };
const known = (name) => {
    name = String(name).toLowerCase();
    return aliases[name] || name;
};
const supported = (name) => name in styles || name in changes ||
    ['undo', 'redo', 'selectall', 'copy', 'cut', 'stylewithcss', 'defaultparagraphseparator'].includes(name);
const styleValue = { forecolor: 'color', backcolor: 'backgroundColor', fontname: 'fontFamily', fontsize: 'fontSize' };

const nativeCommand = Document.prototype.execCommand;
let running = false;
const execute = (name, value) => {
    if (name === 'copy' || name === 'cut') return nativeCommand.call(document, name);
    if (name === 'stylewithcss') { withCss = String(value) === 'true' || value === true; return true; }
    if (name === 'defaultparagraphseparator') { if (['div', 'p'].includes(String(value))) separator = String(value); return true; }
    if (name === 'selectall') {
        const scope = state()?.host || document.body;
        native.set(scope, 0, scope, scope.childNodes.length);
        return true;
    }
    if (!enabled(name)) return false;
    if (name === 'undo') return step(undoList, redoList, 'historyUndo');
    if (name === 'redo') return step(redoList, undoList, 'historyRedo');
    if (styles[name]) {
        if (styles[name].tag) return toggle(name);
        value = String(value);
        if (name === 'fontsize') value = fontSizes[Math.min(7, Math.max(1, parseInt(value) || 3))];
        else if (/color$/.test(name) && /^([0-9a-f]{3}|[0-9a-f]{6})$/i.test(value)) value = '#' + value;
        return format(name, value);
    }
    const [inputType, change] = changes[name];
    if (['createlink', 'insertimage'].includes(name) && !value) return false;
    typing = name === 'inserttext' ? typing : null;
    return command(inputType, name === 'inserttext' ? String(value) : null, (s) => change(value ?? '', s));
};
hidden(Document.prototype, 'execCommand', function execCommand(name, ui, value) {
    name = known(name);
    // (Not from a listener of the events of a command.)
    if (!supported(name) || running) return false;
    running = true;
    try { return execute(name, value); } finally { running = false; }
});
hidden(Document.prototype, 'queryCommandSupported', function queryCommandSupported(name) { return supported(known(name)); });
hidden(Document.prototype, 'queryCommandEnabled', function queryCommandEnabled(name) { return supported(known(name)) && enabled(known(name)); });
hidden(Document.prototype, 'queryCommandIndeterm', function queryCommandIndeterm() { return false; });
hidden(Document.prototype, 'queryCommandState', function queryCommandState(name) {
    name = known(name);
    if (name === 'stylewithcss') return withCss;
    if (styles[name]) return !!styles[name].tag && isOn(name);
    const s = state();
    if (!s) return false;
    const block = blockOf(s.range.startContainer, s.host);
    if (name === 'insertorderedlist' || name === 'insertunorderedlist')
        return closest(block, s.host, isList)?.localName === (name === 'insertorderedlist' ? 'ol' : 'ul');
    const side = { justifyleft: ['left', 'start'], justifycenter: ['center'], justifyright: ['right', 'end'], justifyfull: ['justify'] }[name];
    return !!side && side.includes(inlineStyle(block).textAlign);
});
hidden(Document.prototype, 'queryCommandValue', function queryCommandValue(name) {
    name = known(name);
    if (name === 'defaultparagraphseparator') return separator;
    const s = state();
    if (!s) return '';
    const n = s.range.startContainer, element = n.nodeType === 1 ? n : n.parentNode;
    if (name === 'formatblock') { const b = closest(blockOf(n, s.host), s.host, (x) => isHeading(x) || ['p', 'pre', 'div', 'blockquote', 'address'].includes(x.localName)); return b ? b.localName : ''; }
    if (styleValue[name]) {
        if (typing && typing.get(name)) return typing.get(name);
        const v = inlineStyle(element)[styleValue[name]];
        if (name !== 'fontsize') return v;
        const px = parseFloat(v);
        return String([10, 13, 16, 18, 24, 32, 48].reduce((best, x, i, all) => Math.abs(x - px) < Math.abs(all[best - 1] - px) ? i + 1 : best, 1));
    }
    return String(document.queryCommandState(name));
});
Object.defineProperty(Document.prototype, 'designMode', {
    get() { return this.body && this.body.getAttribute('contenteditable') === 'true' ? 'on' : 'off'; },
    set(value) {
        if (!this.body) return;
        if (String(value).toLowerCase() === 'on') this.body.setAttribute('contenteditable', 'true'); else this.body.removeAttribute('contenteditable');
    },
    configurable: true, enumerable: true,
});

// The keys of the user (page/editing.cpp) and the cut and paste of the view: the input type or the command, and text.
const keys = {
    insertText: 'inserttext', insertParagraph: 'insertparagraph', insertLineBreak: 'insertlinebreak',
    deleteContentBackward: 'delete', deleteContentForward: 'forwarddelete',
};
const more = {
    deleteWordBackward: (s) => erase(s, 1, false), deleteWordForward: (s) => erase(s, 1, true),
    deleteSoftLineBackward: (s) => erase(s, 2, false), deleteSoftLineForward: (s) => erase(s, 2, true),
};
native.setEdit((name, text) => {
    if (more[name]) return command(name, null, more[name]);
    if (name === 'cut') return command('deleteByCut', null, (s) => remove(s.host, s.range));
    if (name === 'paste') return command('insertFromPaste', text, (s) => insertLines(s, text));
    return execute(keys[name] || name, text);
});
document.addEventListener('selectionchange', () => {
    // (A move of the caret ends the styles for the next text.)
    const s = state();
    if (typing && (!s || (typing.at && (typing.at[0] !== s.range.startContainer || typing.at[1] !== s.range.startOffset)))) typing = null;
    else if (typing) typing.at = [s.range.startContainer, s.range.startOffset];
});
})(globalThis);
