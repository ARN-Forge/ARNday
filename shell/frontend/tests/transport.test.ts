// SPDX-License-Identifier: MIT
//
// Native transports (M6): which one the page picks and how WebKitGtkTransport
// moves messages, with fake host objects instead of a real web view.

import { afterEach, describe, test } from 'node:test';
import assert from 'node:assert/strict';
import {
    WEBKITGTK_HOST_EVENT,
    WebKitGtkTransport,
    WebView2Transport,
    nativeTransport,
    webKitGtkApi,
} from '../src/transport.ts';

const g = globalThis as unknown as Record<string, unknown>;

afterEach(() => {
    delete g.chrome;
    delete g.webkit;
});

describe('nativeTransport', () => {
    test('null outside a native shell', () => {
        assert.equal(nativeTransport(), null);
        assert.equal(webKitGtkApi(), null);
    });

    test('picks WebKitGTK when only its message handler exists', () => {
        g.webkit = { messageHandlers: { arnday: { postMessage() {} } } };
        assert.equal(nativeTransport()?.name, 'webkitgtk');
    });

    test('ignores other WebKit handlers and a handler without postMessage', () => {
        g.webkit = { messageHandlers: { other: { postMessage() {} } } };
        assert.equal(nativeTransport(), null);
        g.webkit = { messageHandlers: { arnday: {} } };
        assert.equal(nativeTransport(), null);
    });

    test('prefers WebView2 when both are present', () => {
        g.chrome = { webview: { postMessage() {}, addEventListener() {} } };
        g.webkit = { messageHandlers: { arnday: { postMessage() {} } } };
        const t = nativeTransport();
        assert.equal(t?.name, 'webview2');
        assert.ok(t instanceof WebView2Transport);
    });
});

describe('WebKitGtkTransport', () => {
    test('send posts the object to the script message handler', () => {
        const posted: unknown[] = [];
        const t = new WebKitGtkTransport({ postMessage: (m) => posted.push(m) }, new EventTarget());
        const msg = { v: 1, kind: 'command', id: 'f1', name: 'hello', payload: {} };
        t.send(msg);
        assert.deepEqual(posted, [msg]);
    });

    test('host events reach the handler with their detail', () => {
        const target = new EventTarget();
        const t = new WebKitGtkTransport({ postMessage() {} }, target);
        const got: unknown[] = [];
        t.onMessage((raw) => got.push(raw));
        const detail = { v: 1, kind: 'event', seq: 1, type: 'engine.ready', payload: { text: '<b>"x"</b>\u2028' } };
        target.dispatchEvent(new CustomEvent(WEBKITGTK_HOST_EVENT, { detail }));
        target.dispatchEvent(new CustomEvent('some-other-event', { detail: 'ignored' }));
        assert.deepEqual(got, [detail]);
    });

    test('a host event without detail is passed on as null for the bridge to reject', () => {
        const target = new EventTarget();
        const t = new WebKitGtkTransport({ postMessage() {} }, target);
        const got: unknown[] = [];
        t.onMessage((raw) => got.push(raw));
        target.dispatchEvent(new Event(WEBKITGTK_HOST_EVENT));
        assert.deepEqual(got, [undefined]);
    });
});
