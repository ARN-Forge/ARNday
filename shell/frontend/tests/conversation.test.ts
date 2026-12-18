// ConversationStore: live events, stale events, snapshot restore, bounds.

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { ConversationStore, type Change } from '../src/conversation.ts';
import type { InboundEvent, Snapshot } from '../src/protocol.ts';

let seq = 0;
const ev = (type: string, payload: unknown): InboundEvent =>
    ({ protocol_version: 1, message_id: `b-${++seq}`, type, payload, seq }) as unknown as InboundEvent;
const engine = { state: 'ready', ready: true, provider: 'Mock', model: 'm' } as const;
const snap = (over: Partial<Snapshot> = {}): Snapshot => ({
    reason: 'ready', conversation_id: 'c-1', revision: 1, items: [], truncated: false, active_turn: null,
    context_turns: 0, engine, ...over,
});

function fresh() {
    const s = new ConversationStore();
    const changes: Change[] = [];
    s.subscribe((c) => changes.push(c));
    s.applySnapshot(snap());
    return { s, changes };
}
function startTurn(s: ConversationStore, turn: number, text = 'q') {
    const req = `f-${turn}`;
    s.addLocalUser(req, text);
    s.handle(ev('assistant.started', { turn_id: turn, request_id: req }));
}

describe('ConversationStore live events', () => {
    test('a delta changes one item only (no list re-render)', () => {
        const { s, changes } = fresh();
        startTurn(s, 1, 'hello');
        changes.length = 0;
        s.handle(ev('assistant.message_delta', { turn_id: 1, text: 'Hel' }));
        s.handle(ev('assistant.message_delta', { turn_id: 1, text: 'lo' }));
        assert.deepEqual(changes.map((c) => c.kind), ['add', 'text', 'state', 'text']);
        const a = s.items[1];
        assert.ok(a && a.kind === 'assistant' && a.text === 'Hello');
    });

    test('text, tool, text become separate segments in order', () => {
        const { s } = fresh();
        startTurn(s, 1);
        s.handle(ev('assistant.message_delta', { turn_id: 1, text: 'Let me check.' }));
        s.handle(ev('tool.started', { turn_id: 1, call_id: 'c1', name: 'clock' }));
        s.handle(ev('tool.finished', { turn_id: 1, call_id: 'c1', name: 'clock', status: 'completed' }));
        s.handle(ev('assistant.message_delta', { turn_id: 1, text: 'It is noon.' }));
        s.handle(ev('assistant.done', { turn_id: 1, status: 'completed' }));
        assert.deepEqual(s.items.map((i) => i.kind), ['user', 'assistant', 'tool', 'assistant']);
        assert.equal(s.phase, 'idle');
        assert.ok(s.items.every((i) => !('status' in i) || ['completed'].includes(String(i.status))));
    });

    test('non-streamed answer from message_completed', () => {
        const { s } = fresh();
        startTurn(s, 1);
        s.handle(ev('assistant.message_completed', { turn_id: 1, text: 'Whole.' }));
        s.handle(ev('assistant.message_completed', { turn_id: 1, text: 'Whole.' }));
        assert.equal(s.items.filter((i) => i.kind === 'assistant').length, 1);
    });

    test('events of other / finished turns are ignored', () => {
        const { s } = fresh();
        startTurn(s, 2);
        s.handle(ev('assistant.done', { turn_id: 2, status: 'completed' }));
        const n = s.items.length;
        s.handle(ev('assistant.message_delta', { turn_id: 2, text: 'late' }));
        s.handle(ev('assistant.message_delta', { turn_id: 7, text: 'intruder' }));
        s.handle(ev('tool.started', { turn_id: 7, call_id: 'x', name: 'x' }));
        s.handle(ev('confirmation.requested', { turn_id: 7, confirmation_id: 'k', call_id: 'x', tool_name: 't', summary: 's', changes_state: true, preview: null }));
        s.handle(ev('assistant.done', { turn_id: 7, status: 'failed' }));
        s.handle(ev('assistant.started', { turn_id: 2, request_id: 'f-2' }));   // duplicate
        assert.equal(s.items.length, n);
        assert.equal(s.phase, 'idle');
    });

    test('an error is shown but only done ends the turn', () => {
        const { s } = fresh();
        startTurn(s, 1);
        s.handle(ev('assistant.error', { turn_id: 1, code: 'network', message: 'down', retryable: true, stage: 'Prompt' }));
        assert.equal(s.phase, 'thinking');
        assert.equal(s.lastError?.code, 'network');
        s.handle(ev('assistant.done', { turn_id: 1, status: 'failed' }));
        assert.equal(s.phase, 'error');
        const u = s.items[0];
        assert.ok(u && u.kind === 'user' && u.status === 'failed' && !u.in_context);
    });

    test('done closes running tools and pending cards', () => {
        const { s } = fresh();
        startTurn(s, 1);
        s.handle(ev('tool.started', { turn_id: 1, call_id: 'c', name: 'x' }));
        s.handle(ev('confirmation.requested', { turn_id: 1, confirmation_id: 'k', call_id: 'c2', tool_name: 't', summary: 's', changes_state: true, preview: null }));
        assert.equal(s.pendingConfirmation, 'k');
        s.handle(ev('assistant.done', { turn_id: 1, status: 'cancelled' }));
        assert.deepEqual(s.items.filter((i) => i.kind === 'tool' || i.kind === 'confirmation').map((i) => (i as { status: string }).status),
                         ['canceled', 'canceled']);
        assert.equal(s.pendingConfirmation, null);
        assert.equal(s.lastOutcome, 'cancelled');
    });

    test('context_turn_ids mark trimmed turns', () => {
        const { s } = fresh();
        for (const t of [1, 2, 3]) {
            startTurn(s, t);
            s.handle(ev('assistant.done', { turn_id: t, status: 'completed' }));
        }
        s.handle(ev('conversation.updated', { reason: 'turn_completed', turn_id: 3, context_turn_ids: [2, 3] }));
        assert.deepEqual(s.items.filter((i) => i.kind === 'user').map((i) => (i as { in_context: boolean }).in_context), [false, true, true]);
    });

    test('a refused submit', () => {
        const { s } = fresh();
        s.addLocalUser('f-9', 'hi');
        assert.equal(s.phase, 'sending');
        s.rejectLocalUser('f-9', { code: 'busy', message: 'busy' });
        assert.equal(s.phase, 'idle');
        assert.ok(s.items[0]?.kind === 'local_user' && s.items[0].status === 'not_sent');
    });

    test('bounded: oldest whole turns are dropped, never the active one', () => {
        const s = new ConversationStore(6);
        const removed: string[] = [];
        s.subscribe((c) => { if (c.kind === 'remove') removed.push(...c.ids); });
        s.applySnapshot(snap());
        for (let t = 1; t <= 5; t += 1) {
            startTurn(s, t);
            s.handle(ev('assistant.message_delta', { turn_id: t, text: 'a' }));
            s.handle(ev('assistant.done', { turn_id: t, status: 'completed' }));
        }
        assert.ok(s.items.length <= 6 && s.truncated);
        assert.equal(s.items[0]?.kind, 'user', 'starts at a turn boundary');
        assert.ok(removed.length >= 4);
    });
});

describe('ConversationStore snapshots', () => {
    test('restores a running turn with a pending card and open text segment', () => {
        const s = new ConversationStore();
        s.applySnapshot(snap({
            items: [
                { id: 'i-1', kind: 'user', turn_id: 4, text: 'remember', status: 'active', in_context: true, created_at: 1 },
                { id: 'i-2', kind: 'assistant', turn_id: 4, text: 'Let me', status: 'streaming', created_at: 2 },
            ],
            active_turn: { turn_id: 4, phase: 'responding', confirmation_id: null },
        }));
        assert.equal(s.phase, 'responding');
        assert.equal(s.activeTurn, 4);
        s.handle(ev('assistant.message_delta', { turn_id: 4, text: ' note that.' }));
        assert.equal(s.items.length, 2, 'continues the restored segment');
        assert.equal((s.items[1] as { text: string }).text, 'Let me note that.');
        s.handle(ev('confirmation.requested', { turn_id: 4, confirmation_id: 'k', call_id: 'c', tool_name: 't', summary: 's', changes_state: true, preview: null }));
        assert.equal(s.phase, 'waiting_confirmation');
    });

    test('a snapshot replaces everything (stale view repaired) and keeps unsent local messages', () => {
        const { s, changes } = fresh();
        startTurn(s, 1);
        s.handle(ev('assistant.message_delta', { turn_id: 1, text: 'partial' }));
        s.addLocalUser('f-x', 'queued');   // not answered yet
        changes.length = 0;
        s.applySnapshot(snap({
            reason: 'sync', revision: 9,
            items: [{ id: 'i-1', kind: 'user', turn_id: 1, text: 'q', status: 'completed', in_context: true, created_at: 1 },
                    { id: 'i-2', kind: 'assistant', turn_id: 1, text: 'partial and complete', status: 'completed', created_at: 2 }],
        }));
        assert.equal(changes[0]?.kind, 'reset');
        assert.equal(s.items.length, 3);
        assert.equal(s.items[2]?.kind, 'local_user');
        assert.equal(s.phase, 'sending');
        assert.equal(s.revision, 9);
    });

    test('reset snapshot clears errors', () => {
        const { s } = fresh();
        s.lastError = { code: 'x', message: 'y' };
        s.applySnapshot(snap({ reason: 'reset', conversation_id: 'c-2' }));
        assert.equal(s.lastError, null);
        assert.equal(s.conversationId, 'c-2');
    });

    test('notices are only added once synced', () => {
        const s = new ConversationStore();
        s.handle(ev('conversation.notice', { notice: 'restored', text: 'x' }));
        assert.equal(s.items.length, 0);
        s.applySnapshot(snap());
        s.handle(ev('conversation.notice', { notice: 'restored', text: 'x' }));
        assert.equal(s.items.length, 1);
    });
});
