// SPDX-License-Identifier: MIT
//
// quality-governor.ts — QualityGovernor: decides the orb's shader tier from
// frame statistics. Pure (no timers, no DOM), so it is unit-tested with
// synthetic frame-time sequences.
//
// It is fed one summary per evaluation window (~2 s) of *continuously rendered*
// frames (idle-capped or paused periods are not fed: their frame times say
// nothing about GPU headroom).
//
// Rules
//   * Bad window  : median frame > 1.2x refresh (sustained slowness), or > 25 %
//                   long frames (heavy, regular stutter). The median is the main
//                   signal because a short stall cannot move it: a 1.5 s stall
//                   that straddles two windows makes each window ~20 % long
//                   frames, which must NOT count as overload.
//   * Good window : median <= 1.05x refresh and < 2 % long frames.
//   * Step down   : after 2 consecutive bad windows (~4 s). A single short stall
//                   (another app, a GC, an antivirus scan) changes nothing.
//   * Step up     : after `upAfterSeconds` (20 s) of uninterrupted good windows,
//                   and only once the cool-down for that tier has expired.
//   * Anti-oscillation: if the governor has to step down again within
//                   `probationSeconds` (30 s) of stepping up, the cool-down for
//                   re-trying that tier doubles (20 s, 40 s, 80 s ... max 10 min).
//                   A load that alternates good/bad therefore converges to the
//                   lower tier instead of flapping.
//   * Never above the ceiling requested by the user/settings.

import type { ShaderTier } from './shaders.ts';

export const TIERS: readonly ShaderTier[] = ['high', 'medium', 'low'];

export interface WindowSample {
    frames: number;
    p50: number;          // ms
    longFramePct: number; // % of frames > 1.5x refresh
}

export interface GovernorConfig {
    badP50Ratio: number;
    badLongPct: number;
    goodP50Ratio: number;
    goodLongPct: number;
    minFrames: number;
    downAfterBadWindows: number;
    upAfterSeconds: number;
    baseCooldownSeconds: number;
    maxCooldownSeconds: number;
    probationSeconds: number;
}

export const DEFAULT_GOVERNOR: GovernorConfig = {
    badP50Ratio: 1.2,
    badLongPct: 25,
    goodP50Ratio: 1.05,
    goodLongPct: 2,
    minFrames: 40,
    downAfterBadWindows: 2,
    upAfterSeconds: 20,
    baseCooldownSeconds: 20,
    maxCooldownSeconds: 600,
    probationSeconds: 30,
};

export type GovernorDecision = { tier: ShaderTier; reason: 'down' | 'up' } | null;

export class QualityGovernor {
    private readonly cfg: GovernorConfig;
    private tier_: ShaderTier;
    private ceiling: ShaderTier;
    private badStreak = 0;
    private goodSince = -1;               // seconds; -1 = no good streak
    private lastUpAt = -Infinity;
    private lastUpTo: ShaderTier | null = null;
    private readonly failures: Record<ShaderTier, number> = { high: 0, medium: 0, low: 0 };
    private readonly blockedUntil: Record<ShaderTier, number> = { high: 0, medium: 0, low: 0 };
    private switches_ = 0;

    constructor(ceiling: ShaderTier = 'high', cfg: GovernorConfig = DEFAULT_GOVERNOR) {
        this.cfg = cfg;
        this.ceiling = ceiling;
        this.tier_ = ceiling;
    }

    get tier(): ShaderTier { return this.tier_; }
    get switches(): number { return this.switches_; }

    /** User/settings ceiling. Applying it resets the governor's history. */
    setCeiling(ceiling: ShaderTier): void {
        this.ceiling = ceiling;
        this.tier_ = ceiling;
        this.badStreak = 0;
        this.goodSince = -1;
        this.lastUpTo = null;
        for (const t of TIERS) { this.failures[t] = 0; this.blockedUntil[t] = 0; }
    }

    /** Forget streaks (e.g. after the window was hidden): the next windows start fresh. */
    resetStreaks(): void {
        this.badStreak = 0;
        this.goodSince = -1;
    }

    evaluate(s: WindowSample, refreshMs: number, nowSeconds: number): GovernorDecision {
        const c = this.cfg;
        if (s.frames < c.minFrames || !(refreshMs > 0)) return null;
        const bad = s.p50 > refreshMs * c.badP50Ratio || s.longFramePct > c.badLongPct;
        const good = s.p50 <= refreshMs * c.goodP50Ratio && s.longFramePct < c.goodLongPct;

        if (bad) {
            this.goodSince = -1;
            this.badStreak++;
            if (this.badStreak >= c.downAfterBadWindows) {
                this.badStreak = 0;
                return this.stepDown(nowSeconds);
            }
            return null;
        }
        this.badStreak = 0;
        if (!good) {            // in-between: neither punish nor reward
            this.goodSince = -1;
            return null;
        }
        if (this.goodSince < 0) this.goodSince = nowSeconds;
        if (nowSeconds - this.goodSince >= c.upAfterSeconds) return this.stepUp(nowSeconds);
        return null;
    }

    private stepDown(now: number): GovernorDecision {
        const i = TIERS.indexOf(this.tier_);
        if (i >= TIERS.length - 1) return null;
        // Did the last step up fail quickly? Then retrying that tier waits longer.
        if (this.lastUpTo === this.tier_ && now - this.lastUpAt < this.cfg.probationSeconds) {
            this.failures[this.tier_]++;
        }
        const left = this.tier_;
        const cooldown = Math.min(this.cfg.baseCooldownSeconds * 2 ** this.failures[left],
                                  this.cfg.maxCooldownSeconds);
        this.blockedUntil[left] = now + cooldown;
        this.tier_ = TIERS[i + 1];
        this.goodSince = -1;
        this.lastUpTo = null;
        this.switches_++;
        return { tier: this.tier_, reason: 'down' };
    }

    private stepUp(now: number): GovernorDecision {
        const i = TIERS.indexOf(this.tier_);
        const ceilingIndex = TIERS.indexOf(this.ceiling);
        if (i <= ceilingIndex) return null;              // already at the ceiling
        const target = TIERS[i - 1];
        if (now < this.blockedUntil[target]) return null; // still cooling down
        this.tier_ = target;
        this.goodSince = -1;
        this.lastUpAt = now;
        this.lastUpTo = target;
        this.switches_++;
        return { tier: target, reason: 'up' };
    }
}
