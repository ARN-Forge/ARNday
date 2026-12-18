// The real UI (App: chat + settings) in a DOM (happy-dom) against the
// in-page MockBackend: rendering, streaming, Stop, new chat, reload/restore,
// confirmation cards, settings and API keys, navigation, autoscroll.

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { Window } from 'happy-dom';
import { App } from '../src/app.ts';
import { MockBackend, type MockBackendOptions } from '../src/mock-backend.ts';
import { ShellBridgeClient } from '../src/shellbridge.ts';
import { MockTransport } from '../src/transport.ts';

async function until(pred: () => boolean, ms = 3000): Promise<void> {
    const end = Date.now() + ms;
    while (!pred()) {
        if (Date.now() > end) throw new Error('timeout');
        await new Promise<void>((r) => setTimeout(r, 2));
    }
}

function page(backend: MockBackend) {
    const win = new Window({ url: 'https://shell.arnday.example/index.html' });
    const doc = win.document as unknown as Document;
    const mount = doc.createElement('div');
    doc.body.appendChild(mount);
    const transport = new MockTransport(backend);
    const bridge = new ShellBridgeClient(transport, 1000);
    const app = new App(doc, mount, bridge, { schedule: (fn) => queueMicrotask(fn), retryDelaysMs: [5] });
    const key = (target: EventTarget, k: string, shift = false) =>
        target.dispatchEvent(new win.KeyboardEvent('keydown', { key: k, shiftKey: shift, bubbles: true }) as unknown as Event);
    const input = (el: HTMLInputElement | HTMLTextAreaElement, v: string) => {
        el.value = v;
        el.dispatchEvent(new win.Event('input') as unknown as Event);
    };
    return { win, doc, app, bridge, transport, key, input, chat: app.chat, store: app.controller.store };
}

async function started(opts: MockBackendOptions = {}) {
    const backend = new MockBackend(opts);
    const p = page(backend);
    assert.equal(await p.app.start(), true);
    await until(() => p.store.synced && p.store.engine.ready);
    return { backend, ...p };
}

const texts = (root: ParentNode, sel: string) => [...root.querySelectorAll(sel)].map((e) => e.textContent ?? '');
const sentTypes = (t: MockTransport) => t.sent.map((m) => (m as { type: string }).type);

describe('chat view', () => {
    test('empty state, engine pill, composer', async () => {
        const { chat, doc } = await started();
        const empty = chat.root.querySelector('.empty') as HTMLElement;
        assert.equal(empty.hidden, false);
        assert.match(chat.root.querySelector('.engine-text')?.textContent ?? '', /Mock \(browser\)/);
        assert.equal(chat.input.disabled, false);
        assert.equal(chat.send.disabled, true, 'nothing typed yet');
        assert.equal(doc.querySelectorAll('script').length, 0);
    });

    test('Enter sends, Shift+Enter does not; streaming touches one element', async () => {
        const { chat, store, key, input, transport } = await started();
        input(chat.input, 'first line');
        key(chat.input, 'Enter', true);
        assert.ok(!sentTypes(transport).includes('assistant.submit'), 'Shift+Enter keeps editing');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle' && store.lastOutcome === 'completed');
        assert.equal(chat.input.value, '');
        assert.deepEqual(texts(chat.thread, '.msg-user .bubble'), ['first line']);
        assert.deepEqual(texts(chat.thread, '.msg-assistant .md'), ['You said: first line']);
        const firstUser = chat.thread.querySelector('.msg-user');
        const firstAnswer = chat.thread.querySelector('.msg-assistant');
        input(chat.input, 'second');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle' && texts(chat.thread, '.msg-assistant .md').length === 2);
        assert.equal(chat.thread.querySelector('.msg-user'), firstUser, 'earlier messages are not re-rendered');
        assert.equal(chat.thread.querySelector('.msg-assistant'), firstAnswer);
        assert.equal(chat.renderedCount, store.items.length);
        assert.equal(chat.thread.children.length, store.items.length);
    });

    test('Markdown answer is rendered safely', async () => {
        const { chat, store, key, input } = await started();
        input(chat.input, 'show markdown');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
        const md = chat.thread.querySelector('.msg-assistant .md')!;
        assert.ok(md.querySelector('strong') && md.querySelector('pre code') && md.querySelector('table'));
        assert.equal(md.querySelector('b'), null, 'raw <b> stays text');
        assert.equal(md.querySelector('a'), null, 'no clickable links');
        assert.match(md.textContent ?? '', /\(link removed\)/);
    });

    test('Stop: phase, button, outcome shown as Stopped (not an error)', async () => {
        const { chat, store, key, input } = await started({ chunkDelayMs: 30 });
        input(chat.input, 'a long answer');
        key(chat.input, 'Enter');
        await until(() => store.activeTurn !== null);
        assert.equal(chat.stop.hidden, false);
        assert.equal(chat.send.hidden, true);
        chat.stop.click();
        await until(() => store.phase === 'idle');
        assert.equal(chat.stop.hidden, true);
        assert.match(chat.root.querySelector('.phase-text')?.textContent ?? '', /Stopped/);
        assert.deepEqual(texts(chat.thread, '.msg-user .tag'), ['Stopped']);
        assert.equal(chat.thread.querySelectorAll('.msg-error').length, 0);
    });

    test('Esc stops an answer', async () => {
        const { chat, store, key, input } = await started({ chunkDelayMs: 30 });
        input(chat.input, 'go');
        key(chat.input, 'Enter');
        await until(() => store.activeTurn !== null);
        key(chat.input, 'Escape');
        await until(() => store.phase === 'idle');
        assert.equal(store.lastOutcome, 'cancelled');
    });

    test('failure: error item + status, next prompt works', async () => {
        const { chat, store, key, input } = await started();
        input(chat.input, 'please fail');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'error');
        assert.match(chat.thread.querySelector('.msg-error')?.textContent ?? '', /Too many requests/);
        assert.match(chat.root.querySelector('.phase-text')?.textContent ?? '', /failed/);
        input(chat.input, 'hello');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
    });

    test('New chat clears the thread and shows the empty state', async () => {
        const { chat, store, key, input } = await started();
        input(chat.input, 'hello');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
        const before = store.conversationId;
        ([...chat.root.querySelectorAll('button')].find((b) => b.textContent === 'New chat') as HTMLButtonElement).click();
        await until(() => store.conversationId !== before);
        assert.equal(chat.thread.children.length, 0);
        assert.equal(chat.renderedCount, 0);
        assert.equal((chat.root.querySelector('.empty') as HTMLElement).hidden, false);
    });

    test('confirmation card: buttons disabled after a click, double click sends once', async () => {
        const { chat, store, key, input, transport } = await started({ chunkDelayMs: 5 });
        input(chat.input, 'remember the milk');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'waiting_confirmation');
        const card = chat.thread.querySelector('.card-confirm')!;
        assert.match(card.textContent ?? '', /memory_note/);
        assert.match(card.querySelector('.card-preview')?.textContent ?? '', /remember the milk/);
        const approve = card.querySelector('button[data-action="approve"]') as HTMLButtonElement;
        approve.click();
        approve.click();
        const live = chat.thread.querySelector('.card-confirm')!;
        assert.ok([...live.querySelectorAll('button')].every((b) => (b as HTMLButtonElement).disabled), 'disabled at once');
        await until(() => store.phase === 'idle');
        assert.equal(sentTypes(transport).filter((t) => t === 'confirmation.respond').length, 1);
        assert.equal(chat.thread.querySelector('.card-confirm .card-outcome')?.textContent, 'Approved');
        assert.equal(chat.thread.querySelector('.tool .tool-status')?.textContent, 'done');
    });

    test('a stale event (old turn, newer seq) changes nothing', async () => {
        const { chat, store, key, input, transport, bridge } = await started();
        input(chat.input, 'hello');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
        const html = chat.thread.textContent;
        const seq = (bridge.seq ?? 0) + 1;
        transport.deliver({ protocol_version: 1, message_id: 'z', type: 'assistant.message_delta', payload: { turn_id: 1, text: 'INTRUDER' }, seq });
        transport.deliver({ protocol_version: 1, message_id: 'z2', type: 'assistant.done', payload: { turn_id: 1, status: 'failed' }, seq: seq + 1 });
        await until(() => bridge.seq === seq + 1);
        assert.equal(chat.thread.textContent, html);
        assert.equal(store.phase, 'idle');
    });

    test('reload: a new page restores the conversation and the pending card, and can answer it', async () => {
        const backend = new MockBackend({ chunkDelayMs: 5 });
        const first = page(backend);
        await first.app.start();
        await until(() => first.store.engine.ready);
        first.input(first.chat.input, 'hello');
        first.key(first.chat.input, 'Enter');
        await until(() => first.store.phase === 'idle');
        first.input(first.chat.input, 'remember dark mode');
        first.key(first.chat.input, 'Enter');
        await until(() => first.store.phase === 'waiting_confirmation');
        first.app.dispose();                         // the old document is gone

        const second = page(backend);                // the reloaded document
        await second.app.start();
        await until(() => second.store.synced);
        const c = second.chat;
        assert.deepEqual(texts(c.thread, '.msg-user .bubble'), ['hello', 'remember dark mode']);
        assert.deepEqual(texts(c.thread, '.msg-assistant .md'), ['You said: hello', 'Let me note that.']);
        assert.equal(second.store.phase, 'waiting_confirmation');
        const reject = c.thread.querySelector('.card-confirm button[data-action="reject"]') as HTMLButtonElement;
        assert.equal(reject.disabled, false, 'the restored card is live');
        reject.click();
        await until(() => second.store.phase === 'idle');
        assert.equal(c.thread.querySelector('.card-confirm .card-outcome')?.textContent, 'Rejected');
        assert.equal(texts(c.thread, '.msg-assistant .md').at(-1), 'Not saved.');
    });

    test('a lost message triggers a resync that repairs the DOM', async () => {
        const { chat, store, key, input, bridge } = await started({ dropSeqs: [8] });
        input(chat.input, 'hello');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle' && bridge.gaps === 1 && store.revision > 3);
        await until(() => texts(chat.thread, '.msg-assistant .md')[0] === 'You said: hello');
    });

    test('autoscroll follows only when at the bottom', async () => {
        const { chat, store, key, input, win } = await started({ chunkDelayMs: 5 });
        const sc = chat.scroller;
        const scrolled = () => sc.dispatchEvent(new win.Event('scroll') as unknown as Event);
        let top = 0;
        Object.defineProperty(sc, 'scrollHeight', { get: () => 2000, configurable: true });
        Object.defineProperty(sc, 'clientHeight', { get: () => 500, configurable: true });
        Object.defineProperty(sc, 'scrollTop', { get: () => top, set: (v: number) => { top = Math.min(v, 1500); }, configurable: true });
        input(chat.input, 'one');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
        assert.equal(top, 1500, 'followed to the bottom');
        top = 200;                                    // the user scrolls up
        scrolled();
        input(chat.input, 'two');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
        assert.equal(top, 1500, 'sending a message jumps back to the bottom');
        top = 200;
        scrolled();
        store.handle({ protocol_version: 1, message_id: 'n', type: 'conversation.notice', payload: { notice: 'x', text: 'new' } });
        assert.equal(top, 200, 'does not steal the scroll position');
        const jump = chat.root.querySelector('.jump') as HTMLButtonElement;
        assert.equal(jump.hidden, false, 'Jump to latest offered');
        jump.click();
        assert.equal(top, 1500);
        assert.equal(jump.hidden, true);
    });
});

describe('settings view', () => {
    test('provider list, model apply keeps the conversation', async () => {
        const { app, chat, store, key, input } = await started();
        input(chat.input, 'hello');
        key(chat.input, 'Enter');
        await until(() => store.phase === 'idle');
        app.navigate('settings');
        const st = app.settings;
        assert.equal(st.root.hidden, false);
        assert.equal(chat.root.hidden, true);
        const radios = [...st.root.querySelectorAll('input[name="arnday-provider"]')] as HTMLInputElement[];
        assert.deepEqual(radios.map((r) => r.value), ['mock', 'gemini', 'openrouter']);
        assert.equal(radios.find((r) => r.checked)?.value, 'mock');
        assert.equal(st.apply.disabled, true, 'nothing changed yet');
        input(st.model, 'mock-large');
        assert.equal(st.apply.disabled, false);
        st.apply.click();
        await until(() => /Saved/.test(st.applyNote.textContent ?? ''));
        await until(() => store.engine.model === 'mock-large');
        app.navigate('chat');
        assert.deepEqual(texts(chat.thread, '.msg-user .bubble'), ['hello'], 'history kept');
        assert.match(texts(chat.thread, '.notice').join(' '), /Now answering/);
    });

    test('API key: password field, saved, cleared, never echoed; provider switch hides it', async () => {
        const { app, backend, input } = await started();
        app.navigate('settings');
        const st = app.settings;
        st.choose('gemini');
        assert.equal(st.keyInput.type, 'password');
        assert.equal(st.keyInput.autocomplete, 'off');
        assert.equal(st.keyInput.value, '');
        assert.match(st.root.textContent ?? '', /No key stored/);
        const key = 'AIza-test-KEY-0123456789';
        input(st.keyInput, key);
        assert.equal(st.keySave.disabled, false);
        st.keySave.click();
        await until(() => /saved/i.test(st.keyNote.textContent ?? ''));
        assert.equal(st.keyInput.value, '', 'cleared after saving');
        await until(() => /A key is stored/.test(st.root.textContent ?? ''));
        assert.equal(backend.storeWrites, 1);
        assert.ok(!JSON.stringify(backend.posted).includes(key), 'never sent back');
        assert.ok(!(st.root.textContent ?? '').includes(key));
        // a typed key never moves to another provider
        st.keyInput.value = 'typed-but-not-saved';
        st.choose('openrouter');
        assert.equal(st.keyInput.value, '');
        st.keyInput.value = 'typed-again';
        app.navigate('chat');
        assert.equal(st.keyInput.value, '', 'leaving Settings clears the field');
        app.navigate('settings');
        st.choose('gemini');
        st.keyRemove.click();
        await until(() => /Key removed/.test(st.keyNote.textContent ?? ''));
        await until(() => /No key stored/.test(st.root.textContent ?? ''));
    });

    test('API key errors: invalid locally, store unsupported / failed reported honestly', async () => {
        const { app, backend, transport, input } = await started();
        app.navigate('settings');
        const st = app.settings;
        st.choose('openrouter');
        input(st.keyInput, 'has space');
        st.keySave.click();
        assert.match(st.keyNote.textContent ?? '', /spaces/);
        assert.ok(!sentTypes(transport).includes('secrets.set_api_key'), 'refused before sending');
        backend.setSecretStore('unsupported');
        input(st.keyInput, 'sk-valid-123');
        st.keySave.click();
        await until(() => /no secure secret store/.test(st.keyNote.textContent ?? ''));
        assert.equal(st.keyInput.value, 'sk-valid-123', 'kept for a retry after a failure');
        backend.setSecretStore('failed');
        st.keySave.click();
        await until(() => /refused the key/.test(st.keyNote.textContent ?? ''));
        assert.match(st.root.textContent ?? '', /No key stored/, 'never shown as saved');
        assert.equal(backend.storeWrites, 0);
    });

    test('mock provider needs no key', async () => {
        const { app } = await started();
        app.navigate('settings');
        assert.match(app.settings.root.textContent ?? '', /does not use an API key/);
        assert.equal(app.settings.keyInput.disabled, true);
    });

    test('switching to a provider without a key: engine unavailable, empty state offers Settings', async () => {
        const { app, chat, store } = await started();
        app.navigate('settings');
        app.settings.choose('gemini');
        app.settings.apply.click();
        await until(() => store.engine.state === 'unavailable');
        app.navigate('chat');
        assert.equal(chat.input.disabled, true);
        assert.match(chat.root.querySelector('.engine-text')?.textContent ?? '', /Unavailable/);
        const open = [...chat.root.querySelectorAll('.empty button')].find((b) => !(b as HTMLElement).hidden) as HTMLButtonElement;
        open.click();
        assert.equal(app.view, 'settings');
    });
});

describe('app shell', () => {
    test('rapid Chat <-> Settings switching accumulates nothing', async () => {
        const { app, bridge, store, doc } = await started();
        const handlers = bridge.handlerCount();
        const listeners = store.listenerCount;
        const nodes = doc.getElementsByTagName('*').length;
        for (let i = 0; i < 300; i += 1) app.navigate(i % 2 === 0 ? 'settings' : 'chat');
        app.navigate('chat');
        await until(() => true);
        assert.equal(bridge.handlerCount(), handlers);
        assert.equal(store.listenerCount, listeners);
        assert.ok(Math.abs(doc.getElementsByTagName('*').length - nodes) <= 4);
    });

    test('many turns: elements == items (nothing leaks)', async () => {
        const { chat, store, key, input } = await started();
        for (let i = 0; i < 25; i += 1) {
            input(chat.input, `q${i}`);
            key(chat.input, 'Enter');
            await until(() => store.phase === 'idle' && store.lastOutcome === 'completed');
        }
        assert.equal(store.items.length, 50);
        assert.equal(chat.renderedCount, 50);
        assert.equal(chat.thread.children.length, 50);
    });

    test('dispose releases every subscription', async () => {
        const { app, bridge, store } = await started();
        app.dispose();
        assert.equal(bridge.handlerCount(), 0);
        assert.equal(store.listenerCount, 0);
    });
});
