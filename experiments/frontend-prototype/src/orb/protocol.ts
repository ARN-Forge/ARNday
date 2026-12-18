// SPDX-License-Identifier: MIT
//
// protocol.ts — the message contract between the ARNday backend (C++ voice
// layer / ShellBridge) and the orb frontend. Every transport (WebView2
// postMessage, WebKitGTK script handlers, a dev WebSocket, the in-page demo
// generator) delivers exactly these JSON shapes, so the orb never knows which
// shell hosts it.
//
// Security model (see tests/protocol.test.ts):
//   * Messages are DATA, never code. There is no message that names a
//     function, a URL, a script, a selector or HTML. The frontend contains no
//     eval / new Function / innerHTML sinks (enforced by a test), and the page
//     CSP forbids inline and eval'd script.
//   * parseOrbMessage() is a strict allow-list: unknown types, missing or
//     extra-typed fields, out-of-range numbers and oversized strings are
//     rejected as a whole, never partially applied.
//   * The result is always a freshly built object containing only known
//     fields, so unexpected properties (including "__proto__") never travel
//     further into the app.
//   * Audio levels must already be normalised to 0..1 by the backend.
//     Out-of-range values are rejected (they indicate a backend bug), not
//     silently clamped. The controller still clamps defensively.

export type OrbState = 'idle' | 'listening' | 'thinking' | 'speaking' | 'interrupted';

export const ORB_STATES: readonly OrbState[] = [
    'idle', 'listening', 'thinking', 'speaking', 'interrupted',
];

export type LevelChannel = 'input' | 'output';

export type QualityRequest = 'auto' | 'high' | 'medium' | 'low' | 'css';

/**
 * Animation intensity (ARNday setting).
 *   system  : follow the OS "reduce motion" preference
 *   full    : full animation
 *   reduced : gentler, smaller movements, lower frame rates
 *   off     : no continuous motion; state changes cross-fade, then rendering stops
 */
export type MotionMode = 'system' | 'full' | 'reduced' | 'off';

export type OrbMessage =
    | { type: 'state'; state: OrbState }
    | { type: 'level'; channel: LevelChannel; value: number }
    | { type: 'quality'; quality: QualityRequest }
    | { type: 'idleFpsCap'; fps: number }
    | { type: 'motion'; mode: MotionMode }
    | { type: 'display'; refreshHz: number }
    | { type: 'ping'; id: number };

const QUALITY_VALUES: readonly QualityRequest[] = ['auto', 'high', 'medium', 'low', 'css'];
const MOTION_VALUES: readonly MotionMode[] = ['system', 'full', 'reduced', 'off'];
const MAX_ENUM_LENGTH = 16;

function isRecord(v: unknown): v is Record<string, unknown> {
    return typeof v === 'object' && v !== null && !Array.isArray(v);
}

function oneOf<T extends string>(v: unknown, allowed: readonly T[]): v is T {
    return typeof v === 'string' && v.length <= MAX_ENUM_LENGTH && (allowed as readonly string[]).includes(v);
}

function finiteIn(v: unknown, min: number, max: number): v is number {
    return typeof v === 'number' && Number.isFinite(v) && v >= min && v <= max;
}

/** Validates an untrusted message. Returns null for anything malformed. */
export function parseOrbMessage(raw: unknown): OrbMessage | null {
    if (!isRecord(raw)) return null;
    // Own property only: a "type" inherited from a polluted prototype does not count.
    if (!Object.prototype.hasOwnProperty.call(raw, 'type')) return null;
    switch (raw.type) {
    case 'state':
        return oneOf(raw.state, ORB_STATES) ? { type: 'state', state: raw.state } : null;
    case 'level':
        if (raw.channel !== 'input' && raw.channel !== 'output') return null;
        return finiteIn(raw.value, 0, 1) ? { type: 'level', channel: raw.channel, value: raw.value } : null;
    case 'quality':
        return oneOf(raw.quality, QUALITY_VALUES) ? { type: 'quality', quality: raw.quality } : null;
    case 'idleFpsCap':
        return finiteIn(raw.fps, 1, 240) ? { type: 'idleFpsCap', fps: raw.fps } : null;
    case 'motion':
        return oneOf(raw.mode, MOTION_VALUES) ? { type: 'motion', mode: raw.mode } : null;
    case 'display':
        return finiteIn(raw.refreshHz, 20, 500) ? { type: 'display', refreshHz: raw.refreshHz } : null;
    case 'ping':
        return Number.isSafeInteger(raw.id) && (raw.id as number) >= 0
            ? { type: 'ping', id: raw.id as number } : null;
    default:
        return null;
    }
}
