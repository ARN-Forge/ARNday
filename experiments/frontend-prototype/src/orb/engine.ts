// SPDX-License-Identifier: MIT
//
// engine.ts — OrbEngine: frame scheduler + controller + renderer + quality governor.
//
// Environment-agnostic: clock, frame and timer scheduling come from the caller,
// so the same class runs on the main thread, in a Worker, and in Node tests
// with a fake clock (tests/engine.test.ts).
//
// Frame scheduling — the main lever for CPU. Measured on the target machine,
// Chromium's per-frame pipeline costs about the same CPU whatever the orb
// draws, so the engine does not ask for frames it does not need:
//
//   continuous : requestAnimationFrame every vsync. Active voice states with
//                full motion, and transitions (until the parameters settle).
//   capped     : a timer, then one requestAnimationFrame at the right vsync.
//                Used for idle (default 20 fps) and reduced motion (30 fps).
//                Between frames NO rAF is pending, so the compositor is not
//                woken every vsync just to be told "nothing to draw".
//   sleep      : nothing scheduled. Motion "off" once the image has settled.
//                Any message (state, level, motion, resize) wakes it.
//   paused     : the window is hidden/minimised. Nothing scheduled; messages
//                still update the controller, so on resume it shows the
//                current state immediately.
//
// Invariant: at most ONE callback (timer or rAF) is pending at any time, so
// hide/show cycles, bursts of messages or wake-ups can never pile up work.
// After sleep/pause the first frame advances the animation by one refresh
// interval, not by the time spent asleep, so nothing jumps.

import { OrbAnimationController, type MotionLevel } from './controller.ts';
import type { OrbMessage, OrbState, QualityRequest } from './protocol.ts';
import { QualityGovernor } from './quality-governor.ts';
import type { ShaderTier } from './shaders.ts';
import { FrameStats, emptySummary, type FrameSummary } from '../metrics/frame-stats.ts';

export interface OrbRenderer {
    readonly kind: 'webgl2' | 'webgl1' | 'css';
    readonly tier: ShaderTier | 'css';
    readonly noise?: 'texture' | 'procedural';
    setTier(tier: ShaderTier): boolean;
    resize(cssW: number, cssH: number, dpr: number): void;
    render(p: OrbAnimationController['params']): void;
    dispose(): void;
}

export type ScheduleMode = 'continuous' | 'capped' | 'sleep' | 'paused';

export interface EngineStats extends FrameSummary {
    renderer: OrbRenderer['kind'];
    tier: OrbRenderer['tier'];
    state: OrbState;
    quality: QualityRequest;
    motion: MotionLevel;
    schedule: ScheduleMode;
    targetFps: number;
    tierChanges: number;
    noise: 'texture' | 'procedural' | 'none';
    /** Display refresh interval the engine currently assumes (ms). */
    refreshMs: number;
    /** Epoch ms of the sample. */
    at: number;
}

export interface EngineHooks {
    requestFrame: (cb: (t: number) => void) => number;
    cancelFrame: (id: number) => void;
    setTimer: (cb: () => void, ms: number) => number;
    clearTimer: (id: number) => void;
    /** Monotonic ms on the same clock as rAF timestamps (performance.now()). */
    now: () => number;
    /** Epoch milliseconds (performance.timeOrigin + performance.now()). */
    epochNow: () => number;
    onStats: (s: EngineStats) => void;
    onFirstFrame?: (epochMs: number) => void;
    onStateChange?: (from: OrbState, to: OrbState) => void;
    onTierChange?: (tier: ShaderTier, reason: 'down' | 'up' | 'request') => void;
}

export interface EngineOptions {
    quality?: QualityRequest;
    idleFpsCap?: number;
    motion?: MotionLevel;
    /** Test-only GPU stress: extra full-screen passes per frame between at..at+for seconds. */
    stress?: { atSeconds: number; forSeconds: number; passes: number } | null;
}

const STATS_INTERVAL_MS = 1000;
const GOVERNOR_WINDOW_MS = 2000;
const REDUCED_ACTIVE_FPS = 30;
const REDUCED_IDLE_FPS = 15;

export class OrbEngine {
    readonly controller = new OrbAnimationController();
    private renderer: OrbRenderer;
    private readonly hooks: EngineHooks;
    private readonly governor = new QualityGovernor('high');
    private readonly frameStats = new FrameStats(600);
    private readonly govStats = new FrameStats(600);
    private readonly summary: FrameSummary = emptySummary();
    private readonly govSummary: FrameSummary = emptySummary();
    private quality: QualityRequest;
    private idleFpsCap: number;
    private readonly stress: EngineOptions['stress'];

    private started = false;
    private visible = true;
    private pendingFrame = 0;
    private pendingTimer = 0;
    private lastFrameT = -1;        // rAF timestamp of the last drawn frame
    private resumeNext = false;     // next frame follows sleep/pause: tiny dt, not counted
    private mode: ScheduleMode = 'continuous';
    private statsWindowStart = -1;
    private govWindowStart = -1;
    private govMode = false;        // current governor window contains only continuous frames
    private firstFrameSent = false;
    private tierChanges = 0;
    private refreshMs = 1000 / 60;
    private startT = -1;

    constructor(renderer: OrbRenderer, hooks: EngineHooks, opts: EngineOptions = {}) {
        this.renderer = renderer;
        this.hooks = hooks;
        this.quality = opts.quality ?? 'auto';
        this.idleFpsCap = opts.idleFpsCap ?? 20;
        this.stress = opts.stress ?? null;
        this.controller.setMotion(opts.motion ?? 'full');
        this.controller.onStateChange = (from, to) => hooks.onStateChange?.(from, to);
        this.applyQuality(this.quality);
    }

    get rendererKind(): OrbRenderer['kind'] { return this.renderer.kind; }
    get scheduleMode(): ScheduleMode { return this.mode; }
    /** Number of callbacks currently pending (0 or 1). Used by tests. */
    get pendingCallbacks(): number { return (this.pendingFrame ? 1 : 0) + (this.pendingTimer ? 1 : 0); }

    handle(msg: OrbMessage): void {
        switch (msg.type) {
        case 'state': this.controller.setState(msg.state); break;
        case 'level': this.controller.setLevel(msg.channel, msg.value); break;
        case 'quality': this.applyQuality(msg.quality); break;
        case 'idleFpsCap': this.idleFpsCap = msg.fps; break;
        case 'motion':
            // 'system' is resolved by the page; an unresolved one means "full".
            this.controller.setMotion(msg.mode === 'system' ? 'full' : msg.mode);
            break;
        case 'display': this.setRefreshHz(msg.refreshHz); break;
        case 'ping': return; // answered by the transport layer
        }
        this.wake();
    }

    setMotion(m: MotionLevel): void {
        this.controller.setMotion(m);
        this.wake();
    }

    setRefreshHz(hz: number): void {
        if (hz >= 20 && hz <= 500) {
            this.refreshMs = 1000 / hz;
            this.frameStats.setExpected(this.refreshMs);
            this.govStats.setExpected(this.refreshMs);
        }
    }

    resize(cssW: number, cssH: number, dpr: number): void {
        this.renderer.resize(cssW, cssH, dpr);
        this.wake();
    }

    start(): void {
        if (this.started) return;
        this.started = true;
        this.schedule();
    }

    /** Hidden/minimised window: stop rendering completely. */
    setVisible(visible: boolean): void {
        if (visible === this.visible) return;
        this.visible = visible;
        if (!visible) {
            this.cancelPending();
            this.mode = 'paused';
            this.emitStatsNow();
            return;
        }
        this.resumeNext = true;
        this.governor.resetStreaks();
        this.govWindowStart = -1;
        this.statsWindowStart = -1;
        this.schedule();
    }

    dispose(): void {
        this.started = false;
        this.cancelPending();
        this.renderer.dispose();
    }

    // ------------------------------------------------------------ scheduling

    /** Frames per second the orb needs right now (Infinity = every vsync, 0 = none). */
    private targetFps(): number {
        if (!this.visible) return 0;
        const c = this.controller;
        const settled = c.isSettled();
        const motion = c.motion;
        if (motion === 'off') return settled ? 0 : Infinity;
        if (c.state === 'idle' && settled) {
            return motion === 'reduced' ? Math.min(this.idleFpsCap, REDUCED_IDLE_FPS) : this.idleFpsCap;
        }
        if (motion === 'reduced') return REDUCED_ACTIVE_FPS;
        return Infinity;
    }

    private schedule(): void {
        if (!this.started || this.pendingFrame || this.pendingTimer) return;
        const fps = this.targetFps();
        if (fps <= 0) {
            if (this.mode !== 'sleep' && this.mode !== 'paused') {
                this.mode = this.visible ? 'sleep' : 'paused';
                this.emitStatsNow();
            }
            return;
        }
        const hz = 1000 / this.refreshMs;
        if (fps >= hz * 0.9) {
            this.mode = 'continuous';
            this.frameStats.setExpected(this.refreshMs);
            this.pendingFrame = this.hooks.requestFrame(this.tick);
            return;
        }
        this.mode = 'capped';
        const interval = 1000 / fps;
        // "Long" in capped mode means late against the capped interval, not vsync.
        this.frameStats.setExpected(interval);
        const sinceLast = this.lastFrameT < 0 ? interval : this.hooks.now() - this.lastFrameT;
        // Wake about 1.5 refresh intervals early and let tick() pace by the rAF
        // timestamps (see tooEarly): Chromium often answers a rAF requested in
        // mid-interval with the vsync that already began, so timer arithmetic
        // alone alternated 33/50 ms frames (25 instead of 20 fps on hardware).
        const wait = interval - sinceLast - this.refreshMs * 1.5;
        if (wait <= 1) {
            this.pendingFrame = this.hooks.requestFrame(this.tick);
        } else {
            this.pendingTimer = this.hooks.setTimer(this.onTimer, wait);
        }
    }

    private readonly onTimer = (): void => {
        this.pendingTimer = 0;
        if (!this.started || !this.visible) return;
        this.pendingFrame = this.hooks.requestFrame(this.tick);
    };

    /** A message arrived: make sure the orb reacts now, not at the next capped frame. */
    private wake(): void {
        if (!this.started || !this.visible) return;
        if (this.mode === 'sleep') this.resumeNext = true;
        if (this.pendingTimer && this.targetFps() === Infinity) {
            // e.g. idle (capped) -> listening: do not wait up to 50 ms.
            this.hooks.clearTimer(this.pendingTimer);
            this.pendingTimer = 0;
        }
        this.schedule();
    }

    private cancelPending(): void {
        if (this.pendingFrame) this.hooks.cancelFrame(this.pendingFrame);
        if (this.pendingTimer) this.hooks.clearTimer(this.pendingTimer);
        this.pendingFrame = 0;
        this.pendingTimer = 0;
    }

    // --------------------------------------------------------------- frames

    /** Capped mode: is this vsync earlier than the next frame is due? */
    private tooEarly(t: number): boolean {
        if (this.resumeNext || this.lastFrameT < 0) return false;
        const fps = this.targetFps();
        if (fps <= 0 || fps >= (1000 / this.refreshMs) * 0.9) return false;
        return t - this.lastFrameT < 1000 / fps - this.refreshMs * 0.5;
    }

    private readonly tick = (t: number): void => {
        this.pendingFrame = 0;
        if (!this.started || !this.visible) return;
        if (this.startT < 0) this.startT = t;
        if (this.tooEarly(t)) {
            // Not due yet: wait one more vsync without drawing (no frame is produced).
            this.pendingFrame = this.hooks.requestFrame(this.tick);
            return;
        }

        let delta = this.lastFrameT < 0 ? 0 : t - this.lastFrameT;
        const resumed = this.resumeNext || this.lastFrameT < 0;
        this.resumeNext = false;
        this.lastFrameT = t;
        const dt = resumed ? this.refreshMs / 1000 : delta / 1000;
        const continuous = this.mode === 'continuous';
        this.renderOnce(dt, t);

        if (resumed) {
            delta = 0;                       // not a real frame interval
            this.statsWindowStart = t;
            this.govWindowStart = -1;
        } else {
            this.frameStats.push(delta, true);
        }
        if (this.statsWindowStart < 0) this.statsWindowStart = t;
        if (t - this.statsWindowStart >= STATS_INTERVAL_MS) {
            this.statsWindowStart = t;
            this.emitStats();
        }
        this.feedGovernor(t, delta, continuous);
        this.schedule();
    };

    private renderOnce(dtSeconds: number, t: number): void {
        this.controller.update(dtSeconds);
        let passes = 1;
        const s = this.stress;
        if (s && this.startT >= 0) {
            const el = (t - this.startT) / 1000;
            if (el >= s.atSeconds && el < s.atSeconds + s.forSeconds) passes = 1 + s.passes;
        }
        for (let i = 0; i < passes; i++) this.renderer.render(this.controller.params);
        if (!this.firstFrameSent) {
            this.firstFrameSent = true;
            this.hooks.onFirstFrame?.(this.hooks.epochNow());
        }
    }

    // ------------------------------------------------------ quality governor

    private applyQuality(q: QualityRequest): void {
        this.quality = q;
        if (q === 'css' || this.renderer.kind === 'css') return; // the page swaps renderers
        const tier: ShaderTier = q === 'auto' ? 'high' : q;
        this.governor.setCeiling(tier);
        this.setTier(tier, 'request');
        this.govStats.summarizeAndReset(this.govSummary);
        this.govWindowStart = -1;
    }

    private setTier(tier: ShaderTier, reason: 'down' | 'up' | 'request'): void {
        if (this.renderer.kind === 'css' || this.renderer.tier === tier) return;
        if (this.renderer.setTier(tier)) {
            this.tierChanges++;
            this.hooks.onTierChange?.(tier, reason);
        }
    }

    private feedGovernor(t: number, delta: number, continuous: boolean): void {
        if (this.quality !== 'auto' || this.renderer.kind === 'css') return;
        // Only uninterrupted continuous rendering says something about GPU headroom.
        if (!continuous || delta <= 0) {
            if (this.govMode) this.govStats.summarizeAndReset(this.govSummary);
            this.govMode = false;
            this.govWindowStart = -1;
            return;
        }
        if (!this.govMode || this.govWindowStart < 0) {
            this.govMode = true;
            this.govWindowStart = t;
            this.govStats.summarizeAndReset(this.govSummary);
        }
        this.govStats.push(delta, true);
        if (t - this.govWindowStart < GOVERNOR_WINDOW_MS) return;
        this.govWindowStart = t;
        this.govStats.summarizeAndReset(this.govSummary);
        const d = this.governor.evaluate(this.govSummary, this.refreshMs, t / 1000);
        if (d) this.setTier(d.tier, d.reason);
    }

    // ------------------------------------------------------------- stats

    private emitStats(): void {
        this.frameStats.summarizeAndReset(this.summary);
        this.publish();
    }

    /** Stats outside the frame loop (sleep / pause transitions). */
    private emitStatsNow(): void {
        this.frameStats.summarizeAndReset(this.summary);
        this.publish();
    }

    private publish(): void {
        const fps = this.targetFps();
        this.hooks.onStats({
            ...this.summary,
            renderer: this.renderer.kind,
            tier: this.renderer.tier,
            state: this.controller.state,
            quality: this.quality,
            motion: this.controller.motion,
            schedule: this.mode,
            targetFps: fps === Infinity ? Math.round(1000 / this.refreshMs) : fps,
            tierChanges: this.tierChanges,
            noise: this.renderer.noise ?? 'none',
            refreshMs: this.refreshMs,
            at: this.hooks.epochNow(),
        });
    }
}
