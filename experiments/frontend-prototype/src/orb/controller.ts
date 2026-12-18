// SPDX-License-Identifier: MIT
//
// controller.ts — OrbAnimationController: the pure, renderer-independent
// "brain" of the orb.
//
// It turns discrete voice states (idle, listening, thinking, speaking,
// interrupted) plus continuous audio levels into a small set of smoothed
// visual parameters. Renderers (WebGL, CSS) only read `params`; they never
// see states or audio. That separation is what lets the real ARNday
// VoiceController drive the orb later without touching rendering code.
//
// Guarantees (covered by tests/controller.test.ts):
//   * No DOM, no timers, no globals: time only advances through update(dt),
//     so it runs identically on the main thread, in a Worker, or in Node.
//   * No allocation per frame: `params` is one object mutated in place.
//   * Continuity: every parameter moves through an exponential approach, so a
//     state change or a level spike can never make a visual jump.
//   * Phases (noise time, pulse) are integrated, never recomputed from wall
//     time, so changing speed changes the rate, not the position.
//   * Robust input: NaN/out-of-range levels are clamped; huge dt (tab hidden,
//     debugger pause) is clamped; stale levels decay to silence.

import type { LevelChannel, OrbState } from './protocol.ts';

/** Resolved motion intensity ('system' is resolved by the page before it gets here). */
export type MotionLevel = 'full' | 'reduced' | 'off';

export interface OrbParams {
    /** Integrated noise time (seconds of "animation time"). */
    time: number;
    /** Overall liveliness 0..1: interior flow contrast and brightness. */
    energy: number;
    /** Silhouette deformation amplitude (fraction of radius). */
    deform: number;
    /** Animation speed multiplier applied to `time`. */
    speed: number;
    /** Palette shift in turns (-0.5..0.5). 0 = ARNday base palette. */
    hue: number;
    /** Radius multiplier. */
    scale: number;
    /** Outer glow strength 0..1+. */
    glow: number;
    /** Interior swirl amount 0..1. */
    swirl: number;
    /** Smoothed audio level actually shown (0..1). */
    level: number;
    /** Expanding halo ring strength (speaking/listening). */
    ring: number;
    /** Current pulse value -1..1 multiplied by the pulse amount. */
    pulse: number;
}

interface Targets {
    energy: number;
    deform: number;
    speed: number;
    hue: number;
    scale: number;
    glow: number;
    swirl: number;
    ring: number;
    pulseAmount: number;
}

/** Response rates (1/s). Higher = snappier. Tuned for "organic, never jumpy". */
const RATE = {
    energy: 4.0,
    deform: 5.0,
    speed: 2.5,
    hue: 1.8,
    scale: 6.0,
    glow: 5.0,
    swirl: 2.5,
    ring: 5.0, // its range is the widest (0..1), so it fades a little slower
    pulseAmount: 3.0,
} as const;

const LEVEL_ATTACK = 25.0;   // envelope rise rate (1/s)
const LEVEL_RELEASE = 7.0;   // envelope fall rate (1/s)
// The envelope itself reacts within ~40 ms, but showing it raw makes the halo
// ring twitch (up to 0.34 of full scale per frame on a spike). The displayed
// level follows the envelope with a ~80 ms time constant instead.
const LEVEL_DISPLAY_RATE = 12.0;
const LEVEL_STALE_AFTER = 0.25; // seconds without a level message => treat as silence
const MAX_DT = 0.1;          // clamp for long frames / hidden tabs
const PULSE_HZ = 1.4;
export const INTERRUPT_HOLD_SECONDS = 0.45;

function clamp01(v: number): number {
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

function approach(current: number, target: number, rate: number, dt: number): number {
    return current + (target - current) * (1 - Math.exp(-rate * dt));
}

export class OrbAnimationController {
    readonly params: OrbParams = {
        time: 0, energy: 0.15, deform: 0.06, speed: 0.25, hue: 0, scale: 1,
        glow: 0.55, swirl: 0.2, level: 0, ring: 0, pulse: 0,
    };

    /** Optional observer; called synchronously on every state change. */
    onStateChange: ((from: OrbState, to: OrbState) => void) | null = null;

    private state_: OrbState = 'idle';
    private motion_: MotionLevel = 'full';
    // Targets are recomputed in update(); until then, a new state/motion means
    // "not settled" (otherwise a sleeping engine would never wake up for it).
    private targetsStale = true;
    private stateAge = 0;                 // seconds in the current state
    private rawLevel = { input: 0, output: 0 };
    private levelAge = { input: Infinity, output: Infinity };
    private envelope = 0;                 // smoothed level of the relevant channel
    private pulseAmount = 0;
    private pulsePhase = 0;
    private readonly targets: Targets = {
        energy: 0, deform: 0, speed: 0, hue: 0, scale: 1, glow: 0, swirl: 0, ring: 0, pulseAmount: 0,
    };

    get state(): OrbState {
        return this.state_;
    }

    /** Seconds spent in the current state (animation clock). */
    get timeInState(): number {
        return this.stateAge;
    }

    setState(next: OrbState): void {
        if (next === this.state_) return;
        const prev = this.state_;
        this.state_ = next;
        this.stateAge = 0;
        this.targetsStale = true;
        this.onStateChange?.(prev, next);
    }

    get motion(): MotionLevel {
        return this.motion_;
    }

    /**
     * Animation intensity. 'reduced' shrinks movement amplitudes and speeds;
     * 'off' removes continuous motion entirely (states differ only by colour and
     * brightness, cross-faded smoothly), so the orb settles to a still image.
     */
    setMotion(m: MotionLevel): void {
        if (m === this.motion_) return;
        this.motion_ = m;
        this.targetsStale = true;
    }

    setLevel(channel: LevelChannel, value: number): void {
        this.rawLevel[channel] = Number.isFinite(value) ? clamp01(value) : 0;
        this.levelAge[channel] = 0;
    }

    /** Advance the animation. `dtSeconds` may be any value; it is clamped. */
    update(dtSeconds: number): void {
        const dt = Number.isFinite(dtSeconds) && dtSeconds > 0 ? Math.min(dtSeconds, MAX_DT) : 0;
        if (dt === 0) return;

        this.stateAge += dt;
        this.levelAge.input += dt;
        this.levelAge.output += dt;

        // Interrupted is transient: hold briefly, then settle back to idle.
        if (this.state_ === 'interrupted' && this.stateAge >= INTERRUPT_HOLD_SECONDS) {
            this.setState('idle');
        }

        // Pick the channel that drives the orb in this state.
        const channel: LevelChannel | null =
            this.state_ === 'listening' ? 'input' : this.state_ === 'speaking' ? 'output' : null;
        let levelTarget = 0;
        if (channel !== null && this.motion_ !== 'off' && this.levelAge[channel] <= LEVEL_STALE_AFTER) {
            levelTarget = this.rawLevel[channel];
        }
        const envRate = levelTarget > this.envelope ? LEVEL_ATTACK : LEVEL_RELEASE;
        this.envelope = approach(this.envelope, levelTarget, envRate, dt);
        const lvl = this.envelope;

        this.computeTargets(lvl);
        this.targetsStale = false;

        const p = this.params;
        const t = this.targets;
        p.energy = approach(p.energy, t.energy, RATE.energy, dt);
        p.deform = approach(p.deform, t.deform, RATE.deform, dt);
        p.speed = approach(p.speed, t.speed, RATE.speed, dt);
        p.hue = approach(p.hue, t.hue, RATE.hue, dt);
        p.scale = approach(p.scale, t.scale, RATE.scale, dt);
        p.glow = approach(p.glow, t.glow, RATE.glow, dt);
        p.swirl = approach(p.swirl, t.swirl, RATE.swirl, dt);
        p.ring = approach(p.ring, t.ring, RATE.ring, dt);
        this.pulseAmount = approach(this.pulseAmount, t.pulseAmount, RATE.pulseAmount, dt);
        p.level = approach(p.level, lvl, LEVEL_DISPLAY_RATE, dt);

        // Integrated phases: speed changes alter the rate, never the position.
        p.time += dt * p.speed;
        if (p.time > 1e4) p.time -= 1e4; // keep float precision in long sessions
        this.pulsePhase += dt * PULSE_HZ * Math.PI * 2;
        if (this.pulsePhase > Math.PI * 2) this.pulsePhase -= Math.PI * 2;
        p.pulse = Math.sin(this.pulsePhase) * this.pulseAmount;
    }

    /** True when every parameter is within `eps` of its target (used to cap idle FPS). */
    isSettled(eps = 0.002): boolean {
        if (this.targetsStale) return false;
        const p = this.params;
        const t = this.targets;
        return Math.abs(p.energy - t.energy) < eps && Math.abs(p.deform - t.deform) < eps
            && Math.abs(p.speed - t.speed) < eps && Math.abs(p.hue - t.hue) < eps
            && Math.abs(p.scale - t.scale) < eps && Math.abs(p.glow - t.glow) < eps
            && Math.abs(p.swirl - t.swirl) < eps && Math.abs(p.ring - t.ring) < eps
            && this.pulseAmount < eps && this.envelope < eps && p.level < eps;
    }

    private computeTargets(lvl: number): void {
        const t = this.targets;
        switch (this.state_) {
        case 'idle':
            t.energy = 0.15; t.deform = 0.06; t.speed = 0.25; t.hue = 0;
            t.scale = 1.0; t.glow = 0.55; t.swirl = 0.2; t.ring = 0; t.pulseAmount = 0;
            break;
        case 'listening':
            t.energy = 0.35 + 0.45 * lvl; t.deform = 0.07 + 0.2 * lvl; t.speed = 0.45 + 0.6 * lvl;
            t.hue = -0.09; t.scale = 1.03 + 0.07 * lvl; t.glow = 0.7 + 0.35 * lvl;
            t.swirl = 0.35; t.ring = 0.25 + 0.6 * lvl; t.pulseAmount = 0;
            break;
        case 'thinking':
            t.energy = 0.6; t.deform = 0.15; t.speed = 1.1; t.hue = 0.13;
            t.scale = 0.98; t.glow = 0.75; t.swirl = 0.95; t.ring = 0; t.pulseAmount = 1;
            break;
        case 'speaking':
            t.energy = 0.45 + 0.5 * lvl; t.deform = 0.06 + 0.26 * lvl; t.speed = 0.55 + 0.5 * lvl;
            t.hue = 0.04; t.scale = 1.0 + 0.1 * lvl; t.glow = 0.65 + 0.4 * lvl;
            t.swirl = 0.5; t.ring = 0.15 + 0.85 * lvl; t.pulseAmount = 0;
            break;
        case 'interrupted':
            t.energy = 0.2; t.deform = 0.03; t.speed = 0.3; t.hue = 0;
            t.scale = 0.93; t.glow = 0.4; t.swirl = 0.15; t.ring = 0; t.pulseAmount = 0;
            break;
        }

        if (this.motion_ === 'reduced') {
            // Same character, much calmer: about 40-50 % of every movement.
            t.deform *= 0.45;
            t.speed *= 0.5;
            t.swirl *= 0.5;
            t.ring *= 0.4;
            t.pulseAmount *= 0.3;
            t.scale = 1 + (t.scale - 1) * 0.4;
        } else if (this.motion_ === 'off') {
            // No continuous motion: a fixed, gently irregular silhouette; the state is
            // still readable from colour, brightness and glow, which cross-fade.
            t.deform = 0.035;
            t.speed = 0;
            t.ring = 0;
            t.pulseAmount = 0;
            t.scale = 1 + (t.scale - 1) * 0.3;
        }
    }
}
