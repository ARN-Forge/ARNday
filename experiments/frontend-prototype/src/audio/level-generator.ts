// SPDX-License-Identifier: MIT
//
// level-generator.ts — deterministic synthetic audio-level source.
//
// Stands in for the future C++ audio layer during the prototype. It produces
// a speech-like envelope (syllables at ~3-6 Hz grouped into words separated by
// short pauses, plus a low noise floor) in the same normalised 0..1 range the
// real backend will send. Seeded, allocation-free, and DOM-free so tests can
// reproduce it exactly.

/** mulberry32: tiny seeded PRNG, returns floats in [0, 1). */
export function mulberry32(seed: number): () => number {
    let a = seed >>> 0;
    return () => {
        a = (a + 0x6d2b79f5) >>> 0;
        let t = a;
        t = Math.imul(t ^ (t >>> 15), t | 1);
        t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
        return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
}

export interface LevelGeneratorOptions {
    seed?: number;
    /** Background noise level 0..1 (mic hiss / room tone). */
    noiseFloor?: number;
    /** Peak loudness scale 0..1. */
    loudness?: number;
}

export class SpeechLevelGenerator {
    private readonly rand: () => number;
    private readonly noiseFloor: number;
    private readonly loudness: number;
    private syllableLeft = 0;     // seconds left in current syllable
    private syllableDur = 0.2;
    private syllablePeak = 0;
    private syllablesLeftInWord = 0;
    private pauseLeft = 0;        // seconds of silence remaining
    private value = 0;

    constructor(opts: LevelGeneratorOptions = {}) {
        this.rand = mulberry32(opts.seed ?? 0xa7d0);
        this.noiseFloor = opts.noiseFloor ?? 0.03;
        this.loudness = opts.loudness ?? 0.85;
    }

    /** Advance by dt seconds and return the current level (0..1). */
    next(dt: number): number {
        if (!(dt > 0)) return this.value;
        const r = this.rand;
        if (this.pauseLeft > 0) {
            this.pauseLeft -= dt;
            this.value = this.noiseFloor * (0.5 + r());
            return this.value;
        }
        if (this.syllableLeft <= 0) {
            if (this.syllablesLeftInWord <= 0) {
                // Start a new word after an occasional pause.
                if (r() < 0.35) {
                    this.pauseLeft = 0.12 + r() * 0.45;
                    this.syllablesLeftInWord = 0;
                    this.value = this.noiseFloor;
                    return this.value;
                }
                this.syllablesLeftInWord = 1 + Math.floor(r() * 4);
            }
            this.syllablesLeftInWord -= 1;
            this.syllableDur = 1 / (3 + r() * 3); // 3..6 Hz
            this.syllableLeft = this.syllableDur;
            this.syllablePeak = this.loudness * (0.45 + r() * 0.55);
        }
        this.syllableLeft -= dt;
        // Half-sine envelope across the syllable, with slight jitter.
        const phase = 1 - Math.max(this.syllableLeft, 0) / this.syllableDur;
        const env = Math.sin(Math.PI * phase);
        const v = this.noiseFloor + this.syllablePeak * env * (0.9 + 0.2 * r());
        this.value = v < 0 ? 0 : v > 1 ? 1 : v;
        return this.value;
    }
}
