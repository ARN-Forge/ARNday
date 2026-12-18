// SPDX-License-Identifier: MIT
//
// dom.ts — the only way the UI creates elements: tag + class + text. Text is
// always set with textContent; there is no HTML-string path anywhere.

export function el<K extends keyof HTMLElementTagNameMap>(
    doc: Document, tag: K, cls?: string, text?: string,
): HTMLElementTagNameMap[K] {
    const e = doc.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
}

export function button(doc: Document, cls: string, text: string, title?: string): HTMLButtonElement {
    const b = el(doc, 'button', cls, text);
    b.type = 'button';
    if (title) {
        b.title = title;
        b.setAttribute('aria-label', title);
    }
    return b;
}

/** Relative time for message metadata ("14:03"). */
export function clock(ms: number): string {
    const d = new Date(ms);
    return `${String(d.getHours()).padStart(2, '0')}:${String(d.getMinutes()).padStart(2, '0')}`;
}
