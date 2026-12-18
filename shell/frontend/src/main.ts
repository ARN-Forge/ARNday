// SPDX-License-Identifier: MIT
//
// main.ts — ARNday shell page (M3).
//
// Production bundle (npm run build): talks to the C++ backend through the
// native shell only (WebView2 on Windows, WebKitGTK on Linux); the mock backend
// is compiled out (__ARNDAY_MOCK__ = false).
// Development bundle (npm run build:dev): outside the shell it falls back to
// the in-page MockBackend so the UI can be worked on in a normal browser.

import { App } from './app.ts';
import { MockBackend } from './mock-backend.ts';
import { ShellBridgeClient } from './shellbridge.ts';
import { MockTransport, nativeTransport, type Transport } from './transport.ts';

declare const __ARNDAY_MOCK__: boolean;

function pickTransport(): Transport | null {
    const native = nativeTransport();
    if (native) return native;
    if (__ARNDAY_MOCK__) return new MockTransport(new MockBackend({ chunkDelayMs: 30 }));
    return null;
}

const mount = document.getElementById('app');
const transport = pickTransport();
if (mount && !transport) {
    const p = document.createElement('p');
    p.className = 'standalone';
    p.textContent = 'This page runs inside the ARNday application only.';
    mount.replaceChildren(p);
} else if (mount && transport) {
    const app = new App(document, mount, new ShellBridgeClient(transport));
    document.body.dataset.transport = transport.name;
    void app.start();
}
