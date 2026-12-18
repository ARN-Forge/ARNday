// QualityGovernor unit tests with synthetic window sequences (M0.4).

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { QualityGovernor } from '../src/orb/quality-governor.ts';

const REFRESH = 1000 / 60;
const GOOD = { frames: 120, p50: 16.7, longFramePct: 0 };
const BAD = { frames: 80, p50: 25, longFramePct: 30 };
const MEH = { frames: 110, p50: 18.5, longFramePct: 4 }; // neither good nor bad
const WINDOW = 2; // seconds

/** Feeds `seconds` worth of windows; returns the governor time afterwards. */
function feed(g: QualityGovernor, t: number, seconds: number, w: typeof GOOD): number {
    for (let s = 0; s < seconds; s += WINDOW) { t += WINDOW; g.evaluate(w, REFRESH, t); }
    return t;
}

describe('QualityGovernor', () => {
    test('one bad window changes nothing', () => {
        const g = new QualityGovernor();
        let t = feed(g, 0, 10, GOOD);
        t = feed(g, t, 2, BAD);
        feed(g, t, 10, GOOD);
        assert.equal(g.tier, 'high');
        assert.equal(g.switches, 0);
    });

    test('a 1.5 s stall split across two windows (~20 % late frames each) changes nothing', () => {
        const g = new QualityGovernor();
        const stalledHalf = { frames: 100, p50: 16.7, longFramePct: 20 };
        let t = feed(g, 0, 10, GOOD);
        t = feed(g, t, 4, stalledHalf);
        feed(g, t, 10, GOOD);
        assert.equal(g.tier, 'high');
    });

    test('regular heavy stutter (every 3rd frame late) is overload even with a normal median', () => {
        const g = new QualityGovernor();
        feed(g, 0, 4, { frames: 90, p50: 16.7, longFramePct: 33 });
        assert.equal(g.tier, 'medium');
    });

    test('two consecutive bad windows step down one tier at a time', () => {
        const g = new QualityGovernor();
        let t = feed(g, 0, 4, BAD);
        assert.equal(g.tier, 'medium');
        t = feed(g, t, 4, BAD);
        assert.equal(g.tier, 'low');
        feed(g, t, 20, BAD);
        assert.equal(g.tier, 'low', 'never below low');
    });

    test('20 s of good windows step back up, never above the ceiling', () => {
        const g = new QualityGovernor('medium');
        let t = feed(g, 0, 4, BAD);
        assert.equal(g.tier, 'low');
        t = feed(g, t, 18, GOOD);
        assert.equal(g.tier, 'low', 'not before 20 s');
        t = feed(g, t, 4, GOOD);
        assert.equal(g.tier, 'medium');
        feed(g, t, 300, GOOD);
        assert.equal(g.tier, 'medium', 'ceiling respected');
    });

    test('in-between windows neither step down nor up', () => {
        const g = new QualityGovernor();
        let t = feed(g, 0, 4, BAD);
        t = feed(g, t, 600, MEH);
        assert.equal(g.tier, 'medium');
        assert.equal(g.switches, 1);
    });

    test('an alternating load converges instead of flapping (exponential back-off)', () => {
        // 6 s overload every 46 s for an hour. Without back-off this would mean
        // ~2 switches per cycle (~156 per hour).
        const g = new QualityGovernor();
        let t = 0;
        let switchesFirstHalf = 0;
        while (t < 3600) {
            t = feed(g, t, 6, BAD);
            t = feed(g, t, 40, GOOD);
            if (t <= 1800) switchesFirstHalf = g.switches;
        }
        const secondHalf = g.switches - switchesFirstHalf;
        assert.ok(g.switches <= 30, `total switches ${g.switches}`);
        assert.ok(secondHalf <= 8, `switches in the second half hour ${secondHalf}`);
    });

    test('after a genuine recovery it does return to high', () => {
        const g = new QualityGovernor();
        let t = 0;
        for (let i = 0; i < 4; i++) { t = feed(g, t, 6, BAD); t = feed(g, t, 40, GOOD); }
        t = feed(g, t, 15 * 60, GOOD); // 15 calm minutes
        assert.equal(g.tier, 'high');
    });

    test('too few frames in a window (e.g. capped idle) is ignored', () => {
        const g = new QualityGovernor();
        feed(g, 0, 60, { frames: 30, p50: 50, longFramePct: 100 });
        assert.equal(g.tier, 'high');
    });
});
