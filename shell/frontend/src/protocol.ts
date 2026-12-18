// SPDX-License-Identifier: MIT
//
// protocol.ts — ShellBridge v1 on the TypeScript side (mirror of
// include/arnday/shell/protocol.hpp).
//
// Envelope (both directions):
//   { protocol_version: 1, message_id, type, payload }
// Backend messages may add `in_reply_to` and carry `seq` (M3): a counter that
// grows by exactly 1 per posted message, used to detect lost messages.
//
// Inbound (backend -> frontend) messages are validated here before anything
// uses them; the backend validates every command again on its side. Nothing
// received is ever interpreted as code or HTML.

export const PROTOCOL_VERSION = 1;
export const MAX_MESSAGE_BYTES = 64 * 1024;
export const MAX_API_KEY_BYTES = 1024;

// ------------------------------------------------------------------ commands
export type CommandType =
    | 'app.ready' | 'assistant.submit' | 'assistant.cancel' | 'confirmation.respond'
    | 'conversation.new' | 'conversation.sync' | 'settings.get' | 'settings.update'
    | 'secrets.set_api_key' | 'secrets.clear_api_key' | 'selftest.report';

export interface CommandPayloads {
    'app.ready': Record<string, never>;
    'assistant.submit': { text: string };
    'assistant.cancel': { turn_id?: number };
    'confirmation.respond': { confirmation_id: string; turn_id: number; approved: boolean };
    'conversation.new': Record<string, never>;
    'conversation.sync': Record<string, never>;
    'settings.get': Record<string, never>;
    'settings.update': { selected_provider?: string; selected_model?: string };
    /** Write-only: the key is never sent back. */
    'secrets.set_api_key': { provider: string; api_key: string };
    'secrets.clear_api_key': { provider: string };
    'selftest.report': { ok: boolean; summary: string; details?: unknown };
}

export interface Envelope<T extends string, P> {
    protocol_version: number;
    message_id: string;
    type: T;
    payload: P;
    in_reply_to?: string;
    seq?: number;
}

export type OutboundCommand = { [K in CommandType]: Envelope<K, CommandPayloads[K]> }[CommandType];

export function makeCommand<K extends CommandType>(type: K, payload: CommandPayloads[K], messageId: string): OutboundCommand {
    return { protocol_version: PROTOCOL_VERSION, message_id: messageId, type, payload } as OutboundCommand;
}

// -------------------------------------------------------------------- events
export interface ErrorInfo { code: string; message: string }

export interface ProviderInfo { id: string; label: string; requires_api_key: boolean; api_key_configured: boolean }
export interface SettingsSnapshot {
    selected_provider: string;
    selected_model: string;
    providers: ProviderInfo[];
    theme: string;
}
export interface EngineStatus {
    state: 'starting' | 'ready' | 'unavailable' | 'error';
    ready: boolean;
    provider?: string;
    model?: string;
    models?: string[];
    error?: ErrorInfo;
}

// ---- display transcript (conversation.snapshot items, M3) ----
export type TurnPhase = 'thinking' | 'responding' | 'running_tool' | 'waiting_confirmation' | 'cancelling';
export type UserStatus = 'active' | 'completed' | 'cancelled' | 'failed';
export type AssistantStatus = 'streaming' | 'completed' | 'cancelled' | 'failed';
export type ToolStatus = 'running' | 'completed' | 'failed' | 'canceled';
export type ConfirmationStatus = 'pending' | 'approved' | 'rejected' | 'timeout' | 'canceled';

interface ItemBase { id: string; created_at: number }
export interface UserItem extends ItemBase { kind: 'user'; turn_id: number; text: string; status: UserStatus; in_context: boolean }
export interface AssistantItem extends ItemBase {
    kind: 'assistant'; turn_id: number; text: string; status: AssistantStatus; finished_at?: number;
}
export interface ToolItem extends ItemBase {
    kind: 'tool'; turn_id: number; call_id: string; name: string; status: ToolStatus; error?: string; finished_at?: number;
}
export interface ConfirmationItem extends ItemBase {
    kind: 'confirmation'; turn_id: number; confirmation_id: string; call_id: string; tool_name: string;
    summary: string; changes_state: boolean; preview: unknown; status: ConfirmationStatus; resolved_at?: number;
}
export interface ErrorItem extends ItemBase { kind: 'error'; turn_id: number; code: string; message: string; retryable: boolean }
export interface NoticeItem extends ItemBase { kind: 'notice'; notice: string; text: string }
export type Item = UserItem | AssistantItem | ToolItem | ConfirmationItem | ErrorItem | NoticeItem;

export interface ActiveTurn { turn_id: number; phase: TurnPhase; confirmation_id: string | null }
export interface Snapshot {
    reason: 'ready' | 'sync' | 'reset';
    conversation_id: string;
    revision: number;
    items: Item[];
    truncated: boolean;
    active_turn: ActiveTurn | null;
    context_turns: number | null;
    engine: EngineStatus;
}

export interface EventPayloads {
    'app.initialized': {
        protocol_version: number;
        app: { name: string; version: string };
        core_version: string;
        engine: EngineStatus;
        settings: SettingsSnapshot;
        limits: { max_message_bytes: number; max_prompt_bytes: number };
        active_turn_id: number | null;
        conversation_id?: string;
    };
    'engine.status': EngineStatus;
    'command.result': { ok: boolean; error?: ErrorInfo; turn_id?: number; [k: string]: unknown };
    'assistant.started': { turn_id: number; request_id: string };
    'assistant.progress': { turn_id: number | null; text: string };
    'assistant.message_delta': { turn_id: number; text: string };
    'assistant.message_completed': { turn_id: number; text: string };
    'assistant.error': ErrorInfo & { turn_id: number; retryable: boolean; stage: string; http_status?: number; provider?: string };
    'assistant.done': { turn_id: number; status: 'completed' | 'cancelled' | 'failed' };
    'tool.started': { turn_id: number; call_id: string; name: string };
    'tool.finished': { turn_id: number; call_id: string; name: string; status: 'completed' | 'failed' | 'canceled'; error?: string };
    'confirmation.requested': {
        turn_id: number; confirmation_id: string; call_id: string; tool_name: string;
        summary: string; changes_state: boolean; preview: unknown;
    };
    'confirmation.resolved': { turn_id: number; confirmation_id: string; tool_name: string; outcome: 'approved' | 'rejected' | 'timeout' | 'canceled' };
    'conversation.updated': {
        reason: 'reset' | 'turn_completed' | 'turn_rolled_back' | 'restored' | 'restore_failed';
        turn_id?: number; messages?: number; error?: ErrorInfo; conversation_id?: string; context_turn_ids?: number[];
    };
    'conversation.snapshot': Snapshot;
    'conversation.notice': { notice: string; text: string };
    'settings.updated': SettingsSnapshot;
}
export type EventType = keyof EventPayloads;
export type InboundEvent = { [K in EventType]: Envelope<K, EventPayloads[K]> }[EventType];
export const EVENT_TYPES = [
    'app.initialized', 'engine.status', 'command.result', 'assistant.started', 'assistant.progress',
    'assistant.message_delta', 'assistant.message_completed', 'assistant.error', 'assistant.done',
    'tool.started', 'tool.finished', 'confirmation.requested', 'confirmation.resolved',
    'conversation.updated', 'conversation.snapshot', 'conversation.notice', 'settings.updated',
] as const satisfies readonly EventType[];

// ---------------------------------------------------------------- validation
type Check = (p: Record<string, unknown>) => boolean;

const isObj = (v: unknown): v is Record<string, unknown> => typeof v === 'object' && v !== null && !Array.isArray(v);
const isStr = (v: unknown): v is string => typeof v === 'string';
const isBool = (v: unknown): v is boolean => typeof v === 'boolean';
const isNum = (v: unknown): v is number => typeof v === 'number' && Number.isFinite(v);
const isTurn = (v: unknown): v is number => typeof v === 'number' && Number.isSafeInteger(v) && v > 0;
const isCount = (v: unknown): v is number => typeof v === 'number' && Number.isSafeInteger(v) && v >= 0;
const isErr = (v: unknown): v is ErrorInfo => isObj(v) && isStr(v.code) && isStr(v.message);
const oneOf = (v: unknown, xs: readonly string[]): boolean => isStr(v) && xs.includes(v);
const optional = (v: unknown, f: (x: unknown) => boolean): boolean => v === undefined || f(v);
const isEngine = (v: unknown): v is EngineStatus =>
    isObj(v) && oneOf(v.state, ['starting', 'ready', 'unavailable', 'error']) && isBool(v.ready)
    && optional(v.provider, isStr) && optional(v.model, isStr)
    && optional(v.models, (m) => Array.isArray(m) && m.every(isStr))
    && optional(v.error, isErr);
const isSettings = (v: unknown): boolean =>
    isObj(v) && isStr(v.selected_provider) && isStr(v.selected_model) && isStr(v.theme)
    && Array.isArray(v.providers) && v.providers.every((p) => isObj(p) && isStr(p.id) && isStr(p.label)
        && isBool(p.requires_api_key) && isBool(p.api_key_configured));

const ITEM_CHECKS: Record<Item['kind'], Check> = {
    user: (i) => isTurn(i.turn_id) && isStr(i.text) && oneOf(i.status, ['active', 'completed', 'cancelled', 'failed'])
        && isBool(i.in_context),
    assistant: (i) => isTurn(i.turn_id) && isStr(i.text) && oneOf(i.status, ['streaming', 'completed', 'cancelled', 'failed'])
        && optional(i.finished_at, isNum),
    tool: (i) => isTurn(i.turn_id) && isStr(i.call_id) && isStr(i.name)
        && oneOf(i.status, ['running', 'completed', 'failed', 'canceled']) && optional(i.error, isStr),
    confirmation: (i) => isTurn(i.turn_id) && isStr(i.confirmation_id) && i.confirmation_id.length > 0 && isStr(i.call_id)
        && isStr(i.tool_name) && isStr(i.summary) && isBool(i.changes_state)
        && oneOf(i.status, ['pending', 'approved', 'rejected', 'timeout', 'canceled']),
    error: (i) => isTurn(i.turn_id) && isStr(i.code) && isStr(i.message) && isBool(i.retryable),
    notice: (i) => isStr(i.notice) && isStr(i.text),
};
export function isItem(v: unknown): v is Item {
    if (!isObj(v) || !isStr(v.id) || v.id.length === 0 || !isNum(v.created_at) || !isStr(v.kind)) return false;
    if (!Object.prototype.hasOwnProperty.call(ITEM_CHECKS, v.kind)) return false;
    return ITEM_CHECKS[v.kind as Item['kind']](v);
}
const isActiveTurn = (v: unknown): boolean => v === null || (isObj(v) && isTurn(v.turn_id)
    && oneOf(v.phase, ['thinking', 'responding', 'running_tool', 'waiting_confirmation', 'cancelling'])
    && (v.confirmation_id === null || isStr(v.confirmation_id)));

const CHECKS: Record<EventType, Check> = {
    'app.initialized': (p) => p.protocol_version === PROTOCOL_VERSION && isEngine(p.engine) && isSettings(p.settings)
        && isObj(p.limits) && (p.active_turn_id === null || isTurn(p.active_turn_id)) && optional(p.conversation_id, isStr),
    'engine.status': (p) => isEngine(p),
    'command.result': (p) => isBool(p.ok) && (p.ok || isErr(p.error)),
    'assistant.started': (p) => isTurn(p.turn_id) && isStr(p.request_id),
    'assistant.progress': (p) => (p.turn_id === null || isTurn(p.turn_id)) && isStr(p.text),
    'assistant.message_delta': (p) => isTurn(p.turn_id) && isStr(p.text),
    'assistant.message_completed': (p) => isTurn(p.turn_id) && isStr(p.text),
    'assistant.error': (p) => isTurn(p.turn_id) && isErr(p) && isBool(p.retryable),
    'assistant.done': (p) => isTurn(p.turn_id) && oneOf(p.status, ['completed', 'cancelled', 'failed']),
    'tool.started': (p) => isTurn(p.turn_id) && isStr(p.call_id) && isStr(p.name),
    'tool.finished': (p) => isTurn(p.turn_id) && isStr(p.call_id) && isStr(p.name)
        && oneOf(p.status, ['completed', 'failed', 'canceled']) && optional(p.error, isStr),
    'confirmation.requested': (p) => isTurn(p.turn_id) && isStr(p.confirmation_id) && p.confirmation_id.length > 0
        && isStr(p.call_id) && isStr(p.tool_name) && isStr(p.summary) && isBool(p.changes_state),
    'confirmation.resolved': (p) => isTurn(p.turn_id) && isStr(p.confirmation_id)
        && oneOf(p.outcome, ['approved', 'rejected', 'timeout', 'canceled']),
    'conversation.updated': (p) => oneOf(p.reason, ['reset', 'turn_completed', 'turn_rolled_back', 'restored', 'restore_failed'])
        && optional(p.context_turn_ids, (v) => Array.isArray(v) && v.every(isTurn)) && optional(p.conversation_id, isStr),
    'conversation.snapshot': (p) => oneOf(p.reason, ['ready', 'sync', 'reset']) && isStr(p.conversation_id)
        && isCount(p.revision) && Array.isArray(p.items) && p.items.every(isItem) && isBool(p.truncated)
        && isActiveTurn(p.active_turn) && (p.context_turns === null || isCount(p.context_turns)) && isEngine(p.engine),
    'conversation.notice': (p) => isStr(p.notice) && isStr(p.text),
    'settings.updated': (p) => isSettings(p),
};

/** Validates a message from the backend. Returns null for anything malformed or unknown. */
export function parseEvent(raw: unknown): InboundEvent | null {
    if (!isObj(raw)) return null;
    if (raw.protocol_version !== PROTOCOL_VERSION) return null;
    if (!isStr(raw.message_id) || !/^[A-Za-z0-9_.:-]{1,64}$/.test(raw.message_id)) return null;
    if (!isStr(raw.type) || !Object.prototype.hasOwnProperty.call(CHECKS, raw.type)) return null;
    if (!isObj(raw.payload)) return null;
    if (raw.in_reply_to !== undefined && !isStr(raw.in_reply_to)) return null;
    if (raw.seq !== undefined && !isTurn(raw.seq)) return null;
    const check = CHECKS[raw.type as EventType];
    if (!check(raw.payload)) return null;
    return raw as unknown as InboundEvent;
}

/** UTF-8 size of a string (commands are checked before sending; the backend enforces it too). */
export function utf8Bytes(s: string): number {
    return new TextEncoder().encode(s).length;
}

/** Same rule as the backend: printable ASCII without spaces, quotes or backslashes. */
export function apiKeyProblem(key: string): string | null {
    if (key.length === 0) return 'Enter a key.';
    if (key.length > MAX_API_KEY_BYTES) return `A key is at most ${MAX_API_KEY_BYTES} characters.`;
    for (let i = 0; i < key.length; i += 1) {
        const c = key.charCodeAt(i);
        if (c <= 0x20 || c >= 0x7f || c === 0x22 || c === 0x5c) return 'A key contains no spaces, quotes or non-ASCII characters.';
    }
    return null;
}
