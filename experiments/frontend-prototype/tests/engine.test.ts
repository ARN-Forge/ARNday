// OrbEngine scheduling tests with a fake 60 Hz vsync (tests/fake-clock.ts).
// Covers M0.2 (idle 20 fps, no needless loops), M0.3 (hidden window), M0.4
// (adaptive quality end-to-end) and M0.5 (reduced motion frame rates).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { OrbEngine, type EngineStats } from '../src/orb/engine.ts';
import { FakeClock, FakeRenderer, hooks } from './fake-clock.ts';

function setup(opts: ConstructorParameters<typeof OrbEngine>[2] = {}) {
    const clock = new FakeClock(60);
    const renderer = new FakeRenderer(clock);
    const stats: EngineStats[] = [];
    const engine = new OrbEngine(renderer, hooks(clock, stats), opts);
    engine.start();
    return { clock, renderer, stats, engine };
}

/** Rendered frames per second over `seconds` of fake time. */
function measureFps(clock: FakeClock, renderer: FakeRenderer, seconds: number): number {
    const before = renderer.renders;
    clock.run(seconds * 1000);
    return (renderer.renders - before) / seconds;
}

describe('OrbEngine scheduling', () => {
    test('idle renders at the 20 fps cap once settled, active states at 60 fps', () => {
        const { clock, renderer, engine } = setup({ idleFpsCap: 20 });
        clock.run(4000); // settle
        assert.equal(engine.scheduleMode, 'capped');
        const idleFps = measureFps(clock, renderer, 10);
        assert.ok(Math.abs(idleFps - 20) <= 1, `idle fps ${idleFps}`);
        engine.handle({ type: 'state', state: 'speaking' });
        clock.run(200);
        assert.equal(engine.scheduleMode, 'continuous');
        const speakFps = measureFps(clock, renderer, 5);
        assert.ok(Math.abs(speakFps - 60) <= 1, `speaking fps ${speakFps}`);
    });

    test('idle stays at 20 fps even when rAF answers with the already-started vsync (Chromium)', () => {
        // Regression: on hardware the first scheduler alternated 33/50 ms frames (25 fps).
        const { clock, renderer } = setup({ idleFpsCap: 20 });
        clock.staleTimestamps = true;
        clock.run(4000);
        const fps = measureFps(clock, renderer, 10);
        assert.ok(Math.abs(fps - 20) <= 1, `idle fps with stale rAF timestamps: ${fps}`);
        // And it still does not poll every vsync: at most ~2-3 rAF callbacks per drawn frame.
        const cbBefore = clock.rafCallbacks, rBefore = renderer.renders;
        clock.run(5000);
        const perFrame = (clock.rafCallbacks - cbBefore) / (renderer.renders - rBefore);
        assert.ok(perFrame <= 2.5, `rAF callbacks per drawn frame ${perFrame}`);
    });

    test('capped idle requests no rAF between frames (timer, then one rAF)', () => {
        const { clock, engine } = setup({ idleFpsCap: 20 });
        clock.run(4000);
        let rafPendingFrames = 0;
        let samples = 0;
        clock.run(3000, () => {
            samples++;
            if (engine.scheduleMode === 'capped' && engine.pendingCallbacks === 1) rafPendingFrames++;
        });
        assert.equal(rafPendingFrames, samples, 'exactly one callback is always pending while capped');
    });

    test('never more than one pending callback, through every kind of event', () => {
        const { clock, engine } = setup({ idleFpsCap: 20 });
        const states = ['listening', 'thinking', 'speaking', 'interrupted', 'idle'] as const;
        for (let round = 0; round < 20; round++) {
            engine.handle({ type: 'state', state: states[round % states.length] });
            for (let i = 0; i < 200; i++) engine.handle({ type: 'level', channel: 'output', value: (i % 10) / 10 });
            engine.handle({ type: 'motion', mode: round % 3 === 0 ? 'off' : round % 3 === 1 ? 'reduced' : 'full' });
            engine.resize(300, 300, 1);
            if (round % 4 === 0) { engine.setVisible(false); engine.setVisible(true); }
            clock.run(700);
        }
        assert.equal(clock.maxPending, 1, `max pending callbacks ${clock.maxPending}`);
    });

    test('a state change during capped idle is shown at the next vsync, not after the cap interval', () => {
        const { clock, renderer, engine } = setup({ idleFpsCap: 20 });
        clock.run(4000);
        clock.step(); // somewhere inside a capped interval
        const before = renderer.renders;
        engine.handle({ type: 'state', state: 'listening' });
        clock.step();
        assert.equal(renderer.renders, before + 1, 'rendered on the very next vsync');
    });

    test('hidden window: nothing scheduled, nothing rendered, messages still applied', () => {
        const { clock, renderer, engine } = setup();
        clock.run(1000);
        engine.setVisible(false);
        assert.equal(engine.scheduleMode, 'paused');
        assert.equal(clock.pending, 0);
        const before = renderer.renders;
        engine.handle({ type: 'state', state: 'speaking' });
        for (let i = 0; i < 10_000; i++) engine.handle({ type: 'level', channel: 'output', value: 0.5 });
        clock.run(60_000);
        assert.equal(renderer.renders, before, 'no frames while hidden');
        assert.equal(clock.pending, 0, 'no queued work while hidden');
        assert.equal(engine.controller.state, 'speaking', 'state applied while hidden');
    });

    test('resume after a long pause: no jump, no burst, normal rate', () => {
        const { clock, renderer, engine } = setup();
        engine.handle({ type: 'state', state: 'thinking' });
        clock.run(2000);
        engine.setVisible(false);
        clock.run(10 * 60_000); // 10 minutes hidden
        const t0 = engine.controller.params.time;
        engine.setVisible(true);
        clock.step();
        const step = engine.controller.params.time - t0;
        assert.ok(step > 0 && step < 0.05, `animation time advanced ${step}s on resume (must be one frame)`);
        const fps = measureFps(clock, renderer, 3);
        assert.ok(fps <= 61, `no burst after resume: ${fps} fps`);
        assert.ok(fps >= 59, `back to normal rate: ${fps} fps`);
    });

    test('motion off: renders the transition, then sleeps with nothing scheduled', () => {
        const { clock, renderer, engine } = setup({ motion: 'off' });
        clock.run(5000);
        assert.equal(engine.scheduleMode, 'sleep');
        assert.equal(clock.pending, 0);
        const before = renderer.renders;
        clock.run(30_000);
        assert.equal(renderer.renders, before, 'still image: no frames while nothing changes');
        engine.handle({ type: 'state', state: 'thinking' });
        clock.run(5000);
        const transition = renderer.renders - before;
        assert.ok(transition > 10 && transition < 400, `cross-fade frames ${transition}`);
        assert.equal(engine.scheduleMode, 'sleep');
        // Level messages do not wake a still orb into continuous rendering forever.
        engine.handle({ type: 'state', state: 'speaking' });
        clock.run(5000, () => engine.handle({ type: 'level', channel: 'output', value: 0.9 }));
        assert.equal(engine.scheduleMode, 'sleep');
    });

    test('reduced motion: active states at 30 fps, idle at 15 fps', () => {
        const { clock, renderer, engine } = setup({ motion: 'reduced', idleFpsCap: 20 });
        engine.handle({ type: 'state', state: 'speaking' });
        clock.run(1000);
        const active = measureFps(clock, renderer, 5);
        assert.ok(Math.abs(active - 30) <= 1, `reduced speaking fps ${active}`);
        engine.handle({ type: 'state', state: 'idle' });
        clock.run(5000);
        const idle = measureFps(clock, renderer, 10);
        assert.ok(Math.abs(idle - 15) <= 1, `reduced idle fps ${idle}`);
    });

    test('stats are emitted about once per second while rendering', () => {
        const { clock, stats, engine } = setup();
        engine.handle({ type: 'state', state: 'listening' });
        clock.run(10_000);
        assert.ok(stats.length >= 9 && stats.length <= 12, `stats ${stats.length}`);
        const last = stats[stats.length - 1];
        assert.equal(last.schedule, 'continuous');
        assert.ok(Math.abs(last.fps - 60) < 1.5);
    });
});

describe('adaptive quality, end to end', () => {
    test('sustained GPU overload steps down; recovery steps back up; no flapping', () => {
        const { clock, renderer, engine } = setup({ quality: 'auto' });
        engine.handle({ type: 'state', state: 'speaking' });
        clock.run(3000);
        // Overload: high costs 25 ms per frame (cannot hold 60 fps), medium 12 ms (can).
        renderer.cost = { high: 25, medium: 12, low: 5 };
        clock.run(15_000);
        assert.equal(renderer.tier, 'medium', 'stepped down exactly one tier');
        // Load disappears (e.g. another app closed).
        renderer.cost = { high: 8, medium: 6, low: 4 };
        clock.run(60_000);
        assert.equal(renderer.tier, 'high', 'returned to high after stable performance');
        assert.deepEqual(renderer.tierLog, ['medium', 'high']);
    });

    test('a short stall does not change quality', () => {
        const { clock, renderer, engine } = setup({ quality: 'auto' });
        engine.handle({ type: 'state', state: 'speaking' });
        clock.run(5000);
        renderer.cost = { high: 40, medium: 40, low: 40 };
        clock.run(1500);                     // < one bad-window streak
        renderer.cost = { high: 0, medium: 0, low: 0 };
        clock.run(30_000);
        assert.equal(renderer.tierLog.length, 0);
    });

    test('idle-capped and hidden periods are never judged by the governor', () => {
        const { clock, renderer, engine } = setup({ quality: 'auto', idleFpsCap: 20 });
        clock.run(5000); // capped idle: 50 ms frame intervals are intended, not slow
        clock.run(30_000);
        engine.setVisible(false);
        clock.run(30_000);
        engine.setVisible(true);
        clock.run(10_000);
        assert.equal(renderer.tierLog.length, 0);
    });
});
