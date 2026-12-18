// SPDX-License-Identifier: MIT
//
// frame-stats.ts — allocation-free frame-time statistics.
//
// Frame deltas go into a preallocated ring buffer. summarize() copies them
// into a preallocated scratch array and sorts in place, so measuring the
// orb does not itself create garbage that would disturb the measurement.

export interface FrameSummary {
    frames: number;          // frames in the window
    fps: number;             // frames / window duration
    p50: number;             // ms
    p95: number;             // ms
    p99: number;             // ms
    max: number;             // ms
    longFrames: number;      // frames longer than 1.5x the expected interval
    longFramePct: number;    // percentage of long frames
    rendered: number;        // frames that actually drew (idle cap may skip)
}

export class FrameStats {
    private readonly buf: Float64Array;
    private readonly scratch: Float64Array;
    private count = 0;
    private head = 0;
    private windowMs = 0;
    private rendered = 0;
    private expectedMs: number;

    constructor(capacity = 600, expectedMs = 1000 / 60) {
        this.buf = new Float64Array(capacity);
        this.scratch = new Float64Array(capacity);
        this.expectedMs = expectedMs;
    }

    /** Display refresh interval used to classify long frames. */
    setExpected(ms: number): void {
        if (ms > 0 && Number.isFinite(ms)) this.expectedMs = ms;
    }

    push(deltaMs: number, didRender: boolean): void {
        if (!(deltaMs > 0)) return;
        this.buf[this.head] = deltaMs;
        this.head = (this.head + 1) % this.buf.length;
        if (this.count < this.buf.length) this.count++;
        this.windowMs += deltaMs;
        if (didRender) this.rendered++;
    }

    /** Summarise the frames since the last reset and start a new window. */
    summarizeAndReset(out: FrameSummary): FrameSummary {
        const n = this.count;
        if (n === 0) {
            out.frames = 0; out.fps = 0; out.p50 = 0; out.p95 = 0; out.p99 = 0; out.max = 0;
            out.longFrames = 0; out.longFramePct = 0; out.rendered = 0;
            return out;
        }
        const s = this.scratch.subarray(0, n);
        // Copy the n most recent deltas (ring may have wrapped).
        const cap = this.buf.length;
        const start = (this.head - n + cap) % cap;
        for (let i = 0; i < n; i++) s[i] = this.buf[(start + i) % cap];
        s.sort();
        let long = 0;
        const limit = this.expectedMs * 1.5;
        for (let i = 0; i < n; i++) if (s[i] > limit) long++;
        out.frames = n;
        out.fps = this.windowMs > 0 ? (n * 1000) / this.windowMs : 0;
        out.p50 = s[Math.floor(0.5 * (n - 1))];
        out.p95 = s[Math.floor(0.95 * (n - 1))];
        out.p99 = s[Math.floor(0.99 * (n - 1))];
        out.max = s[n - 1];
        out.longFrames = long;
        out.longFramePct = (100 * long) / n;
        out.rendered = this.rendered;
        this.count = 0;
        this.head = 0;
        this.windowMs = 0;
        this.rendered = 0;
        return out;
    }
}

export function emptySummary(): FrameSummary {
    return { frames: 0, fps: 0, p50: 0, p95: 0, p99: 0, max: 0, longFrames: 0, longFramePct: 0, rendered: 0 };
}
