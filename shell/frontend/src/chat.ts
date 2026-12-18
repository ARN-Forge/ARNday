// SPDX-License-Identifier: MIT
//
// chat.ts — the Chat view (M3).
//
// Rendering rules:
//   * one element per transcript item, keyed by item id; a change touches only
//     its own element (a streamed delta never re-renders the list);
//   * streamed Markdown is re-rendered at most once per frame per message;
//     very long answers stream as plain text and get Markdown once complete;
//   * text from the model or the backend only ever reaches the DOM through
//     textContent or the safe Markdown builder (markdown.ts);
//   * one delegated click handler for all confirmation cards (no handler per
//     item, so nothing accumulates however long the conversation gets);
//   * smart autoscroll: follows new content only while the user is at the
//     bottom; otherwise a "Jump to latest" button appears.

import type { AssistantController } from './assistant.ts';
import type { Change, ViewItem } from './conversation.ts';
import { button, clock, el } from './dom.ts';
import { renderMarkdown } from './markdown.ts';
import type { ConfirmationItem } from './protocol.ts';
import { PHASE_LABEL, type Phase } from './state.ts';

/** Longer answers stream as plain text and are rendered as Markdown when complete. */
export const STREAM_MARKDOWN_LIMIT = 48 * 1024;
const PREVIEW_LIMIT = 4000;
const STICK_PX = 64;

export interface ChatViewOptions {
    /** Frame scheduler (tests pass a synchronous or microtask one). */
    schedule?: (fn: () => void) => void;
    /** "Open Settings" from the empty state / unavailable engine. */
    openSettings?: () => void;
}

const TOOL_STATUS: Record<string, string> = {
    running: 'running…', completed: 'done', failed: 'failed', canceled: 'cancelled',
};
const CARD_OUTCOME: Record<string, string> = {
    approved: 'Approved', rejected: 'Rejected', timeout: 'Timed out — not run', canceled: 'Cancelled — not run',
};

export class ChatView {
    readonly root: HTMLElement;
    private readonly doc: Document;
    private readonly ctl: AssistantController;
    private readonly schedule: (fn: () => void) => void;
    private readonly openSettings: (() => void) | undefined;
    private readonly elements = new Map<string, HTMLElement>();
    private readonly dirty = new Set<string>();
    private flushQueued = false;
    private stick = true;
    private unseen = false;
    private readonly offs: Array<() => void> = [];

    private readonly engineDot: HTMLElement;
    private readonly engineText: HTMLElement;
    private readonly newChat: HTMLButtonElement;
    readonly scroller: HTMLElement;
    readonly thread: HTMLElement;
    private readonly empty: HTMLElement;
    private readonly emptyHint: HTMLElement;
    private readonly emptyAction: HTMLButtonElement;
    private readonly jump: HTMLButtonElement;
    private readonly statusDot: HTMLElement;
    private readonly statusText: HTMLElement;
    private readonly banner: HTMLElement;
    readonly input: HTMLTextAreaElement;
    readonly send: HTMLButtonElement;
    readonly stop: HTMLButtonElement;

    constructor(doc: Document, ctl: AssistantController, opts: ChatViewOptions = {}) {
        this.doc = doc;
        this.ctl = ctl;
        this.schedule = opts.schedule ?? ((fn) => requestAnimationFrame(() => fn()));
        this.openSettings = opts.openSettings;

        this.root = el(doc, 'section', 'view view-chat');
        this.root.setAttribute('aria-label', 'Chat');

        const head = el(doc, 'header', 'chat-head');
        const pill = el(doc, 'div', 'engine-pill');
        this.engineDot = el(doc, 'span', 'dot');
        this.engineText = el(doc, 'span', 'engine-text', 'Starting…');
        pill.append(this.engineDot, this.engineText);
        this.newChat = button(doc, 'btn btn-ghost', 'New chat', 'Start a new conversation');
        head.append(pill, el(doc, 'div', 'spacer'), this.newChat);

        this.scroller = el(doc, 'div', 'scroller');
        this.thread = el(doc, 'div', 'thread');
        this.thread.setAttribute('role', 'log');
        this.thread.setAttribute('aria-live', 'polite');
        this.empty = el(doc, 'div', 'empty');
        const mark = el(doc, 'div', 'empty-mark', 'ARNday');
        const lead = el(doc, 'p', 'empty-lead', 'What can I help you with?');
        this.emptyHint = el(doc, 'p', 'empty-hint', 'Enter sends · Shift+Enter adds a line · Esc stops an answer');
        this.emptyAction = button(doc, 'btn btn-ghost', 'Open Settings');
        this.emptyAction.hidden = true;
        this.empty.append(mark, lead, this.emptyHint, this.emptyAction);
        this.scroller.append(this.empty, this.thread);
        this.jump = button(doc, 'jump', 'Jump to latest ↓');
        this.jump.hidden = true;

        const status = el(doc, 'div', 'statusline');
        this.statusDot = el(doc, 'span', 'phase-dot');
        this.statusText = el(doc, 'span', 'phase-text', 'Connecting…');
        status.append(this.statusDot, this.statusText);
        this.banner = el(doc, 'div', 'banner');
        this.banner.setAttribute('role', 'alert');
        this.banner.hidden = true;

        const composer = el(doc, 'div', 'composer');
        this.input = el(doc, 'textarea', 'composer-input');
        this.input.rows = 1;
        this.input.placeholder = 'Message ARNday';
        this.input.setAttribute('aria-label', 'Message');
        this.input.spellcheck = true;
        this.send = button(doc, 'btn btn-primary composer-send', 'Send', 'Send (Enter)');
        this.stop = button(doc, 'btn btn-danger composer-stop', 'Stop', 'Stop the answer (Esc)');
        this.stop.hidden = true;
        composer.append(this.input, this.send, this.stop);

        const main = el(doc, 'div', 'chat-main');
        main.append(this.scroller, this.jump);
        this.root.append(head, main, this.banner, status, composer);

        // ---- interactions (all bound once) ----
        this.send.addEventListener('click', () => void this.submit());
        this.stop.addEventListener('click', () => void ctl.cancel());
        this.newChat.addEventListener('click', () => void this.startNewChat());
        this.emptyAction.addEventListener('click', () => this.openSettings?.());
        this.jump.addEventListener('click', () => this.scrollToEnd(true));
        this.input.addEventListener('keydown', (e) => this.onKey(e));
        this.input.addEventListener('input', () => {
            this.autosize();
            this.renderComposer();
        });
        this.scroller.addEventListener('scroll', () => {
            this.stick = this.atBottom();
            if (this.stick) this.setUnseen(false);
        });
        this.thread.addEventListener('click', (e) => this.onThreadClick(e));

        this.offs.push(ctl.store.subscribe((c) => this.onChange(c)));
        this.offs.push(ctl.onConnection(() => this.renderState()));
        this.rebuild();
        this.renderState();
    }

    dispose(): void {
        for (const off of this.offs.splice(0)) off();
    }

    get renderedCount(): number {
        return this.elements.size;
    }

    focusInput(): void {
        this.input.focus();
    }

    // ------------------------------------------------------------ actions
    async submit(): Promise<void> {
        const text = this.input.value;
        const s = this.ctl.store;
        if (!text.trim() || s.busy || !s.engine.ready || !s.synced) return;
        this.input.value = '';
        this.autosize();
        this.stick = true;
        const r = await this.ctl.submit(text);
        if (!r.ok && !this.input.value) this.input.value = text;   // nothing lost when it was refused
        this.renderComposer();
    }

    private async startNewChat(): Promise<void> {
        if (await this.ctl.newConversation()) this.input.focus();
    }

    private onKey(e: KeyboardEvent): void {
        if (e.key === 'Enter' && !e.shiftKey && !e.isComposing) {
            e.preventDefault();
            void this.submit();
        } else if (e.key === 'Escape' && this.ctl.store.busy) {
            e.preventDefault();
            void this.ctl.cancel();
        }
    }

    private onThreadClick(e: Event): void {
        const target = e.target as Element | null;
        const btn = target?.closest?.('button[data-action]') as HTMLButtonElement | null;
        if (!btn || btn.disabled) return;
        const item = this.ctl.store.get(btn.dataset.item ?? '');
        if (!item || item.kind !== 'confirmation') return;
        // Disable both buttons at once; the controller ignores repeated clicks too.
        for (const b of btn.parentElement?.querySelectorAll('button') ?? []) (b as HTMLButtonElement).disabled = true;
        void this.ctl.respond(item, btn.dataset.action === 'approve');
    }

    // ------------------------------------------------------------ store changes
    private onChange(c: Change): void {
        switch (c.kind) {
        case 'reset':
            this.rebuild();
            break;
        case 'add': {
            const node = this.render(c.item);
            this.thread.appendChild(node);
            this.elements.set(c.item.id, node);
            this.afterContent();
            break;
        }
        case 'update': {
            const old = this.elements.get(c.item.id);
            const node = this.render(c.item);
            if (old) old.replaceWith(node);
            else this.thread.appendChild(node);
            this.elements.set(c.item.id, node);
            this.afterContent();
            break;
        }
        case 'text':
            this.dirty.add(c.item.id);
            this.queueFlush();
            break;
        case 'remove':
            for (const id of c.ids) {
                this.elements.get(id)?.remove();
                this.elements.delete(id);
                this.dirty.delete(id);
            }
            break;
        case 'state':
            this.renderState();
            return;
        }
        this.renderEmpty();
    }

    private rebuild(): void {
        this.elements.clear();
        this.dirty.clear();
        const nodes: HTMLElement[] = [];
        for (const item of this.ctl.store.items) {
            const node = this.render(item);
            this.elements.set(item.id, node);
            nodes.push(node);
        }
        this.thread.replaceChildren(...nodes);
        this.renderEmpty();
        this.stick = true;
        this.scrollToEnd(false);
    }

    private queueFlush(): void {
        if (this.flushQueued) return;
        this.flushQueued = true;
        this.schedule(() => this.flush());
    }

    /** Re-render the streamed messages that changed since the last frame. */
    flush(): void {
        this.flushQueued = false;
        for (const id of this.dirty) {
            const item = this.ctl.store.get(id);
            const node = this.elements.get(id);
            if (!item || !node || item.kind !== 'assistant') continue;
            const body = node.querySelector('.md');
            if (body) this.fillAnswer(body as HTMLElement, item.text, item.status === 'streaming');
        }
        this.dirty.clear();
        this.afterContent();
    }

    // ------------------------------------------------------------ rendering
    private fillAnswer(body: HTMLElement, text: string, streaming: boolean): void {
        if (streaming && text.length > STREAM_MARKDOWN_LIMIT) {
            body.textContent = text;
            body.classList.add('plain');
        } else {
            body.replaceChildren(renderMarkdown(text, this.doc));
            body.classList.remove('plain');
        }
    }

    private render(item: ViewItem): HTMLElement {
        const d = this.doc;
        switch (item.kind) {
        case 'user':
        case 'local_user': {
            const row = el(d, 'div', 'msg msg-user');
            const bubble = el(d, 'div', 'bubble', item.text);
            const meta = el(d, 'div', 'meta');
            meta.append(el(d, 'span', 'time', clock(item.created_at)));
            if (item.kind === 'local_user') {
                if (item.status === 'sending') meta.append(el(d, 'span', 'tag', 'Sending…'));
                else meta.append(el(d, 'span', 'tag tag-bad', `Not sent: ${item.error ?? 'refused'}`));
            } else {
                if (item.status === 'cancelled') meta.append(el(d, 'span', 'tag', 'Stopped'));
                if (item.status === 'failed') meta.append(el(d, 'span', 'tag tag-bad', 'Failed'));
                if (item.status === 'completed' && !item.in_context) {
                    const t = el(d, 'span', 'tag tag-muted', 'Not in context');
                    t.title = 'The assistant no longer has this message in its working memory.';
                    meta.append(t);
                }
                if (!item.in_context) row.classList.add('out-of-context');
            }
            row.append(bubble, meta);
            row.dataset.item = item.id;
            return row;
        }
        case 'assistant': {
            const row = el(d, 'div', 'msg msg-assistant');
            if (item.status === 'streaming') row.classList.add('streaming');
            const body = el(d, 'div', 'md');
            this.fillAnswer(body, item.text, item.status === 'streaming');
            row.append(body);
            if (item.status === 'cancelled' || item.status === 'failed') {
                const meta = el(d, 'div', 'meta');
                meta.append(el(d, 'span', item.status === 'failed' ? 'tag tag-bad' : 'tag',
                               item.status === 'failed' ? 'Answer failed' : 'Stopped'));
                row.append(meta);
            }
            row.dataset.item = item.id;
            return row;
        }
        case 'tool': {
            const row = el(d, 'div', `tool tool-${item.status}`);
            row.append(el(d, 'span', 'tool-icon', '⚙'), el(d, 'span', 'tool-name', item.name),
                       el(d, 'span', 'tool-status', TOOL_STATUS[item.status] ?? item.status));
            if (item.error) row.append(el(d, 'span', 'tool-error', item.error));
            row.dataset.item = item.id;
            return row;
        }
        case 'confirmation':
            return this.renderCard(item);
        case 'error': {
            const row = el(d, 'div', 'msg-error');
            row.append(el(d, 'span', 'msg-error-icon', '!'), el(d, 'span', 'msg-error-text', item.message),
                       el(d, 'span', 'msg-error-code', item.code));
            row.dataset.item = item.id;
            return row;
        }
        case 'notice': {
            const row = el(d, 'div', 'notice', item.text);
            row.dataset.item = item.id;
            return row;
        }
        }
    }

    private renderCard(item: ConfirmationItem): HTMLElement {
        const d = this.doc;
        const card = el(d, 'div', `card-confirm status-${item.status}`);
        card.setAttribute('role', 'group');
        card.setAttribute('aria-label', `Confirmation for ${item.tool_name}`);
        const head = el(d, 'div', 'card-head');
        head.append(el(d, 'span', 'card-title', 'Confirmation required'), el(d, 'span', 'card-tool', item.tool_name));
        if (item.changes_state) head.append(el(d, 'span', 'tag tag-warn', 'Changes data'));
        card.append(head, el(d, 'p', 'card-summary', item.summary));
        if (item.preview !== null && item.preview !== undefined) {
            let text: string;
            try {
                text = typeof item.preview === 'string' ? item.preview : JSON.stringify(item.preview, null, 2);
            } catch {
                text = String(item.preview);
            }
            if (text.length > PREVIEW_LIMIT) text = text.slice(0, PREVIEW_LIMIT) + '\n…';
            card.append(el(d, 'pre', 'card-preview', text));
        }
        const note = this.ctl.answering.get(item.confirmation_id);
        if (item.status === 'pending') {
            const actions = el(d, 'div', 'card-actions');
            const reject = button(d, 'btn btn-ghost', 'Reject');
            const approve = button(d, 'btn btn-primary', 'Approve');
            reject.dataset.action = 'reject';
            approve.dataset.action = 'approve';
            reject.dataset.item = approve.dataset.item = item.id;
            const live = this.ctl.store.activeTurn === item.turn_id && this.ctl.connection === 'connected';
            reject.disabled = approve.disabled = note !== undefined || !live;
            actions.append(reject, approve);
            card.append(actions);
            if (note) card.append(el(d, 'div', 'card-note', note));
        } else {
            card.append(el(d, 'div', 'card-outcome', CARD_OUTCOME[item.status] ?? item.status));
        }
        card.dataset.item = item.id;
        return card;
    }

    private renderEmpty(): void {
        const s = this.ctl.store;
        this.empty.hidden = !s.synced || s.items.length > 0;
        const unavailable = s.engine.state === 'unavailable' || s.engine.state === 'error';
        this.emptyAction.hidden = !unavailable;
        this.emptyHint.textContent = unavailable
            ? `The assistant is not available: ${s.engine.error?.message ?? 'no provider configured'}`
            : 'Enter sends · Shift+Enter adds a line · Esc stops an answer';
    }

    renderState(): void {
        const s = this.ctl.store;
        const e = s.engine;
        this.engineDot.className = `dot dot-${e.state}`;
        this.engineText.textContent = e.ready ? `${e.provider ?? ''} · ${e.model || 'default model'}`
            : e.state === 'starting' ? 'Starting…'
            : `Unavailable${e.error ? ': ' + e.error.message : ''}`;
        this.engineText.title = this.engineText.textContent;

        const conn = this.ctl.connection;
        let phase: Phase | 'offline' | 'connecting' = s.phase;
        let label = PHASE_LABEL[s.phase];
        if (conn === 'connecting' || !s.synced) {
            phase = 'connecting';
            label = 'Connecting…';
        } else if (conn === 'offline') {
            phase = 'offline';
            label = 'Not connected to the ARNday backend';
        } else if (s.phase === 'idle' && s.lastOutcome === 'cancelled') {
            label = 'Stopped';
        } else if (s.busy && s.activity && s.phase !== 'waiting_confirmation' && s.phase !== 'cancelling') {
            label = `${PHASE_LABEL[s.phase]} · ${s.activity}`;
        }
        this.statusDot.className = `phase-dot phase-${phase}`;
        this.statusText.textContent = label;
        this.root.dataset.phase = s.phase;

        const bannerText = conn === 'resyncing' ? 'Re-synchronising the conversation…'
            : conn === 'offline' ? 'The ARNday backend is not responding.'
            : s.lastError && !s.busy && s.phase !== 'error' ? `${s.lastError.message} (${s.lastError.code})` : '';
        this.banner.hidden = bannerText === '';
        this.banner.textContent = bannerText;
        this.renderEmpty();
        this.renderComposer();
        // Cards depend on the connection / active turn: refresh pending ones.
        for (const item of s.items) {
            if (item.kind === 'confirmation' && item.status === 'pending') {
                const old = this.elements.get(item.id);
                const node = this.renderCard(item);
                if (old) old.replaceWith(node);
                this.elements.set(item.id, node);
            }
        }
    }

    private renderComposer(): void {
        const s = this.ctl.store;
        const usable = s.engine.ready && s.synced && this.ctl.connection === 'connected';
        this.send.hidden = s.busy;
        this.stop.hidden = !s.busy;
        this.stop.disabled = s.phase === 'cancelling';
        this.send.disabled = !usable || s.busy || !this.input.value.trim();
        this.input.disabled = !usable;
        this.newChat.disabled = s.busy || !s.synced || this.ctl.connection !== 'connected';
    }

    private autosize(): void {
        this.input.style.height = 'auto';
        this.input.style.height = `${Math.min(this.input.scrollHeight, 240)}px`;
    }

    // ------------------------------------------------------------ scrolling
    private atBottom(): boolean {
        const s = this.scroller;
        return s.scrollHeight - s.scrollTop - s.clientHeight <= STICK_PX;
    }

    private afterContent(): void {
        if (this.stick) this.scrollToEnd(false);
        else this.setUnseen(true);
    }

    private scrollToEnd(user: boolean): void {
        this.scroller.scrollTop = this.scroller.scrollHeight;
        if (user) this.stick = true;
        this.setUnseen(false);
    }

    private setUnseen(v: boolean): void {
        if (this.unseen === v) return;
        this.unseen = v;
        this.jump.hidden = !v;
    }
}
