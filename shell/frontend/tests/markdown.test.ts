// Safe Markdown rendering (markdown.ts) in a DOM (happy-dom).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { Window } from 'happy-dom';
import { renderMarkdown, safeLinkTarget } from '../src/markdown.ts';

const win = new Window();
const doc = win.document as unknown as Document;
const render = (md: string): HTMLElement => {
    const box = doc.createElement('div');
    box.appendChild(renderMarkdown(md, doc));
    return box;
};
const ALLOWED = new Set(['DIV', 'P', 'H3', 'H4', 'H5', 'PRE', 'CODE', 'BLOCKQUOTE', 'UL', 'OL', 'LI', 'SPAN', 'TABLE', 'THEAD',
    'TBODY', 'TR', 'TH', 'TD', 'HR', 'STRONG', 'EM', 'DEL', 'BR']);
function assertSafe(box: HTMLElement): void {
    for (const e of box.querySelectorAll('*')) {
        assert.ok(ALLOWED.has(e.tagName), `unexpected element ${e.tagName}`);
        for (const a of e.getAttributeNames()) {
            assert.ok(['class', 'title', 'start'].includes(a), `unexpected attribute ${a} on ${e.tagName}`);
            assert.ok(!/^on/i.test(a));
        }
    }
}

describe('renderMarkdown', () => {
    test('common Markdown becomes elements', () => {
        const box = render('# Title\n\nSome **bold**, *em*, ~~del~~ and `code`.\n\n- a\n- b\n\n1. x\n2. y\n\n> quote\n\n---\n\n```ts\nconst x = 1;\n```');
        assertSafe(box);
        assert.equal(box.querySelector('h3')?.textContent, 'Title');
        assert.equal(box.querySelector('strong')?.textContent, 'bold');
        assert.equal(box.querySelector('em')?.textContent, 'em');
        assert.equal(box.querySelector('del')?.textContent, 'del');
        assert.equal(box.querySelector('p code')?.textContent, 'code');
        assert.equal(box.querySelectorAll('ul li').length, 2);
        assert.equal(box.querySelectorAll('ol li').length, 2);
        assert.ok(box.querySelector('blockquote'));
        assert.ok(box.querySelector('hr'));
        assert.equal(box.querySelector('pre code')?.textContent, 'const x = 1;');
        assert.equal(box.querySelector('.md-code-lang')?.textContent, 'ts');
    });

    test('tables and task lists', () => {
        const box = render('| a | b |\n|:-|-:|\n| 1 | **2** |\n\n- [x] done\n- [ ] todo');
        assertSafe(box);
        assert.equal(box.querySelectorAll('th').length, 2);
        assert.equal(box.querySelector('td.md-align-right strong')?.textContent, '2');
        assert.equal(box.querySelectorAll('.md-check').length, 2);
    });

    test('raw HTML is shown as text, never parsed', () => {
        const box = render('<script>alert(1)</script>\n\nhi <img src=x onerror=alert(1)> <b>x</b>');
        assertSafe(box);
        assert.equal(box.querySelector('script'), null);
        assert.equal(box.querySelector('img'), null);
        assert.equal(box.querySelector('b'), null);
        assert.ok(box.textContent?.includes('<script>alert(1)</script>'));
        assert.ok(box.textContent?.includes('<img src=x onerror=alert(1)>'));
    });

    test('code keeps its characters literally', () => {
        const box = render('`a<b>&c` and\n\n```\n<div onclick="x">\n```');
        assert.equal(box.querySelector('p code')?.textContent, 'a<b>&c');
        assert.equal(box.querySelector('pre code')?.textContent, '<div onclick="x">');
        assertSafe(box);
    });

    test('links are not clickable; unsafe schemes are removed', () => {
        const box = render('[docs](https://example.com/a) [x](javascript:alert(1)) [d](data:text/html,hi) <https://auto.example>');
        assertSafe(box);
        assert.equal(box.querySelector('a'), null, 'no anchors at all');
        const links = [...box.querySelectorAll('.md-link')];
        assert.equal(links.length, 4);
        assert.equal(links[0]?.getAttribute('title'), 'https://example.com/a');
        assert.ok(links[0]?.textContent?.includes('(https://example.com/a)'));
        assert.ok(links[1]?.textContent?.includes('(link removed)'));
        assert.ok(!box.textContent?.includes('javascript:'), 'the unsafe address is not shown');
        assert.ok(links[2]?.textContent?.includes('(link removed)'));
        assert.equal(links[3]?.textContent, 'https://auto.example', 'autolink: the address once');
    });

    test('images are never loaded', () => {
        const box = render('![a cat](https://example.com/cat.png)');
        assert.equal(box.querySelector('img'), null);
        assert.equal(box.querySelector('.md-image')?.textContent, '[image: a cat]');
    });

    test('deep nesting is capped, huge input does not throw', () => {
        const deep = '>'.repeat(200) + ' deep';
        const box = render(deep);
        assertSafe(box);
        assert.ok(box.querySelectorAll('blockquote').length <= 25);
        assert.ok(box.textContent?.includes('deep'));
        const big = render('word '.repeat(50_000));
        assert.ok((big.textContent ?? '').length > 200_000);
    });

    test('partial Markdown while streaming renders without throwing', () => {
        for (const part of ['**bo', '```ts\nconst', '| a |\n|-', '[li', '- [', '> ']) {
            assertSafe(render(part));
        }
    });

    test('safeLinkTarget', () => {
        assert.equal(safeLinkTarget('https://a.b/c?d=e'), 'https://a.b/c?d=e');
        assert.equal(safeLinkTarget('mailto:x@y.z'), 'mailto:x@y.z');
        assert.equal(safeLinkTarget('javascript:alert(1)'), null);
        assert.equal(safeLinkTarget('JAVASCRIPT:alert(1)'), null);
        assert.equal(safeLinkTarget('file:///C:/x'), null);
        assert.equal(safeLinkTarget('https://a.b/\u202Eevil'), null, 'bidi control refused');
        assert.equal(safeLinkTarget('//evil.example'), null);
    });
});
