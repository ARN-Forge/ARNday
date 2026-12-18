// SPDX-License-Identifier: MIT
//
// markdown.ts — safe Markdown for model answers (M3).
//
// `marked` (MIT, pinned) is used ONLY as a lexer: it turns text into tokens.
// The DOM is built here with createElement + textContent, from an allow-list
// of token types, so no string is ever parsed as HTML and nothing can run:
//   * raw HTML in the text (inline or block) is shown as literal text;
//   * links are NOT clickable: the link text is shown with its address next to
//     it; only http(s)/mailto addresses are shown, any other scheme
//     (javascript:, data:, file:, ...) is replaced by "(link removed)";
//   * images are never loaded: "[image: alt]" is shown instead;
//   * no attributes come from the text except a sanitised code-language label
//     and a link title (both plain text);
//   * nesting is capped (MAX_DEPTH); deeper content is shown as plain text.
// The page CSP (no inline script, no network) is a second line of defence.

import { Lexer, type Token, type Tokens } from 'marked';

const MAX_DEPTH = 24;

export function safeLinkTarget(href: string): string | null {
    const h = href.trim();
    if (!/^(https?:\/\/|mailto:)/i.test(h)) return null;
    // Printable ASCII only (no control characters, spaces or bidi tricks).
    return /^[\x21-\x7e]+$/.test(h) ? h : null;
}

function codeLabel(lang: string | undefined): string {
    const m = /^[A-Za-z0-9_+#.-]{1,24}/.exec(lang ?? '');
    return m ? m[0] : '';
}

class Builder {
    private readonly doc: Document;
    constructor(doc: Document) {
        this.doc = doc;
    }

    el<K extends keyof HTMLElementTagNameMap>(tag: K, cls?: string): HTMLElementTagNameMap[K] {
        const e = this.doc.createElement(tag);
        if (cls) e.className = cls;
        return e;
    }

    text(parent: Node, s: string): void {
        if (s) parent.appendChild(this.doc.createTextNode(s));
    }

    blocks(tokens: readonly Token[], parent: Node, depth: number): void {
        for (const t of tokens) this.block(t, parent, depth);
    }

    block(t: Token, parent: Node, depth: number): void {
        if (depth > MAX_DEPTH) return this.text(parent, t.raw);
        switch (t.type) {
        case 'space':
        case 'def':
            return;
        case 'paragraph': {
            const p = this.el('p');
            this.inline((t as Tokens.Paragraph).tokens, p, depth + 1);
            parent.appendChild(p);
            return;
        }
        case 'heading': {
            const h = t as Tokens.Heading;
            const tag = h.depth <= 1 ? 'h3' : h.depth === 2 ? 'h4' : 'h5';
            const e = this.el(tag, 'md-heading');
            this.inline(h.tokens, e, depth + 1);
            parent.appendChild(e);
            return;
        }
        case 'code': {
            const c = t as Tokens.Code;
            const wrap = this.el('div', 'md-code');
            const label = codeLabel(c.lang);
            if (label) {
                const l = this.el('div', 'md-code-lang');
                l.textContent = label;
                wrap.appendChild(l);
            }
            const pre = this.el('pre');
            const code = this.el('code');
            code.textContent = c.text;
            pre.appendChild(code);
            wrap.appendChild(pre);
            parent.appendChild(wrap);
            return;
        }
        case 'blockquote': {
            const q = this.el('blockquote');
            this.blocks((t as Tokens.Blockquote).tokens, q, depth + 1);
            parent.appendChild(q);
            return;
        }
        case 'list': {
            const l = t as Tokens.List;
            const list = l.ordered ? this.el('ol') : this.el('ul');
            if (l.ordered && typeof l.start === 'number' && l.start !== 1 && Number.isSafeInteger(l.start)) {
                (list as HTMLOListElement).start = l.start;
            }
            for (const item of l.items) {
                const li = this.el('li');
                if (item.task) li.className = 'md-task';
                this.blocks(item.tokens, li, depth + 1);
                list.appendChild(li);
            }
            parent.appendChild(list);
            return;
        }
        case 'checkbox': {
            const box = this.el('span', 'md-check');
            box.textContent = (t as Tokens.Checkbox).checked ? '☑ ' : '☐ ';
            parent.appendChild(box);
            return;
        }
        case 'table': {
            const tb = t as Tokens.Table;
            const wrap = this.el('div', 'md-table');
            const table = this.el('table');
            const head = this.el('thead');
            const hr = this.el('tr');
            tb.header.forEach((cell, i) => hr.appendChild(this.cell('th', cell, tb.align[i], depth)));
            head.appendChild(hr);
            table.appendChild(head);
            const body = this.el('tbody');
            for (const row of tb.rows) {
                const tr = this.el('tr');
                row.forEach((cell, i) => tr.appendChild(this.cell('td', cell, tb.align[i], depth)));
                body.appendChild(tr);
            }
            table.appendChild(body);
            wrap.appendChild(table);
            parent.appendChild(wrap);
            return;
        }
        case 'hr':
            parent.appendChild(this.el('hr'));
            return;
        case 'html': {
            // Raw HTML is shown, never interpreted.
            const p = this.el('p', 'md-raw');
            p.textContent = (t as Tokens.HTML).text;
            parent.appendChild(p);
            return;
        }
        case 'text': {
            const x = t as Tokens.Text;
            if (x.tokens && x.tokens.length > 0) this.inline(x.tokens, parent, depth + 1);
            else this.text(parent, x.text);
            return;
        }
        default:
            this.text(parent, t.raw);
        }
    }

    cell(tag: 'th' | 'td', cell: Tokens.TableCell, align: 'center' | 'left' | 'right' | null | undefined, depth: number): HTMLElement {
        const e = this.el(tag);
        if (align) e.className = `md-align-${align}`;
        this.inline(cell.tokens, e, depth + 1);
        return e;
    }

    inline(tokens: readonly Token[] | undefined, parent: Node, depth: number): void {
        if (!tokens) return;
        for (const t of tokens) {
            if (depth > MAX_DEPTH) {
                this.text(parent, t.raw);
                continue;
            }
            switch (t.type) {
            case 'text': {
                const x = t as Tokens.Text;
                if (x.tokens && x.tokens.length > 0) this.inline(x.tokens, parent, depth + 1);
                else this.text(parent, x.text);
                break;
            }
            case 'escape':
                this.text(parent, (t as Tokens.Escape).text);
                break;
            case 'strong':
            case 'em':
            case 'del': {
                const e = this.el(t.type === 'strong' ? 'strong' : t.type === 'em' ? 'em' : 'del');
                this.inline((t as Tokens.Strong).tokens, e, depth + 1);
                parent.appendChild(e);
                break;
            }
            case 'codespan': {
                const c = this.el('code');
                c.textContent = (t as Tokens.Codespan).text;
                parent.appendChild(c);
                break;
            }
            case 'br':
                parent.appendChild(this.el('br'));
                break;
            case 'link': {
                const l = t as Tokens.Link;
                const span = this.el('span', 'md-link');
                this.inline(l.tokens, span, depth + 1);
                const target = safeLinkTarget(l.href);
                const shown = span.textContent ?? '';
                const url = this.el('span', target ? 'md-url' : 'md-url md-url-removed');
                if (!target) url.textContent = ' (link removed)';
                else if (shown !== target) url.textContent = ` (${target})`;
                if (target) span.title = target;
                span.appendChild(url);
                parent.appendChild(span);
                break;
            }
            case 'image': {
                const img = this.el('span', 'md-image');
                img.textContent = `[image: ${(t as Tokens.Image).text || 'no description'}]`;
                parent.appendChild(img);
                break;
            }
            case 'html':
                this.text(parent, (t as Tokens.Tag).text);
                break;
            default:
                this.text(parent, t.raw);
            }
        }
    }
}

/** Markdown -> a DOM fragment that contains only allow-listed elements and text. */
export function renderMarkdown(source: string, doc: Document = document): DocumentFragment {
    const frag = doc.createDocumentFragment();
    let tokens: Token[];
    try {
        tokens = Lexer.lex(source, { gfm: true, breaks: false, async: false });
    } catch {
        const p = doc.createElement('p');
        p.textContent = source;
        frag.appendChild(p);
        return frag;
    }
    new Builder(doc).blocks(tokens, frag, 0);
    return frag;
}
