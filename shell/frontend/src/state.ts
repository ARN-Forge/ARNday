// SPDX-License-Identifier: MIT
//
// state.ts — the assistant's turn state machine (M3).
//
//   idle ──submit──▶ sending ──started──▶ thinking ⇄ responding
//                      │                     │  ▲        │
//                   rejected            tool_started  tool_finished / confirmation_resolved
//                      ▼                     ▼  │        ▼
//                    idle / error       running_tool   waiting_confirmation
//
//   any busy phase ──cancel──▶ cancelling (sticky: later turn events keep it)
//   any busy phase ──done──▶ idle (completed / cancelled) | error (failed)
//   error ──submit──▶ sending, error ──dismiss──▶ idle
//
// `assistant.done` is the ONLY end of a turn: an `assistant.error` is shown but
// changes no phase. A cancelled turn ends in idle with outcome "cancelled",
// which the UI shows differently from a failure. Disallowed transitions are
// ignored (the phase stays), so a late or duplicate event cannot corrupt the
// state. A snapshot restores the phase directly (`restore`).

import type { TurnPhase } from './protocol.ts';

export type Phase = 'idle' | 'sending' | TurnPhase | 'error';

export type Signal =
    | { type: 'submit' }
    | { type: 'rejected'; failed: boolean }
    | { type: 'started' }
    | { type: 'delta' }
    | { type: 'tool_started' }
    | { type: 'tool_finished' }
    | { type: 'confirmation_requested' }
    | { type: 'confirmation_resolved' }
    | { type: 'cancel' }
    | { type: 'done'; status: 'completed' | 'cancelled' | 'failed' }
    | { type: 'dismiss' }
    | { type: 'restore'; phase: Phase };

const BUSY: ReadonlySet<Phase> = new Set<Phase>(['sending', 'thinking', 'responding', 'running_tool', 'waiting_confirmation', 'cancelling']);
const IN_TURN: ReadonlySet<Phase> = new Set<Phase>(['thinking', 'responding', 'running_tool', 'waiting_confirmation']);

export function isBusy(p: Phase): boolean {
    return BUSY.has(p);
}

/** The next phase, or the same phase when the signal is not allowed now. */
export function next(phase: Phase, s: Signal): Phase {
    switch (s.type) {
    case 'restore':
        return s.phase;
    case 'submit':
        return phase === 'idle' || phase === 'error' ? 'sending' : phase;
    case 'rejected':
        return phase === 'sending' ? (s.failed ? 'error' : 'idle') : phase;
    case 'started':
        return phase === 'sending' ? 'thinking' : phase;
    case 'delta':
        return IN_TURN.has(phase) && phase !== 'waiting_confirmation' ? 'responding' : phase;
    case 'tool_started':
        return IN_TURN.has(phase) ? 'running_tool' : phase;
    case 'tool_finished':
        return phase === 'running_tool' ? 'thinking' : phase;
    case 'confirmation_requested':
        return IN_TURN.has(phase) ? 'waiting_confirmation' : phase;
    case 'confirmation_resolved':
        return phase === 'waiting_confirmation' ? 'thinking' : phase;
    case 'cancel':
        return phase === 'sending' || IN_TURN.has(phase) ? 'cancelling' : phase;
    case 'done':
        if (!BUSY.has(phase)) return phase;
        return s.status === 'failed' ? 'error' : 'idle';
    case 'dismiss':
        return phase === 'error' ? 'idle' : phase;
    }
}

export const PHASE_LABEL: Record<Phase, string> = {
    idle: 'Ready',
    sending: 'Sending',
    thinking: 'Thinking',
    responding: 'Responding',
    running_tool: 'Running a tool',
    waiting_confirmation: 'Waiting for your confirmation',
    cancelling: 'Stopping',
    error: 'The last answer failed',
};
