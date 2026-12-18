// SPDX-License-Identifier: MIT
//
// shellbridge.ts — the frontend's ShellBridge v1 client.
//
//   * request(type, payload): sends a command with a fresh, unique message_id
//     and resolves with its command.result (or rejects on timeout / when the
//     result says ok:false — as a CommandError carrying the backend's code).
//   * on(type, handler): typed subscription to backend events.
//   * every inbound message is validated (protocol.parseEvent); invalid or
//     unknown messages are dropped and counted, never acted upon.
//   * seq (M3): backend messages are numbered contiguously. A message whose
//     seq is not newer than the last one is stale and dropped; a jump means
//     something was lost (or refused as invalid) and the `gap` handlers run,
//     so the app can re-synchronise with conversation.sync.

import {
    MAX_MESSAGE_BYTES, makeCommand, parseEvent, utf8Bytes,
    type CommandPayloads, type CommandType, type EventPayloads, type EventType, type InboundEvent,
} from './protocol.ts';
import type { Transport } from './transport.ts';

export class CommandError extends Error {
    readonly code: string;
    constructor(code: string, message: string) {
        super(message);
        this.code = code;
    }
}

export type CommandResult = EventPayloads['command.result'];
type Handler<K extends EventType> = (payload: EventPayloads[K], event: InboundEvent) => void;
export type GapHandler = (expected: number, received: number) => void;

interface Pending {
    resolve: (r: CommandResult) => void;
    reject: (e: Error) => void;
    timer: ReturnType<typeof setTimeout>;
}

export class ShellBridgeClient {
    private readonly transport: Transport;
    private readonly handlers = new Map<EventType, Set<Handler<EventType>>>();
    private readonly gapHandlers = new Set<GapHandler>();
    private readonly pending = new Map<string, Pending>();
    private readonly prefix: string;
    private counter = 0;
    private readonly timeoutMs: number;
    private lastSeq: number | null = null;
    invalidMessages = 0;
    staleMessages = 0;
    gaps = 0;

    constructor(transport: Transport, timeoutMs = 10_000) {
        this.transport = transport;
        this.timeoutMs = timeoutMs;
        // Unique per page load, so ids never repeat after a reload.
        this.prefix = 'f' + Math.floor(Math.random() * 0xffffffff).toString(36);
        transport.onMessage((raw) => this.receive(raw));
    }

    get transportName(): string {
        return this.transport.name;
    }

    /** seq of the last accepted backend message (null before the first). */
    get seq(): number | null {
        return this.lastSeq;
    }

    get pendingCount(): number {
        return this.pending.size;
    }

    nextMessageId(): string {
        this.counter += 1;
        return `${this.prefix}-${this.counter}`;
    }

    on<K extends EventType>(type: K, handler: Handler<K>): () => void {
        let set = this.handlers.get(type);
        if (!set) {
            set = new Set();
            this.handlers.set(type, set);
        }
        set.add(handler as Handler<EventType>);
        return () => set.delete(handler as Handler<EventType>);
    }

    onGap(handler: GapHandler): () => void {
        this.gapHandlers.add(handler);
        return () => this.gapHandlers.delete(handler);
    }

    handlerCount(): number {
        let n = this.gapHandlers.size;
        for (const set of this.handlers.values()) n += set.size;
        return n;
    }

    /** Send a command and wait for its command.result. */
    request<K extends CommandType>(type: K, payload: CommandPayloads[K], messageId = this.nextMessageId()): Promise<CommandResult> {
        const command = makeCommand(type, payload, messageId);
        if (utf8Bytes(JSON.stringify(command)) > MAX_MESSAGE_BYTES) {
            return Promise.reject(new CommandError('too_large', 'message too large'));
        }
        return new Promise<CommandResult>((resolve, reject) => {
            const timer = setTimeout(() => {
                this.pending.delete(messageId);
                reject(new CommandError('timeout', `no result for ${type}`));
            }, this.timeoutMs);
            this.pending.set(messageId, {
                resolve: (r) => (r.ok ? resolve(r) : reject(new CommandError(r.error?.code ?? 'error', r.error?.message ?? 'failed'))),
                reject,
                timer,
            });
            try {
                this.transport.send(command);
            } catch (e) {
                clearTimeout(timer);
                this.pending.delete(messageId);
                reject(new CommandError('transport', e instanceof Error ? e.message : 'transport failure'));
            }
        });
    }

    /** Send a raw object (self-test only: to check that the backend refuses garbage). */
    sendRaw(message: object): void {
        this.transport.send(message);
    }

    private receive(raw: unknown): void {
        const event = parseEvent(raw);
        if (!event) {
            this.invalidMessages += 1;
            return;
        }
        if (event.seq !== undefined) {
            if (this.lastSeq !== null && event.seq <= this.lastSeq) {
                this.staleMessages += 1;    // replayed / out of order: never applied twice
                return;
            }
            const expected = this.lastSeq === null ? event.seq : this.lastSeq + 1;
            this.lastSeq = event.seq;
            if (event.seq !== expected) {
                this.gaps += 1;
                for (const h of [...this.gapHandlers]) h(expected, event.seq);
            }
        }
        if (event.type === 'command.result' && event.in_reply_to !== undefined) {
            const p = this.pending.get(event.in_reply_to);
            if (p) {
                this.pending.delete(event.in_reply_to);
                clearTimeout(p.timer);
                p.resolve(event.payload);
            }
        }
        const set = this.handlers.get(event.type);
        if (set) for (const h of [...set]) h(event.payload, event);
    }
}
