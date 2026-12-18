// Deterministic fake environment for OrbEngine tests: a monotonic clock, a
// 60 Hz vsync that fires requestAnimationFrame callbacks, timers, and a fake
// renderer whose per-frame cost can depend on the shader tier (to simulate a
// GPU that cannot keep up).

import type { EngineHooks, EngineStats, OrbRenderer } from '../src/orb/engine.ts';
import type { ShaderTier } from '../src/orb/shaders.ts';

export class FakeClock {
    now = 0;
    readonly vsyncMs: number;
    private nextId = 1;
    private readonly rafs = new Map<number, { cb: (t: number) => void; requestedAt: number }>();
    private readonly timers = new Map<number, { at: number; cb: () => void }>();
    maxPending = 0;
    rafCallbacks = 0;
    /**
     * Chromium behaviour: a rAF requested in the middle of a vsync interval is
     * often run with the timestamp of the frame that already began (the
     * previous vsync), not the next one. Enabled, every callback gets the
     * timestamp of the vsync at or before its request time.
     */
    staleTimestamps = false;

    constructor(hz = 60) {
        this.vsyncMs = 1000 / hz;
    }

    get pending(): number {
        return this.rafs.size + this.timers.size;
    }

    requestFrame = (cb: (t: number) => void): number => {
        const id = this.nextId++;
        this.rafs.set(id, { cb, requestedAt: this.now });
        this.track();
        return id;
    };
    cancelFrame = (id: number): void => { this.rafs.delete(id); };
    setTimer = (cb: () => void, ms: number): number => {
        const id = this.nextId++;
        this.timers.set(id, { at: this.now + Math.max(0, ms), cb });
        this.track();
        return id;
    };
    clearTimer = (id: number): void => { this.timers.delete(id); };

    /** Simulate work (e.g. GPU-bound rendering) taking `ms`. */
    busy(ms: number): void { this.now += ms; }

    /** Advance to the next vsync, firing due timers first, then the rAF callbacks. */
    step(): void {
        const next = (Math.floor(this.now / this.vsyncMs + 1e-9) + 1) * this.vsyncMs;
        for (;;) {
            let dueId = -1;
            let dueAt = Infinity;
            for (const [id, t] of this.timers) if (t.at <= next && t.at < dueAt) { dueAt = t.at; dueId = id; }
            if (dueId < 0) break;
            const t = this.timers.get(dueId)!;
            this.timers.delete(dueId);
            this.now = Math.max(this.now, t.at);
            t.cb();
        }
        this.now = Math.max(this.now, next);
        const cbs = [...this.rafs.values()];
        this.rafs.clear();
        for (const { cb, requestedAt } of cbs) {
            this.rafCallbacks++;
            const stale = Math.floor(requestedAt / this.vsyncMs + 1e-9) * this.vsyncMs;
            // A request made exactly on a vsync boundary (e.g. from inside the
            // previous callback) gets the next frame, as in real browsers.
            const ts = this.staleTimestamps && requestedAt - stale > 1e-6 ? stale : this.now;
            cb(ts);
        }
    }

    run(ms: number, each?: () => void): void {
        const end = this.now + ms;
        while (this.now < end) { this.step(); each?.(); }
    }

    private track(): void {
        if (this.pending > this.maxPending) this.maxPending = this.pending;
    }
}

export class FakeRenderer implements OrbRenderer {
    readonly kind = 'webgl2' as const;
    tier: ShaderTier = 'high';
    readonly noise = 'texture' as const;
    renders = 0;
    /** ms of simulated GPU time per render pass, per tier. */
    cost: Record<ShaderTier, number> = { high: 0, medium: 0, low: 0 };
    readonly tierLog: ShaderTier[] = [];
    private readonly clock: FakeClock;

    constructor(clock: FakeClock) { this.clock = clock; }
    setTier(t: ShaderTier): boolean { this.tier = t; this.tierLog.push(t); return true; }
    resize(): void {}
    render(): void { this.renders++; this.clock.busy(this.cost[this.tier]); }
    dispose(): void {}
}

export function hooks(clock: FakeClock, stats: EngineStats[] = []): EngineHooks {
    return {
        requestFrame: clock.requestFrame,
        cancelFrame: clock.cancelFrame,
        setTimer: clock.setTimer,
        clearTimer: clock.clearTimer,
        now: () => clock.now,
        epochNow: () => clock.now,
        onStats: (s) => { stats.push(s); },
    };
}
