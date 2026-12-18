// SPDX-License-Identifier: MIT
//
// view.ts — OrbView: the main-thread facade the rest of the UI uses.
//
// It picks the best available rendering mode and hides the difference:
//   worker : OffscreenCanvas + WebGL in a dedicated Worker (preferred)
//   main   : WebGL on the main thread (no OffscreenCanvas support)
//   css    : CSS gradients (no WebGL at all)
// and it owns the page-level concerns the engine cannot see:
//   * page visibility (hidden/minimised window => engine paused),
//   * the OS "reduce motion" preference when motion mode is 'system',
//   * coalescing of level bursts before they cross into the Worker.
// Callers only ever call send(OrbMessage) and listen to stats.

import type { MotionLevel } from './controller.ts';
import { OrbEngine, type EngineStats } from './engine.ts';
import type { MotionMode, OrbMessage, OrbState, QualityRequest } from './protocol.ts';
import { WebGLOrbRenderer } from './renderer-webgl.ts';
import { CssOrbRenderer } from './renderer-css.ts';
import type { ShaderTier } from './shaders.ts';
import type { FromWorker, StressOption, ToWorker } from './worker-protocol.ts';

export type OrbMode = 'worker' | 'main' | 'css';

export interface OrbViewOptions {
    host: HTMLElement;
    mode: OrbMode;
    quality: QualityRequest;
    idleFpsCap: number;
    noise: 'texture' | 'procedural';
    motion: MotionMode;
    stress: StressOption | null;
    workerUrl: string;
    onStats: (s: EngineStats & { mode: OrbMode }) => void;
    onFirstFrame: (epochMs: number, mode: OrbMode) => void;
    onStateChange?: (from: OrbState, to: OrbState) => void;
    onTierChange?: (tier: ShaderTier, reason: 'down' | 'up' | 'request') => void;
}

/** Minimum spacing of level updates sent into the Worker (ms). */
const LEVEL_COALESCE_MS = 8;

const epochNow = (): number => performance.timeOrigin + performance.now();

export class OrbView {
    private opts: OrbViewOptions;
    private mode_: OrbMode;
    private worker: Worker | null = null;
    private engine: OrbEngine | null = null;
    private canvas: HTMLCanvasElement | null = null;
    private resizeObs: ResizeObserver | null = null;
    private lastState: OrbState = 'idle';
    private motionMode: MotionMode;
    private readonly reduceQuery = window.matchMedia('(prefers-reduced-motion: reduce)');
    // Level coalescing (worker mode).
    private readonly pendingLevel = { input: -1, output: -1 };
    private lastLevelPost = -Infinity;
    private levelTimer = 0;

    constructor(opts: OrbViewOptions) {
        this.opts = opts;
        this.motionMode = opts.motion;
        this.mode_ = this.resolveMode(opts.mode);
        this.mount();
        document.addEventListener('visibilitychange', this.onVisibility);
        this.reduceQuery.addEventListener('change', this.onReduceMotionChange);
    }

    get mode(): OrbMode { return this.mode_; }

    /** Motion currently applied ('system' resolved through the OS preference). */
    get effectiveMotion(): MotionLevel { return this.resolveMotion(); }

    send(msg: OrbMessage): void {
        switch (msg.type) {
        case 'state':
            this.lastState = msg.state;
            break;
        case 'motion':
            this.motionMode = msg.mode;
            this.pushMotion();
            return;
        case 'quality':
            if (msg.quality === 'css' && this.mode_ !== 'css') { this.remount('css'); return; }
            if (msg.quality !== 'css' && this.mode_ === 'css') {
                this.opts = { ...this.opts, quality: msg.quality };
                this.remount(this.resolveMode('worker'));
                return;
            }
            break;
        case 'level':
            if (this.worker) { this.queueLevel(msg.channel, msg.value); return; }
            break;
        }
        if (this.worker) this.post({ kind: 'orb', msg });
        else this.engine?.handle(msg);
    }

    remount(mode: OrbMode): void {
        this.unmount();
        this.mode_ = this.resolveMode(mode);
        this.mount();
        this.send({ type: 'state', state: this.lastState });
    }

    dispose(): void {
        document.removeEventListener('visibilitychange', this.onVisibility);
        this.reduceQuery.removeEventListener('change', this.onReduceMotionChange);
        this.unmount();
    }

    // ------------------------------------------------------------------ input

    private readonly onVisibility = (): void => {
        const visible = document.visibilityState === 'visible';
        if (this.worker) this.post({ kind: 'visible', visible });
        else this.engine?.setVisible(visible);
    };

    private readonly onReduceMotionChange = (): void => {
        if (this.motionMode === 'system') this.pushMotion();
    };

    private resolveMotion(): MotionLevel {
        if (this.motionMode === 'system') return this.reduceQuery.matches ? 'reduced' : 'full';
        return this.motionMode;
    }

    private pushMotion(): void {
        const m = this.resolveMotion();
        if (this.worker) this.post({ kind: 'motion', motion: m });
        else this.engine?.setMotion(m);
    }

    /**
     * Bursts of level messages (a backend flushing a queue, a misbehaving
     * sender) must not turn into a burst of cross-thread messages. Only the
     * latest value per channel matters, so at most one post per 8 ms is sent.
     */
    private queueLevel(channel: 'input' | 'output', value: number): void {
        this.pendingLevel[channel] = value;
        const now = performance.now();
        if (now - this.lastLevelPost >= LEVEL_COALESCE_MS) {
            this.flushLevels();
        } else if (!this.levelTimer) {
            this.levelTimer = window.setTimeout(this.flushLevels, LEVEL_COALESCE_MS - (now - this.lastLevelPost));
        }
    }

    private readonly flushLevels = (): void => {
        this.levelTimer = 0;
        this.lastLevelPost = performance.now();
        for (const ch of ['input', 'output'] as const) {
            const v = this.pendingLevel[ch];
            if (v >= 0) {
                this.pendingLevel[ch] = -1;
                this.post({ kind: 'orb', msg: { type: 'level', channel: ch, value: v } });
            }
        }
    };

    // ------------------------------------------------------------- mounting

    private resolveMode(requested: OrbMode): OrbMode {
        if (requested === 'worker') {
            const ok = typeof Worker !== 'undefined'
                && typeof HTMLCanvasElement.prototype.transferControlToOffscreen === 'function';
            return ok ? 'worker' : 'main';
        }
        return requested;
    }

    private mount(): void {
        const { host } = this.opts;
        if (this.mode_ === 'css') {
            this.startMainEngine(new CssOrbRenderer(host));
            return;
        }
        const canvas = document.createElement('canvas');
        canvas.className = 'orb-canvas';
        host.appendChild(canvas);
        this.canvas = canvas;
        const size = () => {
            const r = host.getBoundingClientRect();
            return { cssW: r.width, cssH: r.height, dpr: window.devicePixelRatio || 1 };
        };

        if (this.mode_ === 'worker') {
            const off = canvas.transferControlToOffscreen();
            const worker = new Worker(this.opts.workerUrl);
            this.worker = worker;
            worker.onmessage = (e: MessageEvent<FromWorker>) => this.onWorkerMessage(e.data);
            worker.onerror = (e) => {
                console.error('orb worker failed; falling back to main thread', e.message);
                this.remount('main');
            };
            this.post({
                kind: 'init', canvas: off, ...size(), quality: this.opts.quality,
                idleFpsCap: this.opts.idleFpsCap, noise: this.opts.noise,
                motion: this.resolveMotion(), visible: document.visibilityState === 'visible',
                stress: this.opts.stress,
            }, [off]);
            this.resizeObs = new ResizeObserver(() => this.post({ kind: 'resize', ...size() }));
            this.resizeObs.observe(host);
            return;
        }

        const tier = this.opts.quality === 'auto' || this.opts.quality === 'css' ? 'high' : this.opts.quality;
        const renderer = WebGLOrbRenderer.create(canvas, tier, this.opts.noise !== 'procedural');
        if (!renderer) {
            canvas.remove();
            this.canvas = null;
            this.mode_ = 'css';
            this.startMainEngine(new CssOrbRenderer(host));
            return;
        }
        const s = size();
        renderer.resize(s.cssW, s.cssH, s.dpr);
        this.startMainEngine(renderer);
        this.resizeObs = new ResizeObserver(() => {
            const z = size();
            this.engine?.resize(z.cssW, z.cssH, z.dpr);
        });
        this.resizeObs.observe(host);
    }

    private startMainEngine(renderer: WebGLOrbRenderer | CssOrbRenderer): void {
        const mode = this.mode_;
        this.engine = new OrbEngine(renderer, {
            requestFrame: (cb) => requestAnimationFrame(cb),
            cancelFrame: (id) => cancelAnimationFrame(id),
            setTimer: (cb, ms) => window.setTimeout(cb, ms),
            clearTimer: (id) => window.clearTimeout(id),
            now: () => performance.now(),
            epochNow,
            onStats: (s) => this.opts.onStats({ ...s, mode }),
            onFirstFrame: (t) => this.opts.onFirstFrame(t, mode),
            onStateChange: (a, b) => this.opts.onStateChange?.(a, b),
            onTierChange: (t, r) => this.opts.onTierChange?.(t, r),
        }, {
            quality: this.opts.quality === 'css' ? 'auto' : this.opts.quality,
            idleFpsCap: this.opts.idleFpsCap,
            motion: this.resolveMotion(),
            stress: this.opts.stress,
        });
        if (document.visibilityState !== 'visible') this.engine.setVisible(false);
        this.engine.start();
    }

    private onWorkerMessage(m: FromWorker): void {
        switch (m.kind) {
        case 'stats': this.opts.onStats({ ...m.stats, mode: 'worker' }); break;
        case 'first-frame': this.opts.onFirstFrame(m.epochMs, 'worker'); break;
        case 'state-changed': this.opts.onStateChange?.(m.from, m.to); break;
        case 'tier-changed': this.opts.onTierChange?.(m.tier, m.reason); break;
        case 'webgl-unavailable': this.remount('css'); break;
        case 'ready': break;
        }
    }

    private post(msg: ToWorker, transfer: Transferable[] = []): void {
        this.worker?.postMessage(msg, transfer);
    }

    private unmount(): void {
        this.resizeObs?.disconnect();
        this.resizeObs = null;
        if (this.levelTimer) { clearTimeout(this.levelTimer); this.levelTimer = 0; }
        if (this.worker) {
            this.post({ kind: 'stop' });
            this.worker.terminate();
            this.worker = null;
        }
        this.engine?.dispose();
        this.engine = null;
        this.canvas?.remove();
        this.canvas = null;
    }
}
