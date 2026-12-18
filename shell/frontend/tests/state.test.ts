// The turn state machine (state.ts).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { isBusy, next, PHASE_LABEL, type Phase, type Signal } from '../src/state.ts';

const run = (start: Phase, signals: Signal[]): Phase => signals.reduce(next, start);

describe('turn state machine', () => {
    test('happy path with a tool and a confirmation', () => {
        assert.equal(run('idle', [
            { type: 'submit' }, { type: 'started' }, { type: 'delta' }, { type: 'confirmation_requested' },
        ]), 'waiting_confirmation');
        assert.equal(run('waiting_confirmation', [
            { type: 'confirmation_resolved' }, { type: 'tool_started' },
        ]), 'running_tool');
        assert.equal(run('running_tool', [{ type: 'tool_finished' }, { type: 'delta' }]), 'responding');
        assert.equal(next('responding', { type: 'done', status: 'completed' }), 'idle');
    });

    test('done is the only end of a turn; cancel and failure differ', () => {
        for (const p of ['sending', 'thinking', 'responding', 'running_tool', 'waiting_confirmation', 'cancelling'] as Phase[]) {
            assert.equal(next(p, { type: 'done', status: 'completed' }), 'idle', p);
            assert.equal(next(p, { type: 'done', status: 'cancelled' }), 'idle', p);
            assert.equal(next(p, { type: 'done', status: 'failed' }), 'error', p);
        }
        // there is no "error" signal: assistant.error does not move the machine
        assert.equal(isBusy('error'), false);
        assert.equal(next('error', { type: 'submit' }), 'sending');
        assert.equal(next('error', { type: 'dismiss' }), 'idle');
    });

    test('cancelling is sticky until done', () => {
        const p = run('thinking', [{ type: 'cancel' }, { type: 'delta' }, { type: 'tool_started' },
                                    { type: 'confirmation_requested' }, { type: 'confirmation_resolved' }]);
        assert.equal(p, 'cancelling');
        assert.equal(next(p, { type: 'done', status: 'cancelled' }), 'idle');
    });

    test('disallowed transitions keep the phase (late / duplicate events)', () => {
        assert.equal(next('idle', { type: 'delta' }), 'idle');
        assert.equal(next('idle', { type: 'done', status: 'failed' }), 'idle');
        assert.equal(next('idle', { type: 'started' }), 'idle');
        assert.equal(next('thinking', { type: 'submit' }), 'thinking');
        assert.equal(next('waiting_confirmation', { type: 'delta' }), 'waiting_confirmation');
        assert.equal(next('idle', { type: 'cancel' }), 'idle');
        assert.equal(next('sending', { type: 'rejected', failed: false }), 'idle');
        assert.equal(next('thinking', { type: 'rejected', failed: false }), 'thinking');
    });

    test('restore (snapshot) sets any phase', () => {
        assert.equal(next('idle', { type: 'restore', phase: 'waiting_confirmation' }), 'waiting_confirmation');
        assert.equal(next('responding', { type: 'restore', phase: 'idle' }), 'idle');
    });

    test('every phase has a label', () => {
        for (const p of ['idle', 'sending', 'thinking', 'responding', 'running_tool', 'waiting_confirmation', 'cancelling', 'error'] as Phase[]) {
            assert.ok(PHASE_LABEL[p].length > 0);
        }
    });
});
