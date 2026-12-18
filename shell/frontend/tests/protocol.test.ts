// Inbound-event validation and command construction (ShellBridge v1, TS side).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, readdirSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { PROTOCOL_VERSION, apiKeyProblem, makeCommand, parseEvent } from '../src/protocol.ts';

const ev = (type: string, payload: unknown, extra: Record<string, unknown> = {}) =>
    ({ protocol_version: 1, message_id: 'b-1', type, payload, ...extra });

describe('parseEvent', () => {
    test('accepts well-formed events', () => {
        assert.ok(parseEvent(ev('assistant.message_delta', { turn_id: 3, text: 'hi' })));
        assert.ok(parseEvent(ev('assistant.done', { turn_id: 3, status: 'cancelled' })));
        assert.ok(parseEvent(ev('command.result', { ok: true }, { in_reply_to: 'f-1' })));
        assert.ok(parseEvent(ev('command.result', { ok: false, error: { code: 'busy', message: 'x' } })));
        assert.ok(parseEvent(ev('assistant.progress', { turn_id: null, text: 'Session reset.' })));
        assert.ok(parseEvent(ev('confirmation.requested', { turn_id: 1, confirmation_id: 'c', call_id: 'k',
            tool_name: 'memory_note', summary: 's', changes_state: true, preview: { a: 1 } })));
    });

    test('rejects wrong versions, envelopes and unknown types', () => {
        assert.equal(parseEvent(ev('assistant.done', { turn_id: 1, status: 'completed' }, { protocol_version: 2 })), null);
        assert.equal(parseEvent({ message_id: 'b', type: 'engine.status', payload: {} }), null);
        assert.equal(parseEvent(ev('eval', {})), null);
        assert.equal(parseEvent(ev('assistant.submit', { text: 'x' })), null, 'a command type is not an event');
        assert.equal(parseEvent(ev('__proto__', {})), null);
        assert.equal(parseEvent(ev('engine.status', [])), null);
        assert.equal(parseEvent({ ...ev('engine.status', { state: 'ready', ready: true }), message_id: '<x>' }), null);
        assert.equal(parseEvent(ev('command.result', { ok: true }, { in_reply_to: 5 })), null);
        for (const bad of [null, undefined, 42, 'x', [], {}]) assert.equal(parseEvent(bad), null);
    });

    test('rejects missing fields and wrong types', () => {
        assert.equal(parseEvent(ev('assistant.message_delta', { text: 'no turn' })), null);
        assert.equal(parseEvent(ev('assistant.message_delta', { turn_id: '3', text: 'x' })), null);
        assert.equal(parseEvent(ev('assistant.message_delta', { turn_id: 0, text: 'x' })), null);
        assert.equal(parseEvent(ev('assistant.message_delta', { turn_id: 1.5, text: 'x' })), null);
        assert.equal(parseEvent(ev('assistant.done', { turn_id: 1, status: 'exploded' })), null);
        assert.equal(parseEvent(ev('command.result', { ok: false })), null, 'a failure needs an error');
        assert.equal(parseEvent(ev('engine.status', { state: 'flying', ready: true })), null);
        assert.equal(parseEvent(ev('confirmation.requested', { turn_id: 1, confirmation_id: '', call_id: 'k',
            tool_name: 't', summary: 's', changes_state: true })), null);
    });

    test('M3: seq, snapshot, notice', () => {
        assert.ok(parseEvent(ev('engine.status', { state: 'ready', ready: true }, { seq: 7 })));
        for (const bad of [0, -1, 1.5, '3', null]) {
            assert.equal(parseEvent(ev('engine.status', { state: 'ready', ready: true }, { seq: bad })), null, `seq ${String(bad)}`);
        }
        const item = { id: 'i-1', kind: 'user', turn_id: 1, text: 'hi', status: 'completed', in_context: true, created_at: 1 };
        const snapshot = { reason: 'ready', conversation_id: 'c-1', revision: 3, items: [item], truncated: false,
                           active_turn: { turn_id: 2, phase: 'waiting_confirmation', confirmation_id: 'k' }, context_turns: 1,
                           engine: { state: 'ready', ready: true } };
        assert.ok(parseEvent(ev('conversation.snapshot', snapshot)));
        assert.ok(parseEvent(ev('conversation.snapshot', { ...snapshot, active_turn: null, context_turns: null })));
        assert.equal(parseEvent(ev('conversation.snapshot', { ...snapshot, items: [{ ...item, kind: 'html' }] })), null, 'unknown item kind');
        assert.equal(parseEvent(ev('conversation.snapshot', { ...snapshot, items: [{ ...item, id: '' }] })), null, 'empty id');
        assert.equal(parseEvent(ev('conversation.snapshot', { ...snapshot, items: [{ ...item, in_context: 'yes' }] })), null);
        assert.equal(parseEvent(ev('conversation.snapshot', { ...snapshot, active_turn: { turn_id: 2, phase: 'dancing', confirmation_id: null } })), null);
        assert.equal(parseEvent(ev('conversation.snapshot', { ...snapshot, items: {} })), null);
        assert.ok(parseEvent(ev('conversation.notice', { notice: 'restored', text: 'x' })));
        assert.ok(parseEvent(ev('conversation.updated', { reason: 'turn_completed', turn_id: 1, context_turn_ids: [1, 2] })));
        assert.equal(parseEvent(ev('conversation.updated', { reason: 'turn_completed', context_turn_ids: ['1'] })), null);
    });

    test('apiKeyProblem mirrors the backend rule', () => {
        assert.equal(apiKeyProblem('sk-or-v1-abc_DEF.123~'), null);
        for (const bad of ['', 'has space', 'tab\tx', 'quote"x', 'back\\slash', 'ключ', 'x'.repeat(1025)]) {
            assert.notEqual(apiKeyProblem(bad), null, JSON.stringify(bad));
        }
    });

    test('makeCommand builds a versioned envelope', () => {
        const c = makeCommand('assistant.submit', { text: 'hi' }, 'f-1');
        assert.deepEqual(c, { protocol_version: PROTOCOL_VERSION, message_id: 'f-1', type: 'assistant.submit', payload: { text: 'hi' } });
    });
});

describe('frontend has no code/HTML injection sinks', () => {
    test('src/ uses textContent only', () => {
        const dir = join(fileURLToPath(new URL('.', import.meta.url)), '..', 'src');
        const sinks = [/\.innerHTML\s*=/, /\.outerHTML\s*=/, /insertAdjacentHTML/, /document\.write/, /\beval\s*\(/,
                       /new\s+Function\s*\(/, /setTimeout\(\s*['"`]/, /\bimport\s*\(/];
        for (const f of readdirSync(dir)) {
            const code = readFileSync(join(dir, f), 'utf8');
            for (const re of sinks) assert.ok(!re.test(code), `${re} in ${f}`);
        }
    });

    test('no browser storage or URL writes outside the e2e self-test page', () => {
        const dir = join(fileURLToPath(new URL('.', import.meta.url)), '..', 'src');
        for (const f of readdirSync(dir)) {
            if (f === 'selftest.ts') continue;
            const code = readFileSync(join(dir, f), 'utf8');
            for (const re of [/localStorage/, /sessionStorage/, /indexedDB/, /document\.cookie/, /location\.(href|search|hash)\s*=/,
                              /location\.(assign|replace)\(/, /history\.(push|replace)State/, /console\.(log|info|debug)/]) {
                assert.ok(!re.test(code), `${re} in ${f}`);
            }
        }
    });

    test('the page CSP forbids inline/eval script and network access', () => {
        const html = readFileSync(join(fileURLToPath(new URL('.', import.meta.url)), '..', 'public', 'index.html'), 'utf8');
        const csp = /Content-Security-Policy"\s*content="([^"]+)"/.exec(html)?.[1] ?? '';
        assert.ok(csp.includes("default-src 'none'") && csp.includes("script-src 'self'"), csp);
        assert.ok(csp.includes("connect-src 'none'") && !csp.includes('unsafe-'), csp);
        assert.ok(!/<script>[^<]/.test(html) && !/\son[a-z]+\s*=/.test(html), 'no inline script or handlers');
    });
});
