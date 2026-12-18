// SPDX-License-Identifier: MIT
//
// transport.ts — the only place that knows which native shell hosts the page.
//
// The frontend talks to the C++ backend through this small interface, so the
// rest of the UI is identical under WebView2 (Windows), WebKitGTK (Linux),
// Qt WebEngine/WebChannel, or a plain browser during development. Messages are
// plain JSON objects in both directions; every inbound message is untrusted and
// must be validated by the receiver (see parseOrbMessage).

export interface HostTransport {
    readonly name: 'webview2' | 'webkitgtk' | 'none';
    send(msg: Record<string, unknown>): void;
    onMessage(cb: (raw: unknown) => void): void;
}

interface WebView2Bridge {
    postMessage(msg: unknown): void;
    addEventListener(type: 'message', cb: (e: { data: unknown }) => void): void;
}

interface WebKitBridge {
    messageHandlers?: { arnday?: { postMessage(msg: unknown): void } };
}

export function detectTransport(): HostTransport {
    const w = window as unknown as {
        chrome?: { webview?: WebView2Bridge };
        webkit?: WebKitBridge;
        __arndayReceive?: (json: string) => void;
    };

    const wv2 = w.chrome?.webview;
    if (wv2) {
        return {
            name: 'webview2',
            send: (msg) => wv2.postMessage(msg),
            onMessage: (cb) => wv2.addEventListener('message', (e) => cb(e.data)),
        };
    }

    const wk = w.webkit?.messageHandlers?.arnday;
    if (wk) {
        let listener: ((raw: unknown) => void) | null = null;
        // The GTK host calls window.__arndayReceive(jsonString).
        w.__arndayReceive = (json: string) => {
            try { listener?.(JSON.parse(json)); } catch { /* malformed: ignore */ }
        };
        return {
            name: 'webkitgtk',
            send: (msg) => wk.postMessage(msg),
            onMessage: (cb) => { listener = cb; },
        };
    }

    return {
        name: 'none',
        send: () => { /* no host: development in a normal browser */ },
        onMessage: () => { /* nothing will arrive */ },
    };
}
