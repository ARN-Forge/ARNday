// SPDX-License-Identifier: MIT
//
// mock-backend.ts — an in-page imitation of the C++ ShellBridge for browser
// development and frontend tests (M3 contract: seq on every message,
// conversation.snapshot on app.ready / sync / reset, write-only API keys).
// It has no model: answers are canned. Never part of the production bundle
// (the build checks that).
//
// Scripted answers by prompt text:
//   contains "remember" -> a memory_note confirmation, then "Saved." / "Not saved."
//   contains "fail"     -> assistant.error (rate_limited) + done failed
//   contains "markdown" -> a Markdown sample
//   anything else       -> "You said: <text>"

import { ConversationStore } from './conversation.ts';
import { PROTOCOL_VERSION, apiKeyProblem, type InboundEvent, type Item, type TurnPhase } from './protocol.ts';
import type { MockPeer } from './transport.ts';

type Reply = (raw: unknown) => void;

export interface MockBackendOptions {
    /** Delay between streamed chunks (ms). 0 = deliver as fast as possible. */
    chunkDelayMs?: number;
    /** seq numbers that are "lost" (never delivered) — to test gap recovery. */
    dropSeqs?: number[];
    /** How the fake secret store behaves. */
    secretStore?: 'ok' | 'unsupported' | 'failed';
    /** Answer app.ready only from this attempt on (1-based) — to test reconnects. */
    answerReadyFrom?: number;
}

const PROVIDERS = [
    { id: 'mock', label: 'Mock / Development', requires_api_key: false },
    { id: 'gemini', label: 'Google Gemini', requires_api_key: true },
    { id: 'openrouter', label: 'OpenRouter', requires_api_key: true },
] as const;
const TURN_PHASES: ReadonlySet<string> = new Set<TurnPhase>(['thinking', 'responding', 'running_tool', 'waiting_confirmation', 'cancelling']);

const MARKDOWN_SAMPLE = '## Plan\n\nHere is **bold**, *italic* and `code`.\n\n1. First\n2. Second\n\n'
    + '```ts\nconst x: number = 1;\n```\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\n<b>raw html stays text</b> '
    + '[docs](https://example.com/docs) [bad](javascript:alert(1))';

export class MockBackend implements MockPeer {
    private seq = 0;
    private turn = 0;
    private active = 0;
    private pending: { id: string; turn: number } | null = null;
    private readonly seen = new Set<string>();
    private provider = 'mock';
    private model = '';
    private readonly delay: number;
    private readonly cancelled = new Set<number>();
    private readonly drop: Set<number>;
    private readonly configured = new Set<string>();
    private secretStore: 'ok' | 'unsupported' | 'failed';
    private readonly answerReadyFrom: number;
    private readyAttempts = 0;
    private revision = 0;
    private conversation = 1;
    private readonly transcript = new ConversationStore();
    /** Everything the mock posted (tests inspect it). */
    readonly posted: Array<{ type: string; payload: unknown }> = [];
    /** Number of secrets.set_api_key commands that reached the "store". */
    storeWrites = 0;

    constructor(opts: MockBackendOptions = {}) {
        this.delay = opts.chunkDelayMs ?? 0;
        this.drop = new Set(opts.dropSeqs ?? []);
        this.secretStore = opts.secretStore ?? 'ok';
        this.answerReadyFrom = opts.answerReadyFrom ?? 1;
        this.transcript.applySnapshot(this.snapshot('ready'));
    }

    setSecretStore(mode: 'ok' | 'unsupported' | 'failed'): void {
        this.secretStore = mode;
    }

    receive(raw: unknown, reply: Reply): void {
        const m = raw as { protocol_version?: unknown; message_id?: unknown; type?: unknown; payload?: Record<string, unknown> };
        const id = typeof m?.message_id === 'string' ? m.message_id : '';
        const result = (ok: boolean, extra: Record<string, unknown> = {}, error?: [string, string]) =>
            this.send(reply, 'command.result', error ? { ok, error: { code: error[0], message: error[1] } } : { ok, ...extra }, id || undefined);
        if (m?.protocol_version !== PROTOCOL_VERSION) return result(false, {}, ['unsupported_version', 'protocol_version must be 1']);
        if (!id || typeof m.type !== 'string' || typeof m.payload !== 'object' || m.payload === null) {
            return result(false, {}, ['bad_envelope', 'invalid envelope']);
        }
        if (m.type === 'app.ready' && ++this.readyAttempts < this.answerReadyFrom) return;   // "backend not up yet"
        if (this.seen.has(id)) return result(false, {}, ['duplicate_message', 'already processed']);
        this.seen.add(id);
        const p = m.payload;
        switch (m.type) {
        case 'app.ready':
            this.send(reply, 'app.initialized', {
                protocol_version: PROTOCOL_VERSION, app: { name: 'ARNday', version: 'mock' }, core_version: 'mock',
                engine: this.engine(), settings: this.settings(),
                limits: { max_message_bytes: 65536, max_prompt_bytes: 32768 },
                active_turn_id: this.active || null, conversation_id: this.conversationId(),
            }, id);
            this.send(reply, 'conversation.snapshot', this.snapshot('ready'), id);
            return result(true);
        case 'conversation.sync':
            this.send(reply, 'conversation.snapshot', this.snapshot('sync'), id);
            return result(true, { revision: this.revision });
        case 'assistant.submit': {
            if (typeof p.text !== 'string' || !p.text.trim()) return result(false, {}, ['invalid_payload', 'text']);
            if (!this.engine().ready) return result(false, {}, ['engine_not_ready', 'the assistant is not ready']);
            if (this.active) return result(false, {}, ['busy', 'a response is already in progress']);
            this.active = ++this.turn;
            const turn = this.active;
            const text = p.text;
            result(true, { turn_id: turn });
            this.transcript.addLocalUser(id, text);
            this.send(reply, 'assistant.started', { turn_id: turn, request_id: id }, id);
            if (/remember/i.test(text)) {
                this.pending = { id: `confirm-mock-${turn}`, turn };
                const pend = this.pending;
                this.stream(reply, turn, 'Let me note that.', () => {
                    if (this.active !== turn || this.pending !== pend) return;
                    this.send(reply, 'confirmation.requested', {
                        turn_id: turn, confirmation_id: pend.id, call_id: `call-${turn}`, tool_name: 'memory_note',
                        summary: 'Store a note', changes_state: true, preview: { note: text },
                    });
                });
                return;
            }
            if (/fail/i.test(text)) {
                this.later(() => {
                    if (this.active !== turn) return;
                    this.send(reply, 'assistant.error', { turn_id: turn, code: 'rate_limited', message: 'Too many requests',
                                                          retryable: true, stage: 'Prompt' });
                    this.finish(reply, turn, 'failed');
                });
                return;
            }
            this.stream(reply, turn, /markdown/i.test(text) ? MARKDOWN_SAMPLE : `You said: ${text}`, () => {
                this.send(reply, 'assistant.message_completed', { turn_id: turn, text: '' });
                this.finish(reply, turn, 'completed');
            });
            return;
        }
        case 'assistant.cancel': {
            if (!this.active) return result(true, { cancelled: false });
            if (typeof p.turn_id === 'number' && p.turn_id !== this.active) return result(false, {}, ['unknown_turn', 'not active']);
            const turn = this.active;
            this.cancelled.add(turn);
            result(true, { cancelled: true, turn_id: turn });
            this.later(() => {
                if (this.pending?.turn === turn) {
                    this.send(reply, 'confirmation.resolved', { turn_id: turn, confirmation_id: this.pending.id, tool_name: 'memory_note', outcome: 'canceled' });
                    this.pending = null;
                }
                this.finish(reply, turn, 'cancelled');
            });
            return;
        }
        case 'confirmation.respond': {
            if (!this.pending || p.confirmation_id !== this.pending.id) return result(false, {}, ['not_pending', 'not pending']);
            if (p.turn_id !== this.pending.turn) return result(false, {}, ['turn_mismatch', 'other turn']);
            const turn = this.pending.turn;
            const confirmationId = this.pending.id;
            this.pending = null;
            result(true, { turn_id: turn, approved: p.approved });
            this.later(() => {
                this.send(reply, 'confirmation.resolved', { turn_id: turn, confirmation_id: confirmationId, tool_name: 'memory_note',
                                                            outcome: p.approved ? 'approved' : 'rejected' });
                if (p.approved) {
                    this.send(reply, 'tool.started', { turn_id: turn, call_id: `call-${turn}`, name: 'memory_note' });
                    this.send(reply, 'tool.finished', { turn_id: turn, call_id: `call-${turn}`, name: 'memory_note', status: 'completed' });
                }
                this.stream(reply, turn, p.approved ? 'Saved.' : 'Not saved.', () => this.finish(reply, turn, 'completed'));
            });
            return;
        }
        case 'conversation.new':
            if (this.active) return result(false, {}, ['busy', 'stop first']);
            this.conversation += 1;
            result(true, { conversation_id: this.conversationId() });
            this.send(reply, 'conversation.updated', { reason: 'reset', conversation_id: this.conversationId(), context_turn_ids: [] }, id);
            this.transcript.applySnapshot({ ...this.snapshot('reset'), items: [], active_turn: null, context_turns: 0 });
            this.send(reply, 'conversation.snapshot', this.snapshot('reset'), id);
            return;
        case 'settings.get':
            this.send(reply, 'settings.updated', this.settings(), id);
            return result(true);
        case 'settings.update':
            if (this.active) return result(false, {}, ['busy', 'stop first']);
            if (typeof p.selected_provider === 'string') {
                if (!PROVIDERS.some((x) => x.id === p.selected_provider)) return result(false, {}, ['unknown_provider', 'unknown provider id']);
                if (p.selected_provider !== this.provider) this.model = '';
                this.provider = p.selected_provider;
            }
            if (typeof p.selected_model === 'string') this.model = p.selected_model;
            this.send(reply, 'engine.status', this.engine());
            if (this.engine().ready) this.notice(reply, 'engine_changed', `Now answering: ${this.engine().provider} · ${this.engine().model}.`);
            this.send(reply, 'settings.updated', this.settings(), id);
            return result(true);
        case 'secrets.set_api_key':
        case 'secrets.clear_api_key': {
            const set = m.type === 'secrets.set_api_key';
            const prov = PROVIDERS.find((x) => x.id === p.provider);
            if (!prov) return result(false, {}, ['unknown_provider', 'unknown provider id']);
            if (!prov.requires_api_key) return result(false, {}, ['key_not_required', 'this provider does not use an API key']);
            if (set && (typeof p.api_key !== 'string' || apiKeyProblem(p.api_key) !== null)) {
                return result(false, {}, ['invalid_api_key', 'an API key is printable ASCII without spaces']);   // never echoed
            }
            if (prov.id === this.provider && this.active) return result(false, {}, ['busy', 'stop first']);
            if (this.secretStore === 'unsupported') return result(false, {}, ['secret_store_unsupported', 'no secure secret store']);
            if (this.secretStore === 'failed') return result(false, {}, ['secret_store_failed', 'the system secret store failed']);
            if (set) {
                this.storeWrites += 1;
                this.configured.add(prov.id);
            } else {
                this.configured.delete(prov.id);
            }
            result(true, { provider: prov.id, api_key_configured: set });
            this.send(reply, 'settings.updated', this.settings(), id);
            if (prov.id === this.provider) {
                this.send(reply, 'engine.status', this.engine());
                if (this.engine().ready) this.notice(reply, 'engine_changed', `Now answering: ${this.engine().provider}.`);
            }
            return;
        }
        case 'selftest.report':
            return result(true);
        default:
            return result(false, {}, ['unknown_type', 'unknown command type']);
        }
    }

    private stream(reply: Reply, turn: number, text: string, then: () => void): void {
        const chunks = text.match(/[\s\S]{1,6}/g) ?? [text];
        let i = 0;
        const step = () => {
            if (this.cancelled.has(turn) || this.active !== turn) return;
            if (i < chunks.length) {
                this.send(reply, 'assistant.message_delta', { turn_id: turn, text: chunks[i++] });
                this.later(step);
            } else {
                then();
            }
        };
        this.later(step);
    }

    private finish(reply: Reply, turn: number, status: 'completed' | 'cancelled' | 'failed'): void {
        if (this.active !== turn) return;
        this.active = 0;
        this.send(reply, 'assistant.done', { turn_id: turn, status });
        const ids = this.transcript.items.filter((i) => i.kind === 'user' && i.status === 'completed').map((i) => (i as { turn_id: number }).turn_id);
        this.send(reply, 'conversation.updated', { reason: status === 'completed' ? 'turn_completed' : 'turn_rolled_back',
                                                   turn_id: turn, context_turn_ids: ids });
    }

    private notice(reply: Reply, kind: string, text: string): void {
        this.send(reply, 'conversation.notice', { notice: kind, text });
    }

    private later(fn: () => void): void {
        if (this.delay > 0) setTimeout(fn, this.delay);
        else setTimeout(fn, 0);
    }

    private conversationId(): string {
        return `c-mock-${this.conversation}`;
    }

    private engine() {
        const prov = PROVIDERS.find((x) => x.id === this.provider) ?? PROVIDERS[0];
        if (prov.requires_api_key && !this.configured.has(prov.id)) {
            return { state: 'unavailable' as const, ready: false,
                     error: { code: 'authentication', message: `No API key is stored for provider '${prov.id}'.` } };
        }
        return { state: 'ready' as const, ready: true, provider: prov.id === 'mock' ? 'Mock (browser)' : prov.label,
                 model: this.model || `${prov.id}-default`, models: [`${prov.id}-default`, `${prov.id}-large`] };
    }

    private settings() {
        return {
            selected_provider: this.provider, selected_model: this.model, theme: 'dark',
            providers: PROVIDERS.map((p) => ({ id: p.id, label: p.label, requires_api_key: p.requires_api_key,
                                               api_key_configured: !p.requires_api_key || this.configured.has(p.id) })),
        };
    }

    private snapshot(reason: 'ready' | 'sync' | 'reset') {
        const t = this.transcript;
        const items = (t.items ?? []).filter((i): i is Item => i.kind !== 'local_user');
        const phase = t.phase;
        return {
            reason, conversation_id: this.conversationId(), revision: this.revision, items, truncated: false,
            active_turn: this.active && TURN_PHASES.has(phase)
                ? { turn_id: this.active, phase: phase as TurnPhase, confirmation_id: this.pending?.turn === this.active ? this.pending.id : null }
                : null,
            context_turns: items.filter((i) => i.kind === 'user' && i.status === 'completed').length,
            engine: this.engine(),
        };
    }

    private send(reply: Reply, type: string, payload: unknown, inReplyTo?: string): void {
        this.seq += 1;
        this.revision += 1;
        const msg: Record<string, unknown> = { protocol_version: PROTOCOL_VERSION, message_id: `m-${this.seq}`, type, payload, seq: this.seq };
        if (inReplyTo) msg.in_reply_to = inReplyTo;
        this.posted.push({ type, payload });
        // The mock's own transcript follows what it says (this is what snapshots are built from).
        if (type !== 'conversation.snapshot' && type !== 'command.result') {
            this.transcript.handle(JSON.parse(JSON.stringify(msg)) as InboundEvent);
        }
        if (this.drop.has(this.seq)) return;    // "lost" on the way
        reply(msg);
    }
}
