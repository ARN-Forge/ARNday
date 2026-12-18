// SPDX-License-Identifier: MIT
//
// conversation.ts — the frontend's model of the conversation (M3).
//
// It mirrors the backend's display transcript (src/shell/transcript.cpp):
// live events extend it item by item, and a `conversation.snapshot` replaces
// it completely (page start, reload, detected seq gap, new chat). The store
// holds no DOM; views subscribe to fine-grained changes so that a streamed
// delta touches one message, never the whole list.
//
// Turn ownership: every turn event names its turn_id; events of a turn that
// is not the active one (late, duplicate, from before a snapshot) are ignored.

import type {
    AssistantItem, ConfirmationItem, EngineStatus, ErrorInfo, EventPayloads, InboundEvent, Item,
    Snapshot, ToolItem, UserItem,
} from './protocol.ts';
import { isBusy, next, type Phase, type Signal } from './state.ts';

/** A user message the page sent that has no turn yet (not part of the protocol). */
export interface LocalUserItem {
    kind: 'local_user';
    id: string;
    created_at: number;
    request_id: string;
    text: string;
    status: 'sending' | 'not_sent';
    error?: string;
}
export type ViewItem = Item | LocalUserItem;

export type Change =
    | { kind: 'reset' }
    | { kind: 'add'; item: ViewItem }
    | { kind: 'update'; item: ViewItem }
    | { kind: 'text'; item: AssistantItem }
    | { kind: 'remove'; ids: string[] }
    | { kind: 'state' };

export const MAX_ITEMS = 1000;

export class ConversationStore {
    items: ViewItem[] = [];
    phase: Phase = 'idle';
    activeTurn: number | null = null;
    pendingConfirmation: string | null = null;
    conversationId = '';
    engine: EngineStatus = { state: 'starting', ready: false };
    contextTurns: number | null = null;
    truncated = false;
    revision = 0;
    /** True once the first snapshot arrived (before that the list is unknown). */
    synced = false;
    lastError: ErrorInfo | null = null;
    lastOutcome: 'completed' | 'cancelled' | 'failed' | null = null;
    activity = '';

    private readonly byId = new Map<string, ViewItem>();
    private readonly listeners = new Set<(c: Change) => void>();
    private readonly maxItems: number;
    private openSegment: AssistantItem | null = null;
    private streamed = false;
    private localCounter = 0;

    constructor(maxItems = MAX_ITEMS) {
        this.maxItems = maxItems;
    }

    subscribe(fn: (c: Change) => void): () => void {
        this.listeners.add(fn);
        return () => this.listeners.delete(fn);
    }

    get listenerCount(): number {
        return this.listeners.size;
    }

    get busy(): boolean {
        return isBusy(this.phase);
    }

    get(id: string): ViewItem | undefined {
        return this.byId.get(id);
    }

    // ------------------------------------------------------------ local actions
    /** The page sent assistant.submit with this message id. */
    addLocalUser(requestId: string, text: string): LocalUserItem {
        const item: LocalUserItem = {
            kind: 'local_user', id: `local-${++this.localCounter}`, created_at: Date.now(),
            request_id: requestId, text, status: 'sending',
        };
        this.push(item);
        this.signal({ type: 'submit' });
        this.lastError = null;
        this.lastOutcome = null;
        this.activity = '';
        this.emit({ kind: 'state' });
        return item;
    }

    /** assistant.submit was refused (or never answered). */
    rejectLocalUser(requestId: string, error: ErrorInfo): void {
        const item = this.items.find((i): i is LocalUserItem => i.kind === 'local_user' && i.request_id === requestId);
        if (item) {
            item.status = 'not_sent';
            item.error = error.message;
            this.emit({ kind: 'update', item });
        }
        this.lastError = error;
        this.signal({ type: 'rejected', failed: false });
        this.emit({ kind: 'state' });
    }

    cancelRequested(): void {
        this.signal({ type: 'cancel' });
        this.emit({ kind: 'state' });
    }

    /** Re-render one item (or the state line) after a view-only change. */
    touch(item?: ViewItem): void {
        if (item && this.byId.get(item.id) === item) this.emit({ kind: 'update', item });
        else this.emit({ kind: 'state' });
    }

    dismissError(): void {
        this.lastError = null;
        this.signal({ type: 'dismiss' });
        this.emit({ kind: 'state' });
    }

    // ------------------------------------------------------------ events
    handle(e: InboundEvent): void {
        switch (e.type) {
        case 'conversation.snapshot': return this.applySnapshot(e.payload);
        case 'app.initialized':
            this.engine = e.payload.engine;
            if (e.payload.conversation_id) this.conversationId = e.payload.conversation_id;
            return this.emit({ kind: 'state' });
        case 'engine.status':
            this.engine = e.payload;
            return this.emit({ kind: 'state' });
        case 'assistant.started': return this.onStarted(e.payload);
        case 'assistant.message_delta': return this.onDelta(e.payload.turn_id, e.payload.text);
        case 'assistant.message_completed':
            if (this.isActive(e.payload.turn_id) && !this.streamed && e.payload.text) this.onDelta(e.payload.turn_id, e.payload.text);
            return;
        case 'assistant.progress':
            if (e.payload.turn_id !== null && !this.isActive(e.payload.turn_id)) return;
            this.activity = e.payload.text;
            return this.emit({ kind: 'state' });
        case 'assistant.error': return this.onError(e.payload);
        case 'assistant.done': return this.onDone(e.payload);
        case 'tool.started': return this.onToolStarted(e.payload);
        case 'tool.finished': return this.onToolFinished(e.payload);
        case 'confirmation.requested': return this.onConfirmationRequested(e.payload);
        case 'confirmation.resolved': return this.onConfirmationResolved(e.payload);
        case 'conversation.updated': return this.onUpdated(e.payload);
        case 'conversation.notice':
            if (!this.synced) return;
            this.push({ kind: 'notice', id: this.localId(), created_at: Date.now(), notice: e.payload.notice, text: e.payload.text });
            return;
        case 'command.result':
        case 'settings.updated':
            return;
        }
    }

    applySnapshot(s: Snapshot): void {
        // Local messages still waiting for their turn survive a snapshot.
        const local = this.items.filter((i): i is LocalUserItem => i.kind === 'local_user' && i.status === 'sending');
        this.items = [...s.items, ...local];
        this.byId.clear();
        for (const i of this.items) this.byId.set(i.id, i);
        this.conversationId = s.conversation_id;
        this.revision = s.revision;
        this.truncated = s.truncated;
        this.contextTurns = s.context_turns;
        this.engine = s.engine;
        this.activeTurn = s.active_turn?.turn_id ?? null;
        this.pendingConfirmation = s.active_turn?.confirmation_id ?? null;
        const restored: Phase = s.active_turn ? s.active_turn.phase : local.length > 0 ? 'sending'
            : this.phase === 'error' && s.reason !== 'reset' ? 'error' : 'idle';
        this.phase = next(this.phase, { type: 'restore', phase: restored });
        this.openSegment = null;
        this.streamed = false;
        if (s.active_turn) {
            const last = s.items[s.items.length - 1];
            if (last && last.kind === 'assistant' && last.turn_id === s.active_turn.turn_id && last.status === 'streaming') {
                this.openSegment = last;
            }
            this.streamed = s.items.some((i) => i.kind === 'assistant' && i.turn_id === s.active_turn?.turn_id);
        }
        if (s.reason === 'reset') {
            this.lastError = null;
            this.lastOutcome = null;
            this.activity = '';
        }
        this.synced = true;
        this.emit({ kind: 'reset' });
        this.emit({ kind: 'state' });
    }

    // ------------------------------------------------------------ internals
    private isActive(turn: number): boolean {
        return this.activeTurn !== null && turn === this.activeTurn;
    }

    private localId(): string {
        return `local-${++this.localCounter}`;
    }

    private signal(s: Signal): void {
        this.phase = next(this.phase, s);
    }

    private onStarted(p: EventPayloads['assistant.started']): void {
        if (this.activeTurn === p.turn_id) return;                 // duplicate
        const local = this.items.find((i): i is LocalUserItem => i.kind === 'local_user' && i.request_id === p.request_id);
        if (!local && this.phase !== 'sending') return;            // not ours / stale
        this.activeTurn = p.turn_id;
        this.pendingConfirmation = null;
        this.openSegment = null;
        this.streamed = false;
        const user: UserItem = {
            kind: 'user', id: local?.id ?? this.localId(), created_at: local?.created_at ?? Date.now(),
            turn_id: p.turn_id, text: local?.text ?? '', status: 'active', in_context: true,
        };
        if (local) {
            this.replace(local, user);
        } else {
            this.push(user);
        }
        this.signal({ type: 'started' });
        this.emit({ kind: 'state' });
    }

    private onDelta(turn: number, text: string): void {
        if (!this.isActive(turn) || text.length === 0) return;
        this.streamed = true;
        if (!this.openSegment) {
            const seg: AssistantItem = {
                kind: 'assistant', id: this.localId(), created_at: Date.now(), turn_id: turn, text: '', status: 'streaming',
            };
            this.openSegment = seg;
            this.push(seg);
        }
        this.openSegment.text += text;
        this.emit({ kind: 'text', item: this.openSegment });
        const before = this.phase;
        this.signal({ type: 'delta' });
        if (before !== this.phase) this.emit({ kind: 'state' });
    }

    private onToolStarted(p: EventPayloads['tool.started']): void {
        if (!this.isActive(p.turn_id)) return;
        this.openSegment = null;
        const item: ToolItem = {
            kind: 'tool', id: this.localId(), created_at: Date.now(), turn_id: p.turn_id,
            call_id: p.call_id, name: p.name, status: 'running',
        };
        this.push(item);
        this.activity = `Running ${p.name}`;
        this.signal({ type: 'tool_started' });
        this.emit({ kind: 'state' });
    }

    private onToolFinished(p: EventPayloads['tool.finished']): void {
        if (!this.isActive(p.turn_id)) return;
        const item = this.findLast((i): i is ToolItem => i.kind === 'tool' && i.turn_id === p.turn_id
            && i.call_id === p.call_id && i.status === 'running');
        if (item) {
            item.status = p.status;
            if (p.error !== undefined) item.error = p.error;
            item.finished_at = Date.now();
            this.emit({ kind: 'update', item });
        }
        this.openSegment = null;
        this.activity = '';
        this.signal({ type: 'tool_finished' });
        this.emit({ kind: 'state' });
    }

    private onConfirmationRequested(p: EventPayloads['confirmation.requested']): void {
        if (!this.isActive(p.turn_id)) return;
        if (this.items.some((i) => i.kind === 'confirmation' && i.confirmation_id === p.confirmation_id)) return;
        this.openSegment = null;
        const item: ConfirmationItem = {
            kind: 'confirmation', id: this.localId(), created_at: Date.now(), turn_id: p.turn_id,
            confirmation_id: p.confirmation_id, call_id: p.call_id, tool_name: p.tool_name, summary: p.summary,
            changes_state: p.changes_state, preview: p.preview, status: 'pending',
        };
        this.pendingConfirmation = p.confirmation_id;
        this.push(item);
        this.signal({ type: 'confirmation_requested' });
        this.emit({ kind: 'state' });
    }

    private onConfirmationResolved(p: EventPayloads['confirmation.resolved']): void {
        if (!this.isActive(p.turn_id)) return;
        const item = this.findLast((i): i is ConfirmationItem => i.kind === 'confirmation' && i.confirmation_id === p.confirmation_id);
        if (item && item.status === 'pending') {
            item.status = p.outcome;
            item.resolved_at = Date.now();
            this.emit({ kind: 'update', item });
        }
        if (this.pendingConfirmation === p.confirmation_id) this.pendingConfirmation = null;
        this.signal({ type: 'confirmation_resolved' });
        this.emit({ kind: 'state' });
    }

    private onError(p: EventPayloads['assistant.error']): void {
        if (!this.isActive(p.turn_id)) return;
        this.openSegment = null;
        this.lastError = { code: p.code, message: p.message };
        this.push({ kind: 'error', id: this.localId(), created_at: Date.now(), turn_id: p.turn_id,
                    code: p.code, message: p.message, retryable: p.retryable });
        this.emit({ kind: 'state' });             // an error alone never ends the turn
    }

    private onDone(p: EventPayloads['assistant.done']): void {
        if (!this.isActive(p.turn_id)) return;
        const now = Date.now();
        for (const item of this.items) {
            if (!('turn_id' in item) || item.turn_id !== p.turn_id) continue;
            let changed = true;
            if (item.kind === 'user') {
                item.status = p.status;
                item.in_context = p.status === 'completed';
            } else if (item.kind === 'assistant') {
                item.status = p.status;
                item.finished_at = now;
            } else if (item.kind === 'tool' && item.status === 'running') {
                item.status = 'canceled';
            } else if (item.kind === 'confirmation' && item.status === 'pending') {
                item.status = 'canceled';
            } else {
                changed = false;
            }
            if (changed) this.emit({ kind: 'update', item });
        }
        this.activeTurn = null;
        this.pendingConfirmation = null;
        this.openSegment = null;
        this.lastOutcome = p.status;
        this.activity = '';
        this.signal({ type: 'done', status: p.status });
        this.emit({ kind: 'state' });
    }

    private onUpdated(p: EventPayloads['conversation.updated']): void {
        if (p.context_turn_ids) {
            const ids = new Set(p.context_turn_ids);
            this.contextTurns = ids.size;
            for (const item of this.items) {
                if (item.kind !== 'user' || item.status !== 'completed') continue;
                const inContext = ids.has(item.turn_id);
                if (item.in_context !== inContext) {
                    item.in_context = inContext;
                    this.emit({ kind: 'update', item });
                }
            }
        }
        if (p.reason === 'restore_failed' && p.error) this.lastError = p.error;
        if (p.conversation_id) this.conversationId = p.conversation_id;
        this.emit({ kind: 'state' });
    }

    private findLast<T extends ViewItem>(pred: (i: ViewItem) => i is T): T | undefined {
        for (let k = this.items.length - 1; k >= 0; k -= 1) {
            const i = this.items[k];
            if (i && pred(i)) return i;
        }
        return undefined;
    }

    private push(item: ViewItem): void {
        this.items.push(item);
        this.byId.set(item.id, item);
        this.emit({ kind: 'add', item });
        this.trim();
    }

    private replace(old: ViewItem, item: ViewItem): void {
        const k = this.items.indexOf(old);
        if (k < 0) return this.push(item);
        this.items[k] = item;
        this.byId.set(item.id, item);
        this.emit({ kind: 'update', item });
    }

    /** Same bound as the backend: drop the oldest whole turns, never the active one. */
    private trim(): void {
        if (this.items.length <= this.maxItems) return;
        const removed: string[] = [];
        while (this.items.length > this.maxItems) {
            const first = this.items[0];
            if (!first) break;
            const turn = 'turn_id' in first ? first.turn_id : 0;
            if (turn !== 0 && turn === this.activeTurn) break;
            do {
                const gone = this.items.shift();
                if (gone) {
                    this.byId.delete(gone.id);
                    removed.push(gone.id);
                }
                const head = this.items[0];
                if (!head || turn === 0 || !('turn_id' in head) || head.turn_id !== turn) break;
            } while (this.items.length > 0);
        }
        if (removed.length > 0) {
            this.truncated = true;
            this.emit({ kind: 'remove', ids: removed });
        }
    }

    private emit(c: Change): void {
        for (const fn of [...this.listeners]) fn(c);
    }
}
