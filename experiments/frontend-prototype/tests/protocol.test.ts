// JSON protocol tests (M0.6): strict validation, level range, unknown types,
// prototype pollution, fuzzing, and a static check that the frontend has no
// code-execution sinks a message could reach.

import { describe, test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, readdirSync, statSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { parseOrbMessage, ORB_STATES } from '../src/orb/protocol.ts';
import { mulberry32 } from '../src/audio/level-generator.ts';

const root = join(fileURLToPath(new URL('.', import.meta.url)), '..');

describe('protocol: valid messages', () => {
    test('every state is delivered', () => {
        for (const s of ORB_STATES) assert.deepEqual(parseOrbMessage({ type: 'state', state: s }), { type: 'state', state: s });
    });

    test('level boundaries 0 and 1 are accepted', () => {
        for (const v of [0, 0.5, 1]) {
            assert.deepEqual(parseOrbMessage({ type: 'level', channel: 'input', value: v }),
                { type: 'level', channel: 'input', value: v });
        }
    });

    test('motion, display, quality, idleFpsCap, ping', () => {
        assert.deepEqual(parseOrbMessage({ type: 'motion', mode: 'off' }), { type: 'motion', mode: 'off' });
        assert.deepEqual(parseOrbMessage({ type: 'display', refreshHz: 144 }), { type: 'display', refreshHz: 144 });
        assert.deepEqual(parseOrbMessage({ type: 'quality', quality: 'low' }), { type: 'quality', quality: 'low' });
        assert.deepEqual(parseOrbMessage({ type: 'idleFpsCap', fps: 20 }), { type: 'idleFpsCap', fps: 20 });
        assert.deepEqual(parseOrbMessage({ type: 'ping', id: 7 }), { type: 'ping', id: 7 });
    });

    test('extra fields are dropped: the result is a fresh object with known fields only', () => {
        const raw = { type: 'state', state: 'thinking', script: 'alert(1)', html: '<img onerror=x>', extra: { deep: 1 } };
        const m = parseOrbMessage(raw);
        assert.deepEqual(m, { type: 'state', state: 'thinking' });
        assert.notEqual(m, raw);
        assert.deepEqual(Object.keys(m as object).sort(), ['state', 'type']);
    });
});

describe('protocol: rejected messages', () => {
    test('audio level outside 0..1 or not a finite number', () => {
        const bad = [-0.0001, 1.0001, -1, 2, 1e9, Number.NaN, Number.POSITIVE_INFINITY, Number.NEGATIVE_INFINITY,
                     '0.5', null, undefined, true, [0.5], { v: 0.5 }];
        for (const value of bad) {
            assert.equal(parseOrbMessage({ type: 'level', channel: 'output', value }), null, String(value));
        }
    });

    test('unknown types and malformed shapes', () => {
        const bad: unknown[] = [
            null, undefined, 42, 'state', true, [], [{ type: 'state', state: 'idle' }], {},
            { type: 'State', state: 'idle' }, { type: 'state' }, { type: 'state', state: 'IDLE' },
            { type: 'state', state: 'dancing' }, { type: 'state', state: 1 },
            { type: 'level', channel: 'side', value: 0.5 }, { type: 'level', value: 0.5 },
            { type: 'quality', quality: 'ultra' }, { type: 'motion', mode: 'crazy' },
            { type: 'idleFpsCap', fps: 0 }, { type: 'idleFpsCap', fps: 1000 },
            { type: 'display', refreshHz: 5 }, { type: 'display', refreshHz: 10_000 },
            { type: 'ping', id: -1 }, { type: 'ping', id: 1.5 }, { type: 'ping', id: '1' },
            { type: 'eval', code: 'process.exit()' }, { type: 'exec', cmd: 'calc.exe' },
            { type: 'navigate', url: 'https://evil.example' }, { type: 'innerHTML', html: '<script>' },
            { type: 'state', state: 'x'.repeat(1_000_000) },
            { type: 'quality', quality: 'high'.padEnd(5000, ' ') },
        ];
        for (const b of bad) {
            assert.equal(parseOrbMessage(b), null, JSON.stringify(b)?.slice(0, 80));
        }
    });

    test('prototype pollution attempts neither pass nor pollute', () => {
        const fromJson = JSON.parse('{"type":"state","state":"idle","__proto__":{"polluted":true,"type":"eval"}}');
        assert.deepEqual(parseOrbMessage(fromJson), { type: 'state', state: 'idle' });
        assert.equal(({} as Record<string, unknown>).polluted, undefined);
        // A "type" that is only inherited from the prototype does not count.
        const inherited = Object.create({ type: 'state', state: 'idle' });
        assert.equal(parseOrbMessage(inherited), null);
        assert.equal(parseOrbMessage(JSON.parse('{"__proto__":{"type":"state","state":"idle"}}')), null);
    });

    test('fuzz: 20,000 random values never throw and only yield well-formed messages', () => {
        const r = mulberry32(1234);
        const pick = <T>(xs: readonly T[]): T => xs[Math.floor(r() * xs.length)];
        const strings = ['state', 'level', 'quality', 'motion', 'display', 'ping', 'idleFpsCap', 'eval',
                         'idle', 'speaking', 'input', 'output', 'high', 'off', '', '__proto__', 'constructor'];
        const scalar = (): unknown => pick([
            () => r() * 4 - 1, () => Math.floor(r() * 300), () => pick(strings), () => null,
            () => r() < 0.5, () => Number.NaN, () => Number.POSITIVE_INFINITY, () => undefined,
        ])();
        const value = (depth: number): unknown => {
            const k = r();
            if (depth > 2 || k < 0.6) return scalar();
            if (k < 0.75) return Array.from({ length: Math.floor(r() * 3) }, () => value(depth + 1));
            const o: Record<string, unknown> = {};
            for (let i = 0; i < 1 + Math.floor(r() * 4); i++) o[pick([...strings, 'type', 'value', 'channel', 'mode', 'id', 'fps', 'refreshHz'])] = value(depth + 1);
            return o;
        };
        // Half the inputs are mutations of valid messages (one field dropped,
        // replaced or added), so both branches of the validator are exercised.
        const templates: Array<Record<string, unknown>> = [
            { type: 'state', state: 'speaking' }, { type: 'level', channel: 'input', value: 0.5 },
            { type: 'quality', quality: 'low' }, { type: 'motion', mode: 'reduced' },
            { type: 'display', refreshHz: 60 }, { type: 'idleFpsCap', fps: 20 }, { type: 'ping', id: 3 },
        ];
        const mutated = (): unknown => {
            const o: Record<string, unknown> = { ...pick(templates) };
            const keys = Object.keys(o);
            const k = r();
            if (k < 0.25) { /* keep valid */ }
            else if (k < 0.5) delete o[pick(keys)];
            else if (k < 0.8) o[pick(keys)] = value(1);
            else o[pick(strings)] = value(1);
            return o;
        };
        let accepted = 0;
        for (let i = 0; i < 20_000; i++) {
            const v = i % 2 === 0 ? value(0) : mutated();
            const m = parseOrbMessage(v);
            if (m === null) continue;
            accepted++;
            // Anything accepted must re-validate to itself (closed, canonical form).
            assert.deepEqual(parseOrbMessage(JSON.parse(JSON.stringify(m))), m);
            if (m.type === 'level') assert.ok(m.value >= 0 && m.value <= 1);
        }
        assert.ok(accepted > 0, 'the fuzzer should hit some valid messages too');
    });
});

describe('frontend has no code-execution sinks', () => {
    function sources(dir: string): string[] {
        const out: string[] = [];
        for (const name of readdirSync(dir)) {
            const p = join(dir, name);
            if (statSync(p).isDirectory()) out.push(...sources(p));
            else if (p.endsWith('.ts')) out.push(p);
        }
        return out;
    }

    test('no eval / new Function / string timers / HTML injection in src/', () => {
        const sinks: Array<[RegExp, string]> = [
            [/\beval\s*\(/, 'eval('],
            [/new\s+Function\s*\(/, 'new Function('],
            [/\.innerHTML\s*=/, 'innerHTML ='],
            [/\.outerHTML\s*=/, 'outerHTML ='],
            [/insertAdjacentHTML/, 'insertAdjacentHTML'],
            [/document\.write/, 'document.write'],
            [/setTimeout\(\s*['"`]/, 'string setTimeout'],
            [/setInterval\(\s*['"`]/, 'string setInterval'],
            [/\bimport\s*\(/, 'dynamic import('],
            [/location\s*=|location\.href\s*=|location\.assign|window\.open\s*\(/, 'navigation'],
        ];
        for (const file of sources(join(root, 'src'))) {
            const code = readFileSync(file, 'utf8');
            for (const [re, name] of sinks) assert.ok(!re.test(code), `${name} found in ${file}`);
        }
    });

    test('page CSP forbids inline and eval\'d script and any network access', () => {
        const html = readFileSync(join(root, 'public', 'index.html'), 'utf8');
        const csp = /Content-Security-Policy"\s*content="([^"]+)"/.exec(html)?.[1] ?? '';
        assert.ok(csp.includes("script-src 'self'"), csp);
        assert.ok(!csp.includes('unsafe-eval') && !csp.includes('unsafe-inline'), csp);
        assert.ok(csp.includes("connect-src 'none'"), csp);
        assert.ok(!/<script>[^<]/.test(html), 'no inline script blocks');
        assert.ok(!/\son[a-z]+\s*=/.test(html), 'no inline event handlers');
    });
});
