// SPDX-License-Identifier: MIT
//
// selftest.ts — end-to-end scenario run by the arnday_shell_e2e test host
// (M3). It mounts the REAL app UI (App: chat + settings) on the REAL native
// transport (WebView2 or WebKitGTK) against the REAL C++ ShellBridge + AssistantEngine, and drives it
// through the DOM like a user. Only the model is scripted by the host:
//   turn 1 "hello"              -> "Hello from the **ARNday** shell."
//   turn 2 (Stop)               -> cancelled while the model is working
//   turn 3 "remember dark mode" -> "Let me note that." + memory_note call-1
//        ... the page RELOADS while the confirmation is pending ...
//        approved after the reload -> tool -> "Saved."
//   turn 4 "remember again"     -> memory_note call-2, rejected -> "Okay, not saved."
// then a model change (conversation carried), an API key saved and removed
// through Settings (in-memory secret store in the host), New chat, rapid view
// switching, protocol rejections, and the report (selftest.report), after
// which the host closes the window and checks the clean exit.
//
// Step results survive the reload in the URL fragment of the reloaded page
// (test page only; it never holds a key). Not sessionStorage: WebKitGTK may
// start the reloaded page in a new web process, and under load a write made
// right before the navigation can reach storage after the new page has read
// it (seen in the Linux e2e under parallel runs).

import { App } from './app.ts';
import type { EventType } from './protocol.ts';
import { CommandError, ShellBridgeClient } from './shellbridge.ts';
import { nativeTransport, type Transport, type TransportName } from './transport.ts';

/** Must match tests/shell_e2e_main.cpp (the host checks it never leaks). */
const TEST_KEY = 'sk-e2e-test-0123456789abcdef';
const STATE_KEY = 'arnday-selftest';

type Step = { name: string; ok: boolean; detail: string; ms: number };
interface Saved { steps: Step[]; reloadAt: number; pendingCard: string; turn3: number }

const logEl = document.getElementById('log');
const log = (line: string): void => {
    if (logEl) logEl.textContent += line + '\n';
};

/** Records every raw message in both directions (to prove what was / was not sent). */
class TapTransport implements Transport {
    readonly name: TransportName;
    readonly inbound: unknown[] = [];
    readonly outbound: unknown[] = [];
    private readonly inner: Transport;
    constructor(inner: Transport) {
        this.inner = inner;
        this.name = inner.name;
    }
    send(message: object): void {
        this.outbound.push(JSON.parse(JSON.stringify(message)) as unknown);
        this.inner.send(message);
    }
    onMessage(handler: (raw: unknown) => void): void {
        this.inner.onMessage((raw) => {
            this.inbound.push(raw);
            handler(raw);
        });
    }
}

const sleep = (ms: number) => new Promise<void>((r) => setTimeout(r, ms));
async function until(pred: () => boolean, what: string, ms = 8000): Promise<void> {
    const end = performance.now() + ms;
    while (!pred()) {
        if (performance.now() > end) throw new Error(`timeout: ${what}`);
        await sleep(10);
    }
}
const expect = (cond: boolean, what: string): void => {
    if (!cond) throw new Error(what);
};

/** Navigate to `url` with `state` in its fragment (read back by takeState). */
function replaceWithState(url: string, state: unknown): void {
    location.replace(`${url}#${STATE_KEY}=${encodeURIComponent(JSON.stringify(state))}`);
}

/** The state passed by replaceWithState, then drops it from the address. */
function takeState<T>(): T | null {
    const prefix = `#${STATE_KEY}=`;
    const hash = location.hash;
    if (!hash.startsWith(prefix)) return null;
    history.replaceState(null, '', location.pathname + location.search);
    try {
        return JSON.parse(decodeURIComponent(hash.slice(prefix.length))) as T;
    } catch {
        return null;
    }
}

function loadSaved(): Saved | null {
    return takeState<Saved>();
}

async function run(): Promise<void> {
    const native = nativeTransport();
    const mount = document.getElementById('app');
    if (!native || !mount) {
        log('Not running inside the native shell (WebView2 or WebKitGTK).');
        return;
    }
    const afterReload = new URLSearchParams(location.search).get('phase') === 'after-reload';
    const soak = Number(new URLSearchParams(location.search).get('soak') ?? '0');
    if (soak > 0) return runSoak(native, mount, soak, afterReload);
    const saved = afterReload ? loadSaved() : null;
    const steps: Step[] = saved?.steps ?? [];
    let pendingState: Saved | null = null;
    const tap = new TapTransport(native);
    const bridge = new ShellBridgeClient(tap, 15_000);
    const app = new App(document, mount, bridge, { schedule: (fn) => setTimeout(fn, 0) });
    const ctl = app.controller;
    const store = ctl.store;
    const chat = app.chat;

    async function step(name: string, fn: () => Promise<string>): Promise<void> {
        const t0 = performance.now();
        try {
            const detail = await fn();
            steps.push({ name, ok: true, detail, ms: Math.round(performance.now() - t0) });
            log(`PASS ${name} — ${detail}`);
        } catch (e) {
            steps.push({ name, ok: false, detail: e instanceof Error ? e.message : String(e), ms: Math.round(performance.now() - t0) });
            log(`FAIL ${name} — ${e instanceof Error ? e.message : String(e)}`);
        }
    }
    const answers = () => [...chat.thread.querySelectorAll('.msg-assistant .md')].map((e) => e.textContent ?? '');
    const lastAnswer = () => answers().at(-1) ?? '';
    const cards = () => [...chat.thread.querySelectorAll<HTMLElement>('.card-confirm')];
    const typeAndEnter = (text: string): void => {
        chat.input.value = text;
        chat.input.dispatchEvent(new Event('input'));
        chat.input.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true }));
    };
    const outboundOf = (type: string) => tap.outbound.filter((m) => (m as { type?: string }).type === type);
    const deltasSeen = () => tap.inbound.filter((m) => (m as { type?: string }).type === 'assistant.message_delta').length;

    await step(afterReload ? '[reloaded page] start, snapshot' : 'start, app.ready, snapshot', async () => {
        const ok = await app.start();
        expect(ok, 'connected');
        await until(() => store.synced && store.engine.ready, 'snapshot + engine ready', 10_000);
        const snap = tap.inbound.find((m) => (m as { type?: string }).type === 'conversation.snapshot') as { seq?: number } | undefined;
        expect(snap !== undefined && typeof snap.seq === 'number', 'snapshot with seq');
        return `conversation ${store.conversationId}, ${store.items.length} items, seq ${bridge.seq}`;
    });

    if (!afterReload) {
        await step('send + stream + Markdown', async () => {
            await until(() => !chat.input.disabled, 'composer enabled');
            const d0 = deltasSeen();
            typeAndEnter('hello');
            await until(() => store.phase !== 'idle', 'turn started');
            await until(() => store.phase === 'idle' && store.lastOutcome === 'completed', 'turn completed');
            expect(chat.input.value === '', 'composer cleared');
            // The offline Mock model emits its answer as ONE on_text delta; multi-delta
            // streaming is covered by the frontend tests (in-page mock backend).
            expect(deltasSeen() - d0 >= 1, `answer arrived as message deltas (${deltasSeen() - d0})`);
            expect(lastAnswer() === 'Hello from the ARNday shell.', `answer "${lastAnswer()}"`);
            const strong = chat.thread.querySelector('.msg-assistant .md strong');
            expect(strong?.textContent === 'ARNday', 'Markdown bold rendered as an element');
            expect(chat.thread.querySelector('.msg-user .bubble')?.textContent === 'hello', 'user message shown');
            return `${deltasSeen() - d0} deltas -> "${lastAnswer()}"`;
        });

        await step('Stop during generation', async () => {
            typeAndEnter('take your time');
            await until(() => store.activeTurn !== null && !chat.stop.hidden, 'Stop button shown');
            const t0 = performance.now();
            chat.stop.click();
            await until(() => store.phase === 'idle', 'turn ended');
            const ms = Math.round(performance.now() - t0);
            expect(store.lastOutcome === 'cancelled', `outcome ${store.lastOutcome}`);
            expect(ms < 1000, `stop took ${ms} ms`);
            const tags = [...chat.thread.querySelectorAll('.msg-user .tag')].map((t) => t.textContent);
            expect(tags.includes('Stopped'), 'user message marked Stopped (not an error)');
            expect(chat.thread.querySelectorAll('.msg-error').length === 0, 'no error item for a stop');
            return `cancelled in ${ms} ms`;
        });

        await step('confirmation card, then real page reload', async () => {
            typeAndEnter('remember dark mode');
            await until(() => cards().length === 1, 'card shown');
            const card = cards()[0]!;
            const buttons = [...card.querySelectorAll('button')];
            expect(buttons.length === 2 && buttons.every((b) => !b.disabled), 'Approve/Reject enabled');
            // Streamed text is drawn on the next frame (chat.ts flush) while the
            // card is added at once, so the text may trail the card by a frame.
            await until(() => answers().includes('Let me note that.'), 'text before the tool call shown', 2000);
            expect(store.phase === 'waiting_confirmation', `phase ${store.phase}`);
            const s: Saved = { steps, reloadAt: Date.now(), pendingCard: store.pendingConfirmation ?? '', turn3: store.activeTurn ?? 0 };
            pendingState = s;
            return `pending ${s.pendingCard} — reloading`;
        });
        log('reloading…');
        replaceWithState('selftest.html?phase=after-reload', pendingState ?? { steps, reloadAt: Date.now(), pendingCard: '', turn3: 0 });
        return;
    }

    // ------------------------------------------------------------- after reload
    const s = saved ?? { steps, reloadAt: 0, pendingCard: '', turn3: 0 };
    await step('restore after reload', async () => {
        expect(s.pendingCard !== '' && s.turn3 > 0, 'state from before the reload');
        expect(store.activeTurn === s.turn3, `active turn ${store.activeTurn} (expected ${s.turn3})`);
        expect(store.phase === 'waiting_confirmation', `phase ${store.phase}`);
        expect(store.pendingConfirmation === s.pendingCard, 'same pending confirmation');
        const users = [...chat.thread.querySelectorAll('.msg-user .bubble')].map((e) => e.textContent);
        expect(JSON.stringify(users) === JSON.stringify(['hello', 'take your time', 'remember dark mode']), `users ${users.join('|')}`);
        expect(answers()[0] === 'Hello from the ARNday shell.', 'first answer restored');
        expect(answers().includes('Let me note that.'), 'partial answer restored');
        expect(cards().length === 1 && [...cards()[0]!.querySelectorAll('button')].every((b) => !b.disabled), 'card restored, live');
        expect(chat.thread.querySelector('.msg-assistant .md strong')?.textContent === 'ARNday', 'Markdown restored');
        return `${store.items.length} items restored in ${Date.now() - s.reloadAt} ms`;
    });

    await step('approve (buttons disabled, double click ignored)', async () => {
        const before = outboundOf('confirmation.respond').length;
        const approve = cards()[0]!.querySelector<HTMLButtonElement>('button[data-action="approve"]')!;
        approve.click();
        expect(approve.disabled, 'disabled right after the click');
        approve.click();
        approve.dispatchEvent(new MouseEvent('click', { bubbles: true }));
        await until(() => store.phase === 'idle', 'turn completed');
        expect(outboundOf('confirmation.respond').length - before === 1, 'exactly one answer sent');
        expect(cards()[0]!.querySelector('.card-outcome')?.textContent === 'Approved', 'card shows Approved');
        expect(chat.thread.querySelector('.tool .tool-status')?.textContent === 'done', 'tool row done');
        expect(lastAnswer() === 'Saved.', `answer "${lastAnswer()}"`);
        return 'approved -> tool -> "Saved."';
    });

    await step('reject', async () => {
        typeAndEnter('remember again');
        await until(() => cards().length === 2 && store.phase === 'waiting_confirmation', 'second card');
        cards()[1]!.querySelector<HTMLButtonElement>('button[data-action="reject"]')!.click();
        await until(() => store.phase === 'idle', 'turn completed');
        expect(cards()[1]!.querySelector('.card-outcome')?.textContent === 'Rejected', 'card shows Rejected');
        expect(lastAnswer() === 'Okay, not saved.', `answer "${lastAnswer()}"`);
        return 'rejected -> "Okay, not saved."';
    });

    await step('stale confirmation refused', async () => {
        try {
            await bridge.request('confirmation.respond', { confirmation_id: s.pendingCard, turn_id: s.turn3, approved: true });
        } catch (e) {
            expect(e instanceof CommandError && e.code === 'not_pending', `code ${(e as CommandError).code}`);
            return 'not_pending';
        }
        throw new Error('a stale confirmation was accepted');
    });

    await step('settings: model change keeps the conversation', async () => {
        app.navigate('settings');
        const st = app.settings;
        st.model.value = 'mock-default';
        st.model.dispatchEvent(new Event('input'));
        expect(!st.apply.disabled, 'Apply enabled');
        st.apply.click();
        await until(() => /Saved/.test(st.applyNote.textContent ?? ''), 'applied');
        await until(() => store.engine.ready && store.engine.model === 'mock-default', 'engine on the new model');
        app.navigate('chat');
        await until(() => [...chat.thread.querySelectorAll('.notice')].some((n) => /Conversation continued/.test(n.textContent ?? '')),
                    'restored notice');
        const users = chat.thread.querySelectorAll('.msg-user').length;
        typeAndEnter('hello after the switch');
        await until(() => store.phase === 'idle' && chat.thread.querySelectorAll('.msg-user').length === users + 1
                    && store.lastOutcome === 'completed', 'answered on the new engine');
        return `notice shown, ${users + 1} user messages, answer "${lastAnswer()}"`;
    });

    await step('API key: save + remove through Settings (write-only)', async () => {
        app.navigate('settings');
        const st = app.settings;
        st.choose('openrouter');
        expect(st.keyInput.type === 'password' && st.keyInput.value === '', 'empty password field');
        st.keyInput.value = 'two words';
        st.keyInput.dispatchEvent(new Event('input'));
        st.keySave.click();
        await until(() => /does not look like|no spaces/.test(st.keyNote.textContent ?? ''), 'invalid key refused locally');
        st.keyInput.value = TEST_KEY;
        st.keyInput.dispatchEvent(new Event('input'));
        st.keySave.click();
        await until(() => /saved/i.test(st.keyNote.textContent ?? ''), 'key saved');
        expect(st.keyInput.value === '', 'field cleared after saving');
        await until(() => /A key is stored/.test(st.root.textContent ?? ''), 'status: stored');
        const sets = outboundOf('secrets.set_api_key');
        expect(sets.length === 1, `one set_api_key sent (${sets.length})`);
        const leaked = tap.inbound.some((m) => JSON.stringify(m).includes(TEST_KEY));
        expect(!leaked, 'the key never came back from the backend');
        expect(!(document.body.textContent ?? '').includes(TEST_KEY), 'the key is not in the page text');
        expect(!JSON.stringify({ ...sessionStorage }).includes(TEST_KEY) && !JSON.stringify({ ...localStorage }).includes(TEST_KEY),
               'the key is not in browser storage');
        expect(!location.href.includes(TEST_KEY), 'not in the URL');
        st.choose('gemini');
        expect(st.keyInput.value === '', 'switching provider shows no key');
        st.choose('openrouter');
        st.keyRemove.click();
        await until(() => /Key removed/.test(st.keyNote.textContent ?? ''), 'key removed');
        await until(() => /No key stored/.test(st.root.textContent ?? ''), 'status: none');
        app.navigate('chat');
        expect(st.keyInput.value === '', 'field empty after leaving Settings');
        return 'invalid refused, saved (field cleared, no echo), removed';
    });

    await step('rapid Chat <-> Settings switching', async () => {
        const handlers = bridge.handlerCount();
        const listeners = store.listenerCount;
        const nodes = document.getElementsByTagName('*').length;
        const t0 = performance.now();
        for (let i = 0; i < 200; i += 1) {
            app.navigate(i % 2 === 0 ? 'settings' : 'chat');
        }
        app.navigate('chat');
        await sleep(50);
        const ms = Math.round(performance.now() - t0);
        const nodesAfter = document.getElementsByTagName('*').length;
        expect(bridge.handlerCount() === handlers && store.listenerCount === listeners, 'no handler accumulation');
        expect(Math.abs(nodesAfter - nodes) <= 4, `DOM nodes ${nodes} -> ${nodesAfter}`);
        return `200 switches in ${ms} ms, handlers ${handlers}, nodes ${nodes} -> ${nodesAfter}`;
    });

    await step('New chat', async () => {
        const before = store.conversationId;
        const btn = [...chat.root.querySelectorAll('button')].find((b) => b.textContent === 'New chat')!;
        btn.click();
        await until(() => store.conversationId !== before && store.items.length === 0, 'reset snapshot');
        expect(chat.thread.children.length === 0 && chat.renderedCount === 0, 'thread empty, no element kept');
        expect(!(chat.root.querySelector('.empty') as HTMLElement).hidden, 'empty state shown');
        return `${before} -> ${store.conversationId}`;
    });

    await step('backend refuses invalid messages from the page', async () => {
        const codes: string[] = [];
        const results = (id: string) => new Promise<string>((resolve, reject) => {
            const off = bridge.on('command.result', (p, ev) => {
                if (ev.in_reply_to !== id) return;
                off();
                resolve((p.error as { code: string } | undefined)?.code ?? 'ok');
            });
            setTimeout(() => { off(); reject(new Error(`no result for ${id}`)); }, 3000);
        });
        const send = async (id: string, msg: object) => {
            const r = results(id);
            bridge.sendRaw(msg);
            codes.push(await r);
        };
        await send('st-v2', { protocol_version: 2, message_id: 'st-v2', type: 'settings.get', payload: {} });
        await send('st-unknown', { protocol_version: 1, message_id: 'st-unknown', type: 'shell.exec', payload: { cmd: 'calc.exe' } });
        await send('st-missing', { protocol_version: 1, message_id: 'st-missing', type: 'assistant.submit', payload: {} });
        await send('st-key', { protocol_version: 1, message_id: 'st-key', type: 'secrets.set_api_key', payload: { provider: 'openrouter', api_key: 'has space' } });
        const expected = ['unsupported_version', 'unknown_type', 'invalid_payload', 'invalid_api_key'];
        expect(JSON.stringify(codes) === JSON.stringify(expected), `codes ${codes.join(',')}`);
        return codes.join(', ');
    });

    await step('seq: contiguous, no gaps, no stale messages', async () => {
        expect(bridge.gaps === 0 && bridge.staleMessages === 0, `gaps ${bridge.gaps}, stale ${bridge.staleMessages}`);
        const types = new Set(tap.inbound.map((m) => (m as { type?: string }).type));
        const unknown = [...types].filter((t) => t !== undefined && !['app.initialized', 'engine.status', 'command.result',
            'assistant.started', 'assistant.progress', 'assistant.message_delta', 'assistant.message_completed', 'assistant.error',
            'assistant.done', 'tool.started', 'tool.finished', 'confirmation.requested', 'confirmation.resolved',
            'conversation.updated', 'conversation.snapshot', 'conversation.notice', 'settings.updated'].includes(t as EventType));
        expect(unknown.length === 0 && bridge.invalidMessages === 0, `invalid ${bridge.invalidMessages}, unknown ${unknown.join(',')}`);
        return `${tap.inbound.length} messages after the reload, last seq ${bridge.seq}`;
    });

    try {
        sessionStorage.removeItem(STATE_KEY);   // left by older builds of this page
    } catch {
        // ignore
    }
    const ok = steps.every((x) => x.ok);
    const summary = `${steps.filter((x) => x.ok).length}/${steps.length} steps passed`;
    log(summary);
    await bridge.request('selftest.report', { ok, summary, details: { steps, invalid_inbound: bridge.invalidMessages } });
}

// ------------------------------------------------------------------ soak mode
// ?soak=N (host: ARNDAY_E2E_SOAK=N, streaming model): N/2 streamed turns,
// 300 view switches, a real reload, restore check, N/2 more turns, 300 more
// switches, New chat. Reports timing and JS heap / DOM sizes at each point.

interface SoakSaved { turns: number; items: number; reloadAt: number; metrics: Record<string, number>; turnMs: number[] }

function heapMb(): number {
    const m = (performance as unknown as { memory?: { usedJSHeapSize: number } }).memory;
    return m ? Math.round(m.usedJSHeapSize / 1024 / 102.4) / 10 : -1;
}
const nodeCount = (): number => document.getElementsByTagName('*').length;

async function runSoak(native: Transport, mount: HTMLElement, n: number, afterReload: boolean): Promise<void> {
    const bridge = new ShellBridgeClient(native, 30_000);
    const app = new App(document, mount, bridge, { schedule: (fn) => requestAnimationFrame(() => fn()) });
    const store = app.controller.store;
    const chat = app.chat;
    let saved: SoakSaved = { turns: 0, items: 0, reloadAt: 0, metrics: {}, turnMs: [] };
    if (afterReload) saved = takeState<SoakSaved>() ?? saved;
    const errors: string[] = [];
    const t0 = performance.now();
    await app.start();
    await until(() => store.synced && store.engine.ready, 'ready', 15_000);
    const m = saved.metrics;
    if (!afterReload) {
        m.start_heap_mb = heapMb();
        m.start_nodes = nodeCount();
    } else {
        m.restore_ms = Date.now() - saved.reloadAt;
        m.restored_items = store.items.length;
        m.restored_nodes = nodeCount();
        if (store.items.length !== saved.items) errors.push(`restored ${store.items.length} of ${saved.items} items`);
    }
    let deltas = 0;
    bridge.on('assistant.message_delta', () => { deltas += 1; });
    const count = afterReload ? n - saved.turns : Math.ceil(n / 2);
    const tStream = performance.now();
    for (let i = 0; i < count; i += 1) {
        const ts = performance.now();
        chat.input.value = `turn ${saved.turns + 1}`;
        chat.input.dispatchEvent(new Event('input'));
        await chat.submit();
        try {
            await until(() => store.phase === 'idle' || store.phase === 'error', `turn ${saved.turns + 1}`, 20_000);
        } catch (e) {
            errors.push(String(e));
            break;
        }
        if (store.lastOutcome !== 'completed') errors.push(`turn ${saved.turns + 1}: ${store.lastOutcome}`);
        saved.turnMs.push(Math.round(performance.now() - ts));
        saved.turns += 1;
    }
    const streamSec = (performance.now() - tStream) / 1000;
    const tag = afterReload ? 'b' : 'a';
    m[`${tag}_deltas_per_sec`] = Math.round(deltas / streamSec);
    m[`${tag}_heap_mb_after_turns`] = heapMb();
    m[`${tag}_nodes_after_turns`] = nodeCount();
    m[`${tag}_items`] = store.items.length;
    m[`${tag}_rendered`] = chat.renderedCount;
    const handlers = bridge.handlerCount();
    const tSwitch = performance.now();
    for (let i = 0; i < 300; i += 1) app.navigate(i % 2 === 0 ? 'settings' : 'chat');
    app.navigate('chat');
    await sleep(100);
    m[`${tag}_switch_300_ms`] = Math.round(performance.now() - tSwitch);
    m[`${tag}_nodes_after_switch`] = nodeCount();
    if (bridge.handlerCount() !== handlers) errors.push('handlers accumulated while switching');
    if (chat.renderedCount !== store.items.length) errors.push('rendered elements != items');

    if (!afterReload) {
        saved.items = store.items.length;
        saved.reloadAt = Date.now();
        saved.metrics = m;
        if (errors.length) saved.metrics.errors_before_reload = errors.length;
        replaceWithState(`selftest.html?soak=${n}&phase=after-reload`, saved);
        return;
    }
    const before = store.conversationId;
    await app.controller.newConversation();
    await until(() => store.conversationId !== before && store.items.length === 0, 'new chat');
    await sleep(200);
    m.after_new_chat_nodes = nodeCount();
    m.after_new_chat_heap_mb = heapMb();
    m.total_s = Math.round((performance.now() - t0) / 100) / 10;
    const sorted = [...saved.turnMs].sort((a, b) => a - b);
    m.turn_ms_median = sorted[Math.floor(sorted.length / 2)] ?? -1;
    m.turn_ms_p95 = sorted[Math.floor(sorted.length * 0.95)] ?? -1;
    m.invalid_inbound = bridge.invalidMessages;
    m.gaps = bridge.gaps;
    if ((saved.metrics.errors_before_reload ?? 0) > 0) errors.push('errors before the reload');
    const ok = errors.length === 0 && saved.turns === n;
    await bridge.request('selftest.report', {
        ok, summary: `soak: ${saved.turns}/${n} turns, ${errors.length} errors`, details: { metrics: m, errors },
    });
}

void run();
