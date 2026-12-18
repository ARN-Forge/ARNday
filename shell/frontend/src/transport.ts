// SPDX-License-Identifier: MIT
//
// transport.ts — how JSON messages travel between the page and the backend.
//
//   WebView2Transport : window.chrome.webview (production, inside arnday_shell)
//   MockTransport     : an in-page fake backend (browser development and tests)
//
// The transport only moves plain objects; validation is done by shellbridge.ts
// (inbound) and by the C++ ShellBridge (outbound commands).

export interface Transport {
    readonly name: 'webview2' | 'mock';
    send(message: object): void;
    onMessage(handler: (raw: unknown) => void): void;
}

interface WebView2Api {
    postMessage(message: unknown): void;
    addEventListener(type: 'message', listener: (e: { data: unknown }) => void): void;
}

export function webView2Api(): WebView2Api | null {
    const w = globalThis as unknown as { chrome?: { webview?: WebView2Api } };
    return w.chrome?.webview ?? null;
}

export class WebView2Transport implements Transport {
    readonly name = 'webview2' as const;
    private readonly api: WebView2Api;

    constructor(api: WebView2Api) {
        this.api = api;
    }

    send(message: object): void {
        // postMessage with an object: WebView2 delivers it as JSON to C++
        // (WebMessageAsJson); the C++ side re-validates everything.
        this.api.postMessage(message);
    }

    onMessage(handler: (raw: unknown) => void): void {
        this.api.addEventListener('message', (e) => handler(e.data));
    }
}

/** The backend side of a MockTransport. */
export interface MockPeer {
    receive(message: unknown, reply: (raw: unknown) => void): void;
}

/**
 * Delivers messages asynchronously in both directions (like the real bridge),
 * cloning them through JSON so neither side can share object references.
 */
export class MockTransport implements Transport {
    readonly name = 'mock' as const;
    private handler: ((raw: unknown) => void) | null = null;
    private readonly peer: MockPeer;
    readonly sent: unknown[] = [];

    constructor(peer: MockPeer) {
        this.peer = peer;
    }

    send(message: object): void {
        const copy: unknown = JSON.parse(JSON.stringify(message));
        this.sent.push(copy);
        queueMicrotask(() => this.peer.receive(copy, (raw) => this.deliver(raw)));
    }

    onMessage(handler: (raw: unknown) => void): void {
        this.handler = handler;
    }

    /** Push a raw message to the page (also used by tests to inject garbage). */
    deliver(raw: unknown): void {
        const copy: unknown = raw === undefined ? undefined : JSON.parse(JSON.stringify(raw));
        queueMicrotask(() => this.handler?.(copy));
    }
}
