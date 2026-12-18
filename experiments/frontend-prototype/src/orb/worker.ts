// SPDX-License-Identifier: MIT
//
// worker.ts — runs OrbEngine inside a dedicated Worker on an OffscreenCanvas.
//
// Why: the page's main thread will later also run the chat UI, markdown
// rendering, settings, etc. With the orb in a Worker, a long task on the main
// thread (a big DOM update) cannot stall the animation (measured: 60 fps with
// the main thread blocked 150 ms every second), and the animation never
// competes with UI work for the main thread.

import { OrbEngine, type EngineStats } from './engine.ts';
import { parseOrbMessage } from './protocol.ts';
import { WebGLOrbRenderer } from './renderer-webgl.ts';
import type { ToWorker, FromWorker } from './worker-protocol.ts';

interface WorkerScope {
    postMessage(msg: FromWorker): void;
    onmessage: ((e: MessageEvent<ToWorker>) => void) | null;
    requestAnimationFrame(cb: (t: number) => void): number;
    cancelAnimationFrame(id: number): void;
    setTimeout(cb: () => void, ms: number): number;
    clearTimeout(id: number): void;
}
const scope = globalThis as unknown as WorkerScope;

let engine: OrbEngine | null = null;

const epochNow = (): number => performance.timeOrigin + performance.now();

scope.onmessage = (e: MessageEvent<ToWorker>) => {
    const m = e.data;
    switch (m.kind) {
    case 'init': {
        const tier = m.quality === 'auto' || m.quality === 'css' ? 'high' : m.quality;
        const renderer = WebGLOrbRenderer.create(m.canvas, tier, m.noise !== 'procedural');
        if (!renderer) {
            scope.postMessage({ kind: 'webgl-unavailable' });
            return;
        }
        renderer.resize(m.cssW, m.cssH, m.dpr);
        engine = new OrbEngine(renderer, {
            requestFrame: (cb) => scope.requestAnimationFrame(cb),
            cancelFrame: (id) => scope.cancelAnimationFrame(id),
            setTimer: (cb, ms) => scope.setTimeout(cb, ms),
            clearTimer: (id) => scope.clearTimeout(id),
            now: () => performance.now(),
            epochNow,
            onStats: (s: EngineStats) => scope.postMessage({ kind: 'stats', stats: s }),
            onFirstFrame: (t) => scope.postMessage({ kind: 'first-frame', epochMs: t }),
            onStateChange: (from, to) => scope.postMessage({ kind: 'state-changed', from, to }),
            onTierChange: (tier, reason) => scope.postMessage({ kind: 'tier-changed', tier, reason }),
        }, { quality: m.quality, idleFpsCap: m.idleFpsCap, motion: m.motion, stress: m.stress });
        if (!m.visible) engine.setVisible(false);
        engine.start();
        scope.postMessage({ kind: 'ready', renderer: renderer.kind });
        break;
    }
    case 'resize':
        engine?.resize(m.cssW, m.cssH, m.dpr);
        break;
    case 'visible':
        engine?.setVisible(m.visible);
        break;
    case 'motion':
        engine?.setMotion(m.motion);
        break;
    case 'orb': {
        // Defence in depth: the page validated it already; validate again here.
        const msg = parseOrbMessage(m.msg);
        if (msg) engine?.handle(msg);
        break;
    }
    case 'stop':
        engine?.dispose();
        engine = null;
        break;
    }
};
