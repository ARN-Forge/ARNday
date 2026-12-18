// SPDX-License-Identifier: MIT
//
// worker-protocol.ts — messages between the page and the orb Worker.
// Internal to the frontend: the backend never talks to the Worker directly,
// every backend message is validated by the page first.

import type { MotionLevel } from './controller.ts';
import type { EngineStats } from './engine.ts';
import type { OrbState, QualityRequest } from './protocol.ts';
import type { ShaderTier } from './shaders.ts';

export interface StressOption { atSeconds: number; forSeconds: number; passes: number }

export type ToWorker =
    | { kind: 'init'; canvas: OffscreenCanvas; cssW: number; cssH: number; dpr: number;
        quality: QualityRequest; idleFpsCap: number; noise: 'texture' | 'procedural';
        motion: MotionLevel; visible: boolean; stress: StressOption | null }
    | { kind: 'resize'; cssW: number; cssH: number; dpr: number }
    | { kind: 'visible'; visible: boolean }
    | { kind: 'motion'; motion: MotionLevel }
    | { kind: 'orb'; msg: unknown }
    | { kind: 'stop' };

export type FromWorker =
    | { kind: 'ready'; renderer: 'webgl2' | 'webgl1' }
    | { kind: 'webgl-unavailable' }
    | { kind: 'first-frame'; epochMs: number }
    | { kind: 'stats'; stats: EngineStats }
    | { kind: 'state-changed'; from: OrbState; to: OrbState }
    | { kind: 'tier-changed'; tier: ShaderTier; reason: 'down' | 'up' | 'request' };
