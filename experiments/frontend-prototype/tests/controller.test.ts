// Run with: node --test tests/   (Node 22.18+/24 strips the TypeScript types natively)
//
// Verifies the state-transition behaviour the orb promises, without a GPU:
// continuity across every state change, level reactivity, the interrupted ->
// idle return, robustness against bad input and huge frame gaps, and the
// no-allocation contract (params object identity).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { OrbAnimationController, INTERRUPT_HOLD_SECONDS, type OrbParams } from '../src/orb/controller.ts';
import { ORB_STATES, parseOrbMessage, type OrbState } from '../src/orb/protocol.ts';
import { SpeechLevelGenerator } from '../src/audio/level-generator.ts';
import { FrameStats, emptySummary } from '../src/metrics/frame-stats.ts';

const DT = 1 / 60;
const KEYS = ['energy', 'deform', 'speed', 'hue', 'scale', 'glow', 'swirl', 'level', 'ring', 'pulse'] as const;

function snapshot(p: OrbParams): Record<string, number> {
    const s: Record<string, number> = {};
    for (const k of KEYS) s[k] = p[k];
    return s;
}

// Max allowed change of a parameter in one 60 Hz frame.
//  * Shape/colour parameters: per frame a correct exponential approach moves
//    gap * (1 - e^(-rate/60)). Worst cases: glow speaking(loud)->interrupted
//    0.65 at 5/s (0.052), energy 0.6 at 4/s (0.039), scale 0.17 at 6/s (0.016).
//  * ring: the only parameter with the full 0..1 range; fading it completely at
//    5/s moves 1 - e^(-5/60) = 0.080 per frame (an ~0.5 s fade, not a jump).
//  * level: follows the audio envelope at 12/s => <= 1 - e^-0.2 ~= 0.181 even
//    for a full-scale spike. It only drives the halo ring radius/width.
//  * pulse: sin oscillator at 1.4 Hz => <= 2*pi*1.4/60 ~= 0.147.
const STEP_LIMIT: Record<(typeof KEYS)[number], number> = {
    energy: 0.07, deform: 0.07, speed: 0.07, hue: 0.07, scale: 0.07, glow: 0.07,
    swirl: 0.07, ring: 0.085, level: 0.2, pulse: 0.16,
};

/** Runs `frames` frames; returns the worst violation ratio (step / limit) and where it happened. */
function maxStep(c: OrbAnimationController, frames: number, levelFn?: (i: number) => void):
    { ratio: number; key: string; step: number } {
    let worst = { ratio: 0, key: '', step: 0 };
    let prev = snapshot(c.params);
    for (let i = 0; i < frames; i++) {
        levelFn?.(i);
        c.update(DT);
        const cur = snapshot(c.params);
        for (const k of KEYS) {
            const d = Math.abs(cur[k] - prev[k]);
            const ratio = d / STEP_LIMIT[k];
            if (ratio > worst.ratio) worst = { ratio, key: k, step: d };
        }
        prev = cur;
    }
    return worst;
}

describe('OrbAnimationController', () => {
    test('starts idle and settles', () => {
        const c = new OrbAnimationController();
        assert.equal(c.state, 'idle');
        for (let i = 0; i < 240; i++) c.update(DT);
        assert.ok(c.isSettled(), 'idle should settle within 4 s');
    });

    test('every state-to-state transition is continuous (no visual jumps)', () => {
        for (const from of ORB_STATES) {
            for (const to of ORB_STATES) {
                if (from === to) continue;
                const c = new OrbAnimationController();
                c.setState(from);
                for (let i = 0; i < 120; i++) { c.setLevel('input', 0.8); c.setLevel('output', 0.8); c.update(DT); }
                c.setState(to);
                const worst = maxStep(c, 120, () => { c.setLevel('input', 0.8); c.setLevel('output', 0.8); });
                assert.ok(worst.ratio < 1,
                    `${from} -> ${to}: ${worst.key} moved ${worst.step.toFixed(4)} in one frame (limit ${STEP_LIMIT[worst.key as (typeof KEYS)[number]]})`);
            }
        }
    });

    test('a full-scale level spike does not jump the visuals', () => {
        const c = new OrbAnimationController();
        c.setState('speaking');
        for (let i = 0; i < 60; i++) { c.setLevel('output', 0); c.update(DT); }
        const worst = maxStep(c, 30, (i) => c.setLevel('output', i % 2 ? 1 : 0));
        assert.ok(worst.ratio < 1, `${worst.key} moved ${worst.step} in one frame`);
    });

    test('listening reacts to input level, not output level', () => {
        const c = new OrbAnimationController();
        c.setState('listening');
        for (let i = 0; i < 60; i++) { c.setLevel('output', 1); c.update(DT); }
        const quiet = c.params.deform;
        for (let i = 0; i < 60; i++) { c.setLevel('input', 1); c.update(DT); }
        assert.ok(c.params.deform > quiet + 0.1, 'deform should grow with input level');
        assert.ok(c.params.level > 0.9);
    });

    test('speaking reacts to output level', () => {
        const c = new OrbAnimationController();
        c.setState('speaking');
        for (let i = 0; i < 60; i++) { c.setLevel('output', 0); c.update(DT); }
        const quietScale = c.params.scale;
        for (let i = 0; i < 60; i++) { c.setLevel('output', 1); c.update(DT); }
        assert.ok(c.params.scale > quietScale + 0.05);
        assert.ok(c.params.ring > 0.7);
    });

    test('stale levels decay to silence when the backend stops sending', () => {
        const c = new OrbAnimationController();
        c.setState('speaking');
        for (let i = 0; i < 30; i++) { c.setLevel('output', 1); c.update(DT); }
        for (let i = 0; i < 90; i++) c.update(DT); // 1.5 s without messages
        assert.ok(c.params.level < 0.05, `level ${c.params.level}`);
    });

    test('thinking pulses', () => {
        const c = new OrbAnimationController();
        c.setState('thinking');
        let min = Infinity, max = -Infinity;
        for (let i = 0; i < 180; i++) {
            c.update(DT);
            if (i > 60) { min = Math.min(min, c.params.pulse); max = Math.max(max, c.params.pulse); }
        }
        assert.ok(max > 0.5 && min < -0.5, `pulse range ${min}..${max}`);
    });

    test('interrupted returns to idle on its own and converges to the idle look', () => {
        const c = new OrbAnimationController();
        const seen: Array<[OrbState, OrbState]> = [];
        c.onStateChange = (a, b) => seen.push([a, b]);
        c.setState('speaking');
        for (let i = 0; i < 60; i++) { c.setLevel('output', 0.9); c.update(DT); }
        c.setState('interrupted');
        const holdFrames = Math.ceil(INTERRUPT_HOLD_SECONDS / DT) + 1;
        for (let i = 0; i < holdFrames; i++) c.update(DT);
        assert.equal(c.state, 'idle', 'should be idle after the hold');
        assert.deepEqual(seen.map((s) => s[1]), ['speaking', 'interrupted', 'idle']);
        for (let i = 0; i < 300; i++) c.update(DT);
        assert.ok(c.isSettled(), 'should settle to idle within 5 s');
        assert.ok(Math.abs(c.params.scale - 1) < 0.005);
    });

    test('bad input is clamped; huge or invalid dt is safe', () => {
        const c = new OrbAnimationController();
        c.setState('listening');
        c.setLevel('input', Number.NaN);
        c.update(DT);
        c.setLevel('input', 50);
        c.update(10);            // e.g. a tab hidden for 10 s
        c.update(-1);
        c.update(Number.NaN);
        c.update(Number.POSITIVE_INFINITY);
        for (const k of KEYS) assert.ok(Number.isFinite(c.params[k]), `${k} must stay finite`);
        assert.ok(c.params.level <= 1);
    });

    test('params object is reused (no per-frame allocation of state)', () => {
        const c = new OrbAnimationController();
        const ref = c.params;
        for (const s of ORB_STATES) { c.setState(s); for (let i = 0; i < 10; i++) c.update(DT); }
        assert.equal(c.params, ref);
    });

    test('animation time is integrated: changing speed never moves it backwards', () => {
        const c = new OrbAnimationController();
        let prev = c.params.time;
        for (const s of ['thinking', 'idle', 'speaking', 'interrupted', 'listening'] as const) {
            c.setState(s);
            for (let i = 0; i < 60; i++) {
                c.update(DT);
                assert.ok(c.params.time >= prev, 'time must be monotonic');
                assert.ok(c.params.time - prev < 0.05, 'time step must stay small');
                prev = c.params.time;
            }
        }
    });

    test('one hour of simulated cycling stays finite and bounded', () => {
        const c = new OrbAnimationController();
        const gen = new SpeechLevelGenerator({ seed: 7 });
        const cycle: OrbState[] = ['listening', 'thinking', 'speaking', 'interrupted', 'idle'];
        for (let i = 0; i < 60 * 3600; i++) {
            if (i % 300 === 0) c.setState(cycle[(i / 300) % cycle.length]);
            const v = gen.next(DT);
            c.setLevel('input', v);
            c.setLevel('output', v);
            c.update(DT);
        }
        for (const k of KEYS) assert.ok(Number.isFinite(c.params[k]));
        assert.ok(c.params.time >= 0 && c.params.time < 1e4 + 1);
        assert.ok(c.params.scale > 0.8 && c.params.scale < 1.3);
    });
});

describe('motion modes (M0.5)', () => {
    function loudSpeaking(motion: 'full' | 'reduced' | 'off'): OrbAnimationController {
        const c = new OrbAnimationController();
        c.setMotion(motion);
        c.setState('speaking');
        for (let i = 0; i < 180; i++) { c.setLevel('output', 1); c.update(DT); }
        return c;
    }

    test('reduced keeps the character but shrinks every movement', () => {
        const full = loudSpeaking('full').params;
        const reduced = loudSpeaking('reduced').params;
        assert.ok(reduced.deform < full.deform * 0.55, `deform ${reduced.deform} vs ${full.deform}`);
        assert.ok(reduced.ring < full.ring * 0.5);
        assert.ok(reduced.speed < full.speed * 0.6);
        assert.ok(Math.abs(reduced.scale - 1) < Math.abs(full.scale - 1) * 0.5);
        assert.equal(reduced.hue, full.hue, 'colour identity unchanged');
    });

    test('off: no continuous motion, the image settles even while levels stream in', () => {
        const c = loudSpeaking('off');
        assert.ok(c.isSettled(), 'settled although levels keep arriving');
        const t0 = c.params.time;
        for (let i = 0; i < 600; i++) { c.setLevel('output', 1); c.update(DT); }
        assert.ok(c.params.time - t0 < 1e-3, `animation time moved ${c.params.time - t0}`);
        assert.equal(c.params.ring, c.params.ring); // finite
        assert.ok(c.params.ring < 0.01 && c.params.level < 0.01);
    });

    test('off: states stay distinguishable by colour and brightness', () => {
        const look = (s: 'idle' | 'listening' | 'thinking' | 'speaking') => {
            const c = new OrbAnimationController();
            c.setMotion('off');
            c.setState(s);
            for (let i = 0; i < 300; i++) c.update(DT);
            return c.params;
        };
        const idle = look('idle'), listening = look('listening'), thinking = look('thinking');
        assert.ok(Math.abs(listening.hue - thinking.hue) > 0.15);
        assert.ok(thinking.energy > idle.energy + 0.3);
    });

    test('switching motion mode mid-animation is continuous', () => {
        for (const [a, b] of [['full', 'off'], ['off', 'full'], ['full', 'reduced'], ['reduced', 'off']] as const) {
            const c = loudSpeaking(a);
            c.setMotion(b);
            const worst = maxStep(c, 120, () => c.setLevel('output', 1));
            assert.ok(worst.ratio < 1, `${a} -> ${b}: ${worst.key} moved ${worst.step}`);
        }
    });

    test('transitions stay continuous in reduced and off modes', () => {
        for (const motion of ['reduced', 'off'] as const) {
            for (const from of ORB_STATES) for (const to of ORB_STATES) {
                if (from === to) continue;
                const c = new OrbAnimationController();
                c.setMotion(motion);
                c.setState(from);
                for (let i = 0; i < 120; i++) { c.setLevel('input', 0.8); c.setLevel('output', 0.8); c.update(DT); }
                c.setState(to);
                const worst = maxStep(c, 120, () => { c.setLevel('input', 0.8); c.setLevel('output', 0.8); });
                assert.ok(worst.ratio < 1, `${motion} ${from} -> ${to}: ${worst.key} ${worst.step}`);
            }
        }
    });
});

describe('protocol', () => {
    test('accepts valid messages', () => {
        assert.deepEqual(parseOrbMessage({ type: 'state', state: 'thinking' }), { type: 'state', state: 'thinking' });
        assert.deepEqual(parseOrbMessage({ type: 'level', channel: 'output', value: 0.4 }),
            { type: 'level', channel: 'output', value: 0.4 });
        assert.deepEqual(parseOrbMessage({ type: 'ping', id: 3 }), { type: 'ping', id: 3 });
    });

    test('rejects malformed or unknown messages', () => {
        const bad: unknown[] = [
            null, 42, 'state', [], {}, { type: 'state', state: 'dancing' }, { type: 'state' },
            { type: 'level', channel: 'side', value: 1 }, { type: 'level', channel: 'input', value: 'loud' },
            { type: 'level', channel: 'input', value: Number.NaN }, { type: 'quality', quality: 'ultra' },
            { type: 'idleFpsCap', fps: 0 }, { type: 'idleFpsCap', fps: 1000 }, { type: 'eval', code: 'x' },
        ];
        for (const b of bad) assert.equal(parseOrbMessage(b), null, JSON.stringify(b));
    });
});

describe('SpeechLevelGenerator', () => {
    test('is deterministic, bounded and speech-like', () => {
        const a = new SpeechLevelGenerator({ seed: 5 });
        const b = new SpeechLevelGenerator({ seed: 5 });
        let silent = 0, loud = 0;
        for (let i = 0; i < 50 * 60; i++) {
            const va = a.next(0.02);
            assert.equal(va, b.next(0.02));
            assert.ok(va >= 0 && va <= 1);
            if (va < 0.1) silent++;
            if (va > 0.4) loud++;
        }
        assert.ok(silent > 300 && loud > 300, `silent ${silent} loud ${loud}`);
    });
});

describe('FrameStats', () => {
    test('percentiles and long-frame counting', () => {
        const fs = new FrameStats(100, 1000 / 60);
        for (let i = 0; i < 95; i++) fs.push(16.7, true);
        for (let i = 0; i < 5; i++) fs.push(50, false);
        const s = fs.summarizeAndReset(emptySummary());
        assert.equal(s.frames, 100);
        assert.equal(s.longFrames, 5);
        assert.equal(s.rendered, 95);
        assert.ok(Math.abs(s.p50 - 16.7) < 1e-9);
        assert.equal(s.max, 50);
        assert.equal(fs.summarizeAndReset(emptySummary()).frames, 0);
    });
});
