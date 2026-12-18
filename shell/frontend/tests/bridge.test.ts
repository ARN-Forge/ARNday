// ShellBridgeClient + MockTransport + MockBackend + AssistantController:
// command/event lifecycle on the frontend side, without a browser (M2 + M3).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { AssistantController } from '../src/assistant.ts';
import { MockBackend, type MockBackendOptions } from '../src/mock-backend.ts';
import { CommandError, ShellBridgeClient } from '../src/shellbridge.ts';
import { MockTransport, type MockPeer } from '../src/transport.ts';

const tick = () => new Promise<void>((r) => setTimeout(r, 0));
export async function until(pred: () => boolean, ms = 2000): Promise<void> {
    const end = Date.now() + ms;
    while (!pred()) {
        if (Date.now() > end) throw new Error('timeout');
        await new Promise<void>((r) => setTimeout(r, 2));
    }
}

async function setup(opts: MockBackendOptions = {}) {
    const backend = new MockBackend(opts);
    const transport = new MockTransport(backend);
    const bridge = new ShellBridgeClient(transport, 500);
    const ctl = new AssistantController(bridge, undefined, { retryDelaysMs: [5], maxConnectAttempts: 10 });
    await ctl.connect();
    await until(() => ctl.store.synced && ctl.store.engine.ready);
    return { backend, transport, bridge, ctl, store: ctl.store };
}

const ev = (type: string, payload: unknown, seq: number) =>
    ({ protocol_version: 1, message_id: `x-${seq}`, type, payload, seq });

describe('MockTransport', () => {
    test('delivers asynchronously and clones messages', async () => {
        const got: unknown[] = [];
        const peer: MockPeer = { receive: (m, reply) => reply({ echo: m }) };
        const t = new MockTransport(peer);
        t.onMessage((raw) => got.push(raw));
        const original = { a: 1 };
        t.send(original);
        assert.equal(got.length, 0, 'not synchronous');
        await until(() => got.length === 1);
        original.a = 2;
        assert.deepEqual(got[0], { echo: { a: 1 } }, 'no shared references');
    });
});

describe('ShellBridgeClient', () => {
    test('correlates command.result by message_id and uses unique ids', async () => {
        const { bridge, transport } = await setup();
        await bridge.request('settings.get', {});
        await bridge.request('conversation.sync', {});
        const ids = transport.sent.map((m) => (m as { message_id: string }).message_id);
        assert.equal(new Set(ids).size, ids.length, 'ids are unique');
        assert.ok(ids.every((id) => /^[A-Za-z0-9_.:-]{1,64}$/.test(id)), 'ids match the protocol syntax');
    });

    test('a failed command rejects with the backend code', async () => {
        const { bridge } = await setup();
        await assert.rejects(bridge.request('confirmation.respond', { confirmation_id: 'nope', turn_id: 1, approved: true }),
            (e: unknown) => e instanceof CommandError && e.code === 'not_pending');
    });

    test('a duplicate message_id is refused by the backend', async () => {
        const { bridge } = await setup();
        await bridge.request('settings.get', {}, 'fixed-id');
        await assert.rejects(bridge.request('settings.get', {}, 'fixed-id'),
            (e: unknown) => e instanceof CommandError && e.code === 'duplicate_message');
    });

    test('times out when no result arrives', async () => {
        const silent = new MockTransport({ receive: () => undefined });
        const bridge = new ShellBridgeClient(silent, 30);
        await assert.rejects(bridge.request('settings.get', {}), (e: unknown) => e instanceof CommandError && e.code === 'timeout');
        assert.equal(bridge.pendingCount, 0, 'no pending entry left behind');
    });

    test('a throwing transport rejects instead of hanging', async () => {
        const bridge = new ShellBridgeClient({ name: 'mock', send: () => { throw new Error('gone'); }, onMessage: () => undefined }, 1000);
        await assert.rejects(bridge.request('settings.get', {}), (e: unknown) => e instanceof CommandError && e.code === 'transport');
        assert.equal(bridge.pendingCount, 0);
    });

    test('invalid inbound messages are dropped and counted', async () => {
        const { bridge, transport } = await setup();
        let delivered = 0;
        bridge.on('assistant.done', () => { delivered += 1; });
        const before = bridge.invalidMessages;
        transport.deliver({ protocol_version: 1, message_id: 'x', type: 'assistant.done', payload: { turn_id: 'one', status: 'completed' } });
        transport.deliver({ protocol_version: 9, message_id: 'x', type: 'assistant.done', payload: { turn_id: 1, status: 'completed' } });
        transport.deliver('<script>alert(1)</script>');
        await until(() => bridge.invalidMessages === before + 3);
        assert.equal(delivered, 0);
    });

    test('oversized commands are refused before sending', async () => {
        const { bridge, transport } = await setup();
        const before = transport.sent.length;
        await assert.rejects(bridge.request('assistant.submit', { text: 'x'.repeat(70_000) }),
            (e: unknown) => e instanceof CommandError && e.code === 'too_large');
        assert.equal(transport.sent.length, before);
    });

    test('seq: stale messages are dropped, gaps are reported', async () => {
        const transport = new MockTransport({ receive: () => undefined });
        const bridge = new ShellBridgeClient(transport, 100);
        const seen: number[] = [];
        const gaps: Array<[number, number]> = [];
        bridge.on('assistant.progress', (_p, e) => seen.push(e.seq ?? -1));
        bridge.onGap((a, b) => gaps.push([a, b]));
        for (const s of [5, 6, 6, 4, 9, 10]) transport.deliver(ev('assistant.progress', { turn_id: null, text: 't' }, s));
        await until(() => seen.length === 4);
        assert.deepEqual(seen, [5, 6, 9, 10], 'replayed 6 and old 4 dropped');
        assert.equal(bridge.staleMessages, 2);
        assert.deepEqual(gaps, [[7, 9]], 'one gap 7..8 reported');
    });
});

describe('AssistantController lifecycle', () => {
    test('connect -> app.initialized + snapshot', async () => {
        const { store, ctl } = await setup();
        assert.equal(ctl.connection, 'connected');
        assert.equal(store.synced, true);
        assert.ok(store.conversationId.startsWith('c-mock-'));
    });

    test('reconnect: app.ready is retried until the backend answers', async () => {
        const { ctl, transport } = await setup({ answerReadyFrom: 3 });
        assert.equal(ctl.connection, 'connected');
        assert.equal(transport.sent.filter((m) => (m as { type: string }).type === 'app.ready').length, 3);
    });

    test('offline after the retry budget', async () => {
        const transport = new MockTransport({ receive: () => undefined });
        const ctl = new AssistantController(new ShellBridgeClient(transport, 10), undefined, { retryDelaysMs: [1], maxConnectAttempts: 3 });
        assert.equal(await ctl.connect(), false);
        assert.equal(ctl.connection, 'offline');
    });

    test('submit -> streaming -> done', async () => {
        const { ctl, store } = await setup();
        const r = await ctl.submit('hello');
        assert.equal(r.ok, true);
        await until(() => store.phase === 'idle' && store.lastOutcome === 'completed');
        const answer = store.items.find((i) => i.kind === 'assistant');
        assert.ok(answer && answer.kind === 'assistant' && answer.text === 'You said: hello' && answer.status === 'completed');
        const user = store.items.find((i) => i.kind === 'user');
        assert.ok(user && user.kind === 'user' && user.status === 'completed' && user.in_context);
        assert.equal(store.activeTurn, null);
    });

    test('Stop cancels the active turn (outcome cancelled, not failed)', async () => {
        const { ctl, store } = await setup({ chunkDelayMs: 20 });
        await ctl.submit('a long answer please');
        await until(() => store.activeTurn !== null);
        await ctl.cancel();
        assert.equal(store.phase === 'cancelling' || store.phase === 'idle', true);
        await until(() => store.phase === 'idle');
        assert.equal(store.lastOutcome, 'cancelled');
        const user = store.items.find((i) => i.kind === 'user');
        assert.ok(user && user.kind === 'user' && user.status === 'cancelled' && !user.in_context);
    });

    test('confirmation: approve -> tool -> done; second click ignored', async () => {
        const { ctl, store, transport } = await setup();
        await ctl.submit('remember this');
        await until(() => store.phase === 'waiting_confirmation');
        const card = store.items.find((i) => i.kind === 'confirmation');
        assert.ok(card && card.kind === 'confirmation');
        const first = ctl.respond(card, true);
        assert.equal(await ctl.respond(card, true), false, 'double click ignored');
        assert.equal(await first, true);
        await until(() => store.phase === 'idle');
        assert.equal(transport.sent.filter((m) => (m as { type: string }).type === 'confirmation.respond').length, 1);
        assert.equal(card.status, 'approved');
        assert.ok(store.items.some((i) => i.kind === 'tool' && i.status === 'completed'));
        assert.equal(store.lastOutcome, 'completed');
    });

    test('confirmation: reject', async () => {
        const { ctl, store } = await setup();
        await ctl.submit('remember that');
        await until(() => store.phase === 'waiting_confirmation');
        const card = store.items.find((i) => i.kind === 'confirmation');
        assert.ok(card && card.kind === 'confirmation');
        await ctl.respond(card, false);
        await until(() => store.phase === 'idle');
        assert.equal(card.status, 'rejected');
        assert.ok(!store.items.some((i) => i.kind === 'tool'));
    });

    test('Stop at the confirmation closes the card as cancelled', async () => {
        const { ctl, store } = await setup();
        await ctl.submit('remember that');
        await until(() => store.phase === 'waiting_confirmation');
        await ctl.cancel();
        await until(() => store.phase === 'idle');
        const card = store.items.find((i) => i.kind === 'confirmation');
        assert.ok(card && card.kind === 'confirmation' && card.status === 'canceled');
    });

    test('a stale card answer is reported on the card, not as a turn error', async () => {
        const { ctl, store, bridge } = await setup({ chunkDelayMs: 40 });
        await ctl.submit('remember x');
        await until(() => store.phase === 'waiting_confirmation');
        const card = store.items.find((i) => i.kind === 'confirmation');
        assert.ok(card && card.kind === 'confirmation');
        // Someone else (another page instance) answered first.
        await bridge.request('confirmation.respond', { confirmation_id: card.confirmation_id, turn_id: card.turn_id, approved: false });
        const stale = { ...card, status: 'pending' as const };   // what a stale view still shows
        assert.equal(await ctl.respond(stale, true), false);
        assert.equal(ctl.answering.get(card.confirmation_id), 'This request already ended.');
        await until(() => store.phase === 'idle');
        assert.notEqual(store.phase, 'error');
    });

    test('errors are shown but do not end the turn; only done does', async () => {
        const { ctl, store } = await setup();
        await ctl.submit('please fail');
        await until(() => store.phase !== 'sending');
        await until(() => store.phase === 'error');
        assert.equal(store.lastError?.code, 'rate_limited');
        assert.equal(store.lastOutcome, 'failed');
        assert.ok(store.items.some((i) => i.kind === 'error'));
        // error is not busy: the next prompt works
        assert.equal((await ctl.submit('hello again')).ok, true);
        await until(() => store.phase === 'idle');
    });

    test('a second submit while busy is refused client-side', async () => {
        const { ctl, store, transport } = await setup();
        await ctl.submit('remember z');
        await until(() => store.phase === 'waiting_confirmation');
        const before = transport.sent.length;
        const r = await ctl.submit('another');
        assert.equal(r.ok, false);
        assert.equal(transport.sent.length, before);
        await ctl.cancel();
        await until(() => store.phase === 'idle');
    });

    test('a refused submit marks the message "not sent" and resets the phase', async () => {
        const { ctl, store, bridge } = await setup();
        // Force a refusal: switch to a provider without a key behind the store's back.
        await bridge.request('settings.update', { selected_provider: 'gemini' });
        store.engine = { state: 'ready', ready: true };            // the UI believes it is ready
        const r = await ctl.submit('hi');
        assert.equal(r.ok, false);
        assert.equal(r.error?.code, 'engine_not_ready');
        assert.ok(store.items.some((i) => i.kind === 'local_user' && i.status === 'not_sent'));
        assert.equal(store.phase, 'idle');
    });

    test('new conversation: reset snapshot with a new id', async () => {
        const { ctl, store } = await setup();
        await ctl.submit('hello');
        await until(() => store.phase === 'idle');
        const before = store.conversationId;
        assert.equal(await ctl.newConversation(), true);
        await until(() => store.conversationId !== before);
        assert.equal(store.items.length, 0);
    });

    test('a seq gap triggers conversation.sync and the snapshot repairs the view', async () => {
        // seq 3..: drop one delta of the first answer.
        const { ctl, store, transport, bridge } = await setup({ dropSeqs: [8] });
        await ctl.submit('hello');
        await until(() => store.phase === 'idle');
        await until(() => ctl.connection === 'connected' && bridge.gaps >= 1);
        assert.ok(transport.sent.some((m) => (m as { type: string }).type === 'conversation.sync'), 'sync requested');
        const answer = store.items.find((i) => i.kind === 'assistant');
        assert.ok(answer && answer.kind === 'assistant' && answer.text === 'You said: hello', 'full text after resync');
        await tick();
    });

    test('dispose removes every subscription', async () => {
        const { ctl, bridge } = await setup();
        assert.ok(bridge.handlerCount() > 0);
        ctl.dispose();
        assert.equal(bridge.handlerCount(), 0);
    });
});
