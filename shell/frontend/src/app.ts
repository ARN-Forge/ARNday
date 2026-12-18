// SPDX-License-Identifier: MIT
//
// app.ts — the ARNday window (M3): navigation rail + Chat and Settings views.
// Both views are created once and only shown/hidden, so switching back and
// forth never re-creates elements or re-binds handlers.

import { AssistantController, type ControllerOptions } from './assistant.ts';
import { ChatView } from './chat.ts';
import { button, el } from './dom.ts';
import { SettingsView } from './settings.ts';
import type { ShellBridgeClient } from './shellbridge.ts';

export type ViewName = 'chat' | 'settings';

export interface AppOptions extends ControllerOptions {
    schedule?: (fn: () => void) => void;
}

export class App {
    readonly controller: AssistantController;
    readonly chat: ChatView;
    readonly settings: SettingsView;
    readonly root: HTMLElement;
    view: ViewName = 'chat';
    private readonly tabs: Record<ViewName, HTMLButtonElement>;
    private readonly connDot: HTMLElement;
    private readonly offs: Array<() => void> = [];

    constructor(doc: Document, mount: HTMLElement, bridge: ShellBridgeClient, opts: AppOptions = {}) {
        this.controller = new AssistantController(bridge, undefined, opts);
        this.chat = new ChatView(doc, this.controller, {
            ...(opts.schedule ? { schedule: opts.schedule } : {}),
            openSettings: () => this.navigate('settings'),
        });
        this.settings = new SettingsView(doc, this.controller);

        this.root = el(doc, 'div', 'app');
        const rail = el(doc, 'nav', 'rail');
        rail.setAttribute('aria-label', 'ARNday');
        const brand = el(doc, 'div', 'brand');
        brand.append(el(doc, 'span', 'brand-mark', 'A'), el(doc, 'span', 'brand-name', 'ARNday'));
        this.tabs = {
            chat: button(doc, 'nav-btn', 'Chat'),
            settings: button(doc, 'nav-btn', 'Settings'),
        };
        this.tabs.chat.dataset.view = 'chat';
        this.tabs.settings.dataset.view = 'settings';
        this.connDot = el(doc, 'span', 'conn conn-connecting');
        this.connDot.title = 'Connecting to the backend';
        rail.append(brand, this.tabs.chat, this.tabs.settings, el(doc, 'div', 'spacer'), this.connDot);
        const views = el(doc, 'main', 'views');
        views.append(this.chat.root, this.settings.root);
        this.root.append(rail, views);
        mount.classList.remove('boot');      // the start-up placeholder layout no longer applies
        mount.replaceChildren(this.root);

        rail.addEventListener('click', (e) => {
            const b = (e.target as Element | null)?.closest?.('button[data-view]') as HTMLButtonElement | null;
            if (b?.dataset.view === 'chat' || b?.dataset.view === 'settings') this.navigate(b.dataset.view);
        });
        doc.addEventListener('keydown', (e) => {
            if (e.key === 'Escape' && this.view === 'settings') this.navigate('chat');
            if ((e.ctrlKey || e.metaKey) && e.key === ',') {
                e.preventDefault();
                this.navigate('settings');
            }
        });
        this.offs.push(this.controller.onConnection(() => this.renderConnection()));
        this.navigate('chat');
        this.renderConnection();
    }

    navigate(view: ViewName): void {
        this.view = view;
        this.chat.root.hidden = view !== 'chat';
        this.settings.setVisible(view === 'settings');
        for (const [name, tab] of Object.entries(this.tabs)) {
            if (name === view) tab.setAttribute('aria-current', 'page');
            else tab.removeAttribute('aria-current');
        }
        if (view === 'chat') this.chat.focusInput();
    }

    start(): Promise<boolean> {
        return this.controller.connect();
    }

    dispose(): void {
        for (const off of this.offs.splice(0)) off();
        this.chat.dispose();
        this.settings.dispose();
        this.controller.dispose();
    }

    private renderConnection(): void {
        const c = this.controller.connection;
        this.connDot.className = `conn conn-${c}`;
        this.connDot.title = c === 'connected' ? 'Connected to the backend'
            : c === 'resyncing' ? 'Re-synchronising' : c === 'offline' ? 'Backend not responding' : 'Connecting';
    }
}
