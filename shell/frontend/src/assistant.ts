// SPDX-License-Identifier: MIT
//
// assistant.ts — the assistant controller (M3): sends commands, feeds every
// backend event into the ConversationStore, and keeps the page in sync with
// the backend.
//
// Synchronisation:
//   * connect(): app.ready (retried with back-off while the backend does not
//     answer) -> app.initialized + conversation.snapshot. Until the first
//     snapshot the store is "not synced" and the UI shows "Connecting".
//   * a seq gap (lost or refused message) -> conversation.sync -> snapshot.
//     At most one sync is in flight; repeated failures back off.
//   * a reload is just a new page: it connects and gets the snapshot.
//
// Confirmations: respond() marks the card as "answering" at once (both
// buttons disabled), ignores further clicks, and reports a stale card
// (already ended by timeout / cancel / another answer) without an error state.

import type { ConfirmationItem, ErrorInfo, EventType } from './protocol.ts';
import { EVENT_TYPES } from './protocol.ts';
import { CommandError, type ShellBridgeClient } from './shellbridge.ts';
import { ConversationStore } from './conversation.ts';

export type Connection = 'connecting' | 'connected' | 'resyncing' | 'offline';

export interface SubmitOutcome { ok: boolean; error?: ErrorInfo }

export interface ControllerOptions {
    /** Delays between app.ready attempts (ms); the last one repeats. */
    retryDelaysMs?: number[];
    /** Give up (state "offline") after this many failed app.ready attempts. */
    maxConnectAttempts?: number;
}

export class AssistantController {
    readonly store: ConversationStore;
    readonly bridge: ShellBridgeClient;
    connection: Connection = 'connecting';
    /** confirmation_id -> note shown on the card (answering / already ended). */
    readonly answering = new Map<string, string>();
    private readonly connListeners = new Set<() => void>();
    private readonly unsubscribe: Array<() => void> = [];
    private syncing = false;
    private syncFailures = 0;
    private readonly retryDelays: number[];
    private readonly maxAttempts: number;
    private disposed = false;

    constructor(bridge: ShellBridgeClient, store = new ConversationStore(), opts: ControllerOptions = {}) {
        this.bridge = bridge;
        this.store = store;
        this.retryDelays = opts.retryDelaysMs ?? [250, 500, 1000, 2000, 4000];
        this.maxAttempts = opts.maxConnectAttempts ?? 30;
        for (const t of EVENT_TYPES) {
            this.unsubscribe.push(bridge.on(t as EventType, (_p, e) => store.handle(e)));
        }
        this.unsubscribe.push(bridge.on('conversation.snapshot', () => {
            this.syncFailures = 0;
            if (this.connection !== 'connected') this.setConnection('connected');
        }));
        this.unsubscribe.push(bridge.on('confirmation.resolved', (p) => this.answering.delete(p.confirmation_id)));
        this.unsubscribe.push(bridge.onGap(() => void this.resync()));
    }

    dispose(): void {
        this.disposed = true;
        for (const off of this.unsubscribe.splice(0)) off();
        this.connListeners.clear();
    }

    onConnection(fn: () => void): () => void {
        this.connListeners.add(fn);
        return () => this.connListeners.delete(fn);
    }

    /** app.ready until the backend answers (it posts nothing before that). */
    async connect(): Promise<boolean> {
        this.setConnection('connecting');
        for (let attempt = 0; attempt < this.maxAttempts && !this.disposed; attempt += 1) {
            try {
                await this.bridge.request('app.ready', {});
                return true;
            } catch (e) {
                if (e instanceof CommandError && e.code !== 'timeout' && e.code !== 'transport') {
                    this.setConnection('offline');
                    return false;
                }
                const delay = this.retryDelays[Math.min(attempt, this.retryDelays.length - 1)] ?? 1000;
                await new Promise((r) => setTimeout(r, delay));
            }
        }
        this.setConnection('offline');
        return false;
    }

    /** Ask for a fresh snapshot (after a seq gap, or on demand). */
    async resync(): Promise<void> {
        if (this.syncing || this.disposed) return;
        this.syncing = true;
        this.setConnection('resyncing');
        try {
            await this.bridge.request('conversation.sync', {});
        } catch {
            this.syncFailures += 1;
            const delay = Math.min(8000, 250 * 2 ** this.syncFailures);
            setTimeout(() => {
                if (this.connection === 'resyncing') void this.resync();
            }, delay);
        } finally {
            this.syncing = false;
        }
    }

    async submit(text: string): Promise<SubmitOutcome> {
        const s = this.store;
        if (!text.trim() || s.busy || !s.engine.ready || !s.synced) {
            return { ok: false, error: { code: 'not_ready', message: 'The assistant cannot take a message right now.' } };
        }
        const requestId = this.bridge.nextMessageId();
        s.addLocalUser(requestId, text);
        try {
            await this.bridge.request('assistant.submit', { text }, requestId);
            return { ok: true };
        } catch (e) {
            const error = toError(e);
            s.rejectLocalUser(requestId, error);
            return { ok: false, error };
        }
    }

    async cancel(): Promise<void> {
        const s = this.store;
        if (!s.busy || s.phase === 'cancelling') return;
        const turn = s.activeTurn;
        s.cancelRequested();
        try {
            await this.bridge.request('assistant.cancel', turn !== null ? { turn_id: turn } : {});
        } catch (e) {
            s.lastError = toError(e);
            s.touch();
        }
    }

    /** Answer a confirmation card. Returns false when the click was ignored. */
    async respond(card: ConfirmationItem, approved: boolean): Promise<boolean> {
        const id = card.confirmation_id;
        if (card.status !== 'pending' || this.answering.has(id) || this.store.activeTurn !== card.turn_id) return false;
        this.answering.set(id, approved ? 'Approving…' : 'Rejecting…');
        this.store.touch(card);                   // buttons disabled before the round trip
        try {
            await this.bridge.request('confirmation.respond', { confirmation_id: id, turn_id: card.turn_id, approved });
            return true;
        } catch (e) {
            const err = toError(e);
            // not_pending / turn_mismatch: the request already ended — not a turn error.
            this.answering.set(id, err.code === 'not_pending' || err.code === 'turn_mismatch'
                ? 'This request already ended.' : `Could not answer: ${err.message}`);
            return false;
        } finally {
            this.store.touch(card);
        }
    }

    async newConversation(): Promise<boolean> {
        if (this.store.busy) return false;
        try {
            await this.bridge.request('conversation.new', {});
            this.answering.clear();
            return true;
        } catch (e) {
            this.store.lastError = toError(e);
            this.store.touch();
            return false;
        }
    }

    private setConnection(c: Connection): void {
        if (this.connection === c) return;
        this.connection = c;
        for (const fn of [...this.connListeners]) fn();
    }
}

export function toError(e: unknown): ErrorInfo {
    if (e instanceof CommandError) return { code: e.code, message: e.message };
    return { code: 'error', message: e instanceof Error ? e.message : String(e) };
}
