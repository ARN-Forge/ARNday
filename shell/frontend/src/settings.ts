// SPDX-License-Identifier: MIT
//
// settings.ts — the Settings view (M3): provider, model, API key, about.
//
// Only real settings are shown: the provider and the model (settings.json has
// nothing else the backend uses yet). The model list comes from the engine
// (what the provider reported); a model id can also be typed.
//
// API keys are WRITE-ONLY:
//   * the field is type=password, never pre-filled, autocomplete off;
//   * the value is read once when "Save key" is pressed, sent with
//     secrets.set_api_key and the field is cleared as soon as the backend
//     answers OK; it is also cleared when another provider is chosen and when
//     the view is left, so one provider's key is never shown under another;
//   * the backend only ever answers api_key_configured: true/false;
//   * the key is never put into a URL, browser storage, the DOM (other than
//     the password field itself) or any log.

import type { AssistantController } from './assistant.ts';
import { toError } from './assistant.ts';
import { button, el } from './dom.ts';
import { apiKeyProblem, type EventPayloads, type ProviderInfo, type SettingsSnapshot } from './protocol.ts';

type AppInfo = Pick<EventPayloads['app.initialized'], 'app' | 'core_version' | 'protocol_version'>;

export class SettingsView {
    readonly root: HTMLElement;
    private readonly doc: Document;
    private readonly ctl: AssistantController;
    private snapshot: SettingsSnapshot | null = null;
    private info: AppInfo | null = null;
    /** The provider chosen in the form (may differ from the saved selection). */
    private chosen = '';
    private busy = false;
    private readonly offs: Array<() => void> = [];

    private readonly providers: HTMLElement;
    readonly model: HTMLInputElement;
    private readonly modelList: HTMLDataListElement;
    private readonly modelHelp: HTMLElement;
    readonly apply: HTMLButtonElement;
    readonly applyNote: HTMLElement;
    private readonly keyTitle: HTMLElement;
    private readonly keyStatus: HTMLElement;
    readonly keyInput: HTMLInputElement;
    readonly keySave: HTMLButtonElement;
    readonly keyRemove: HTMLButtonElement;
    readonly keyNote: HTMLElement;
    private readonly keyCard: HTMLElement;
    private readonly about: HTMLElement;

    constructor(doc: Document, ctl: AssistantController) {
        this.doc = doc;
        this.ctl = ctl;
        this.root = el(doc, 'section', 'view view-settings');
        this.root.setAttribute('aria-label', 'Settings');
        this.root.hidden = true;
        const inner = el(doc, 'div', 'settings-inner');
        inner.append(el(doc, 'h2', 'settings-title', 'Settings'));

        // ---- provider
        const pCard = el(doc, 'div', 'card');
        pCard.append(el(doc, 'h3', '', 'Provider'),
                     el(doc, 'p', 'help', 'Which service answers. The conversation continues when you switch.'));
        this.providers = el(doc, 'div', 'provider-list');
        this.providers.setAttribute('role', 'radiogroup');
        this.providers.setAttribute('aria-label', 'Provider');
        pCard.append(this.providers);

        // ---- model
        const mCard = el(doc, 'div', 'card');
        mCard.append(el(doc, 'h3', '', 'Model'));
        this.model = el(doc, 'input', 'field');
        this.model.type = 'text';
        this.model.placeholder = 'Provider default';
        this.model.spellcheck = false;
        this.model.autocomplete = 'off';
        this.model.setAttribute('aria-label', 'Model id');
        this.modelList = el(doc, 'datalist');
        this.modelList.id = 'arnday-model-options';
        this.model.setAttribute('list', this.modelList.id);
        this.modelHelp = el(doc, 'p', 'help', '');
        mCard.append(this.model, this.modelList, this.modelHelp);

        const actions = el(doc, 'div', 'settings-actions');
        this.apply = button(doc, 'btn btn-primary', 'Apply');
        this.applyNote = el(doc, 'span', 'note');
        this.applyNote.setAttribute('role', 'status');
        actions.append(this.apply, this.applyNote);

        // ---- API key
        this.keyCard = el(doc, 'div', 'card');
        this.keyTitle = el(doc, 'h3', '', 'API key');
        this.keyStatus = el(doc, 'p', 'key-status', '');
        const keyRow = el(doc, 'div', 'key-row');
        this.keyInput = el(doc, 'input', 'field');
        this.keyInput.type = 'password';
        this.keyInput.autocomplete = 'off';
        this.keyInput.spellcheck = false;
        this.keyInput.placeholder = 'Paste a new key';
        this.keyInput.setAttribute('aria-label', 'New API key');
        this.keyInput.setAttribute('data-lpignore', 'true');
        this.keySave = button(doc, 'btn btn-primary', 'Save key');
        this.keyRemove = button(doc, 'btn btn-ghost', 'Remove key');
        keyRow.append(this.keyInput, this.keySave, this.keyRemove);
        this.keyNote = el(doc, 'p', 'note');
        this.keyNote.setAttribute('role', 'status');
        this.keyCard.append(this.keyTitle, this.keyStatus, keyRow, this.keyNote,
            el(doc, 'p', 'help', 'The key goes straight to the system secret store. ARNday never shows it again, '
                + 'and it is not written to settings files or logs.'));

        // ---- about
        const aCard = el(doc, 'div', 'card');
        aCard.append(el(doc, 'h3', '', 'About'));
        this.about = el(doc, 'dl', 'about');
        aCard.append(this.about);

        inner.append(pCard, mCard, actions, this.keyCard, aCard);
        this.root.append(inner);

        // ---- interactions (bound once)
        this.providers.addEventListener('change', (e) => {
            const t = e.target as HTMLInputElement | null;
            if (t?.name === 'arnday-provider') this.choose(t.value);
        });
        this.model.addEventListener('input', () => this.renderActions());
        this.apply.addEventListener('click', () => void this.applySelection());
        this.keyInput.addEventListener('input', () => this.renderKey());
        this.keyInput.addEventListener('keydown', (e) => {
            if (e.key === 'Enter') {
                e.preventDefault();
                void this.saveKey();
            }
        });
        this.keySave.addEventListener('click', () => void this.saveKey());
        this.keyRemove.addEventListener('click', () => void this.removeKey());

        const b = ctl.bridge;
        this.offs.push(b.on('settings.updated', (s) => this.show(s)));
        this.offs.push(b.on('app.initialized', (p) => {
            this.info = { app: p.app, core_version: p.core_version, protocol_version: p.protocol_version };
            this.show(p.settings);
        }));
        this.offs.push(ctl.store.subscribe((c) => {
            if (c.kind === 'state' || c.kind === 'reset') this.renderModels();
        }));
    }

    dispose(): void {
        for (const off of this.offs.splice(0)) off();
    }

    /** Called by the app when the view becomes visible / hidden. */
    setVisible(visible: boolean): void {
        this.root.hidden = !visible;
        if (visible) {
            void this.ctl.bridge.request('settings.get', {}).catch(() => undefined);
        } else {
            this.clearKey();   // never leave a typed key behind
            this.keyNote.textContent = '';
        }
    }

    get chosenProvider(): string {
        return this.chosen;
    }

    // ------------------------------------------------------------ data
    show(s: SettingsSnapshot): void {
        const prev = this.snapshot;
        this.snapshot = s;
        if (!prev || !s.providers.some((p) => p.id === this.chosen)) this.chosen = s.selected_provider;
        // Refresh the model field unless the user is editing it.
        const untouched = !prev || this.model.value.trim() === (prev.selected_provider === this.chosen ? prev.selected_model : '');
        if (this.chosenIsSaved() && (untouched || prev?.selected_provider !== s.selected_provider)) {
            this.model.value = s.selected_model;
        }
        this.renderProviders();
        this.renderModels();
        this.renderKey();
        this.renderAbout();
        this.renderActions();
    }

    private chosenIsSaved(): boolean {
        return this.snapshot !== null && this.chosen === this.snapshot.selected_provider;
    }

    private provider(id = this.chosen): ProviderInfo | undefined {
        return this.snapshot?.providers.find((p) => p.id === id);
    }

    choose(id: string): void {
        if (id === this.chosen) return;
        this.chosen = id;
        this.clearKey();                      // a key typed for one provider never moves to another
        this.keyNote.textContent = '';
        this.model.value = this.chosenIsSaved() ? (this.snapshot?.selected_model ?? '') : '';
        this.renderProviders();
        this.renderModels();
        this.renderKey();
        this.renderActions();
    }

    // ------------------------------------------------------------ commands
    async applySelection(): Promise<void> {
        const s = this.snapshot;
        if (!s || this.busy) return;
        const payload: { selected_provider?: string; selected_model?: string } = {};
        if (this.chosen !== s.selected_provider) payload.selected_provider = this.chosen;
        const model = this.model.value.trim();
        if (model !== s.selected_model || payload.selected_provider !== undefined) payload.selected_model = model;
        if (payload.selected_provider === undefined && model === s.selected_model) return;
        this.busy = true;
        this.applyNote.textContent = 'Applying…';
        this.renderActions();
        try {
            await this.ctl.bridge.request('settings.update', payload);
            this.applyNote.textContent = 'Saved. The conversation continues with the new model.';
        } catch (e) {
            const err = toError(e);
            this.applyNote.textContent = err.code === 'busy' ? 'Stop the current answer first.' : `${err.message} (${err.code})`;
        } finally {
            this.busy = false;
            this.renderActions();
        }
    }

    async saveKey(): Promise<void> {
        const p = this.provider();
        if (!p || !p.requires_api_key || this.busy) return;
        const problem = apiKeyProblem(this.keyInput.value);
        if (problem) {
            this.keyNote.textContent = problem;
            return;
        }
        this.busy = true;
        this.keyNote.textContent = 'Saving…';
        this.renderKey();
        // Read the value once, at the last moment; it lives only in this call.
        const request = this.ctl.bridge.request('secrets.set_api_key', { provider: p.id, api_key: this.keyInput.value });
        try {
            await request;
            this.clearKey();
            this.keyNote.textContent = 'Key saved in the system secret store.';
        } catch (e) {
            const err = toError(e);
            this.keyNote.textContent = KEY_ERRORS[err.code] ?? `Could not save the key (${err.code}).`;
            if (err.code === 'invalid_api_key') this.keyInput.select();
        } finally {
            this.busy = false;
            this.renderKey();
        }
    }

    async removeKey(): Promise<void> {
        const p = this.provider();
        if (!p || !p.requires_api_key || this.busy) return;
        this.busy = true;
        this.keyNote.textContent = 'Removing…';
        this.renderKey();
        try {
            await this.ctl.bridge.request('secrets.clear_api_key', { provider: p.id });
            this.keyNote.textContent = 'Key removed.';
        } catch (e) {
            const err = toError(e);
            this.keyNote.textContent = KEY_ERRORS[err.code] ?? `Could not remove the key (${err.code}).`;
        } finally {
            this.busy = false;
            this.renderKey();
        }
    }

    private clearKey(): void {
        this.keyInput.value = '';
        this.renderKey();
    }

    // ------------------------------------------------------------ rendering
    private renderProviders(): void {
        const s = this.snapshot;
        if (!s) return;
        const d = this.doc;
        this.providers.replaceChildren(...s.providers.map((p) => {
            const label = el(d, 'label', 'provider-option');
            const radio = el(d, 'input');
            radio.type = 'radio';
            radio.name = 'arnday-provider';
            radio.value = p.id;
            radio.checked = p.id === this.chosen;
            const text = el(d, 'span', 'provider-label', p.label);
            const badge = !p.requires_api_key ? el(d, 'span', 'tag tag-muted', 'No key needed')
                : p.api_key_configured ? el(d, 'span', 'tag tag-ok', 'Key stored') : el(d, 'span', 'tag tag-warn', 'No key');
            label.append(radio, text, badge);
            if (p.id === s.selected_provider) label.append(el(d, 'span', 'tag', 'In use'));
            return label;
        }));
    }

    private renderModels(): void {
        const e = this.ctl.store.engine;
        const label = this.provider()?.label ?? '';
        const showsEngine = this.chosenIsSaved() && e.ready && Array.isArray(e.models);
        const models = showsEngine ? (e.models ?? []) : [];
        this.modelList.replaceChildren(...models.map((m) => {
            const o = el(this.doc, 'option');
            o.value = m;
            return o;
        }));
        this.modelHelp.textContent = showsEngine
            ? `${models.length} model${models.length === 1 ? '' : 's'} reported by ${label}. Leave empty for the provider default.`
            : 'Leave empty for the provider default. The list of models appears once this provider is in use.';
    }

    private renderKey(): void {
        const p = this.provider();
        const needed = p?.requires_api_key ?? false;
        this.keyCard.hidden = !p;
        this.keyTitle.textContent = p ? `API key — ${p.label}` : 'API key';
        this.keyStatus.textContent = !needed ? 'This provider does not use an API key.'
            : p?.api_key_configured ? 'A key is stored.' : 'No key stored.';
        this.keyStatus.className = `key-status ${!needed ? '' : p?.api_key_configured ? 'ok' : 'warn'}`;
        this.keyInput.disabled = !needed || this.busy;
        this.keySave.disabled = !needed || this.busy || this.keyInput.value.length === 0;
        this.keyRemove.disabled = !needed || this.busy || !p?.api_key_configured;
    }

    private renderActions(): void {
        const s = this.snapshot;
        const changed = s !== null && (this.chosen !== s.selected_provider || this.model.value.trim() !== s.selected_model);
        this.apply.disabled = !changed || this.busy;
    }

    private renderAbout(): void {
        const d = this.doc;
        const rows: Array<[string, string]> = [
            ['ARNday', this.info?.app.version ?? '—'],
            ['ARN Core', this.info?.core_version ?? '—'],
            ['Protocol', this.info ? `ShellBridge v${this.info.protocol_version}` : '—'],
            ['Connection', connectionLabel(this.ctl.bridge.transportName)],
        ];
        this.about.replaceChildren(...rows.flatMap(([k, v]) => [el(d, 'dt', '', k), el(d, 'dd', '', v)]));
    }
}

function connectionLabel(transport: string): string {
    if (transport === 'webview2') return 'WebView2';
    if (transport === 'webkitgtk') return 'WebKitGTK';
    return 'In-page mock (development)';
}

const KEY_ERRORS: Record<string, string> = {
    invalid_api_key: 'That does not look like an API key (no spaces, quotes or non-ASCII characters).',
    secret_store_unsupported: 'This system has no secure secret store, so the key was not saved.',
    secret_store_failed: 'The system secret store refused the key. Nothing was saved.',
    key_not_required: 'This provider does not use an API key.',
    unknown_provider: 'Unknown provider.',
    busy: 'Stop the current answer first (this provider is answering).',
    timeout: 'The backend did not answer. The key may not have been saved.',
};
