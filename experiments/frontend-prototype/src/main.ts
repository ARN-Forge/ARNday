// SPDX-License-Identifier: MIT
//
// main.ts — prototype page: orb + controls + live metrics.
//
// URL parameters (all optional; they configure the experiment, they are not
// part of the backend protocol):
//   mode=worker|main|css      rendering mode (default worker, falls back automatically)
//   quality=auto|high|medium|low
//   idlecap=20                idle FPS cap (60 = uncapped)
//   motion=system|full|reduced|off
//   demo=0|1                  run the scripted state cycle (default 1 without a host)
//   source=demo|host          who drives states/levels (default host if one exists)
//   state=<state>             fixed initial state (measurements without a host)
//   ui=min                    orb only (no control panel)
//   mainstats=1               also measure the main thread with its own rAF loop
//                             (diagnostics only: the loop itself costs CPU)
//   jank=1                    block the main thread 150 ms every second
//   stress=AT,FOR,PASSES      test-only GPU stress for the adaptive-quality test
//
// In a native host (WebView2 / WebKitGTK) the backend drives the orb through
// the transport; the page reports first-frame, stats, tier changes and pong
// messages back. Every inbound message is validated (parseOrbMessage) and
// counted; nothing inbound is ever interpreted as code.

import { SpeechLevelGenerator } from './audio/level-generator.ts';
import { detectTransport } from './host/transport.ts';
import { FrameStats, emptySummary } from './metrics/frame-stats.ts';
import type { EngineStats } from './orb/engine.ts';
import {
    parseOrbMessage, ORB_STATES, type MotionMode, type OrbState, type QualityRequest,
} from './orb/protocol.ts';
import { OrbView, type OrbMode } from './orb/view.ts';
import type { StressOption } from './orb/worker-protocol.ts';

const params = new URLSearchParams(location.search);
const transport = detectTransport();
const source = params.get('source') ?? (transport.name === 'none' ? 'demo' : 'host');
const requestedMode = (params.get('mode') ?? 'worker') as OrbMode;
const quality = (params.get('quality') ?? 'auto') as QualityRequest;
const idleCapParam = Number(params.get('idlecap') ?? '20');
const idleCap = Number.isFinite(idleCapParam) && idleCapParam > 0 ? idleCapParam : 20;
const motionParam = params.get('motion');
const motion: MotionMode = motionParam === 'full' || motionParam === 'reduced' || motionParam === 'off'
    ? motionParam : 'system';
const autoDemo = (params.get('demo') ?? (source === 'demo' ? '1' : '0')) === '1';
const noise = params.get('noise') === 'procedural' ? 'procedural' : 'texture';
const stress = parseStress(params.get('stress'));
if (params.get('ui') === 'min') document.body.classList.add('min');

function parseStress(v: string | null): StressOption | null {
    if (!v) return null;
    const [a, f, p] = v.split(',').map(Number);
    return [a, f, p].every((x) => Number.isFinite(x) && x >= 0) ? { atSeconds: a, forSeconds: f, passes: p } : null;
}

const $ = <T extends HTMLElement>(id: string): T => document.getElementById(id) as T;
const stage = $('orb-stage');
const statsEl = $('stats');
const stateLabel = $('state-label');

const startEpoch = performance.timeOrigin;
let firstFrameEpoch = 0;
let lastStats: (EngineStats & { mode: OrbMode }) | null = null;

// Protocol accounting (reported to the host with every stats message).
const protocol = { accepted: 0, rejected: 0, lastRejectedType: '' };

const view = new OrbView({
    host: stage,
    mode: requestedMode,
    quality,
    idleFpsCap: idleCap,
    noise,
    motion,
    stress,
    workerUrl: 'orb-worker.js',
    onStats: (s) => {
        lastStats = s;
        renderStats();
        transport.send({
            type: 'stats', ...s, heapMB: heapMB(), protocol: { ...protocol },
            visibility: document.visibilityState,
            ...(mainStatsOn ? { mainThread: { ...mainSummary } } : {}),
        });
    },
    onFirstFrame: (epochMs, mode) => {
        if (firstFrameEpoch) return;
        firstFrameEpoch = epochMs;
        transport.send({ type: 'first-frame', epochMs, pageStartEpochMs: startEpoch, mode });
    },
    onStateChange: (_from, to) => {
        stateLabel.textContent = to;
        currentState = to;
        highlight(to);
    },
    onTierChange: (tier, reason) => transport.send({ type: 'tier', tier, reason, at: Date.now() }),
});

// ---------------------------------------------------------------- state input
let currentState: OrbState = 'idle';

function setState(s: OrbState): void {
    currentState = s;
    view.send({ type: 'state', state: s });
    stateLabel.textContent = s;
    highlight(s);
}

function highlight(s: OrbState): void {
    for (const st of ORB_STATES) $(`btn-${st}`).classList.toggle('active', st === s);
}

for (const st of ORB_STATES) {
    $(`btn-${st}`).addEventListener('click', () => {
        stopDemo();
        setState(st);
    });
}

// Inbound messages from the native backend: validate, count, then apply.
let displayReceived = false;
transport.onMessage((raw) => {
    const msg = parseOrbMessage(raw);
    if (!msg) {
        protocol.rejected++;
        const t = (raw as { type?: unknown } | null)?.type;
        protocol.lastRejectedType = typeof t === 'string' ? t.slice(0, 32) : typeof raw;
        return;
    }
    protocol.accepted++;
    if (msg.type === 'ping') {
        transport.send({ type: 'pong', id: msg.id });
        return;
    }
    if (msg.type === 'display') displayReceived = true;
    if (msg.type === 'state') {
        currentState = msg.state;
        stateLabel.textContent = msg.state;
        highlight(msg.state);
    }
    view.send(msg);
});

// Without a backend telling us the refresh rate, probe it once: 40 frames of
// main-thread rAF, median interval. The probe then stops (no permanent loop).
window.setTimeout(() => {
    if (displayReceived) return;
    const deltas: number[] = [];
    let last = -1;
    const probe = (t: number): void => {
        if (last >= 0) deltas.push(t - last);
        last = t;
        if (deltas.length < 40) { requestAnimationFrame(probe); return; }
        deltas.sort((a, b) => a - b);
        const hz = 1000 / deltas[20];
        if (!displayReceived && hz >= 20 && hz <= 500) view.send({ type: 'display', refreshHz: hz });
    };
    requestAnimationFrame(probe);
}, 500);

// --------------------------------------------- synthetic levels (demo source)
const inputGen = new SpeechLevelGenerator({ seed: 11, noiseFloor: 0.04, loudness: 0.8 });
const outputGen = new SpeechLevelGenerator({ seed: 29, noiseFloor: 0.0, loudness: 0.95 });
const LEVEL_HZ = 50; // what the C++ audio layer will send
if (source === 'demo') {
    setInterval(() => {
        const dt = 1 / LEVEL_HZ;
        if (currentState === 'listening') view.send({ type: 'level', channel: 'input', value: inputGen.next(dt) });
        else if (currentState === 'speaking') view.send({ type: 'level', channel: 'output', value: outputGen.next(dt) });
    }, 1000 / LEVEL_HZ);
}

// Scripted cycle: idle -> listening -> thinking -> speaking -> interrupted -> idle ...
const SCRIPT: ReadonlyArray<[OrbState, number]> = [
    ['idle', 4000], ['listening', 5000], ['thinking', 3500], ['speaking', 6000],
    ['interrupted', 1500], ['listening', 3000], ['thinking', 2500], ['speaking', 5000],
];
let demoTimer = 0;
let demoIndex = 0;
function runDemoStep(): void {
    const [st, ms] = SCRIPT[demoIndex % SCRIPT.length];
    demoIndex++;
    setState(st);
    demoTimer = window.setTimeout(runDemoStep, ms);
}
function startDemo(): void {
    stopDemo();
    demoIndex = 0;
    runDemoStep();
    $('btn-demo').classList.add('active');
}
function stopDemo(): void {
    if (demoTimer) clearTimeout(demoTimer);
    demoTimer = 0;
    $('btn-demo').classList.remove('active');
}
$('btn-demo').addEventListener('click', () => (demoTimer ? stopDemo() : startDemo()));
if (autoDemo) startDemo();
const fixedState = params.get('state');
if (fixedState && (ORB_STATES as readonly string[]).includes(fixedState)) setState(fixedState as OrbState);

// -------------------------------------------------------- quality / mode UI
const qualitySel = $<HTMLSelectElement>('quality');
qualitySel.value = quality;
qualitySel.addEventListener('change', () => view.send({ type: 'quality', quality: qualitySel.value as QualityRequest }));

const modeSel = $<HTMLSelectElement>('mode');
modeSel.value = view.mode;
modeSel.addEventListener('change', () => view.remount(modeSel.value as OrbMode));

const capSel = $<HTMLSelectElement>('idlecap');
capSel.value = String(idleCap);
capSel.addEventListener('change', () => view.send({ type: 'idleFpsCap', fps: Number(capSel.value) }));

const motionSel = $<HTMLSelectElement>('motion');
motionSel.value = motion;
motionSel.addEventListener('change', () => view.send({ type: 'motion', mode: motionSel.value as MotionMode }));

// -------------------------------------------- main-thread jank simulation
let jankTimer = 0;
function startJank(): void {
    jankTimer = window.setInterval(() => {
        const end = performance.now() + 150;
        while (performance.now() < end) { /* busy */ }
    }, 1000);
    $('btn-jank').classList.add('active');
}
if (params.get('jank') === '1') startJank();
$('btn-jank').addEventListener('click', () => {
    if (jankTimer) {
        clearInterval(jankTimer);
        jankTimer = 0;
        $('btn-jank').classList.remove('active');
        return;
    }
    startJank();
});

// ------------------------- optional main-thread frame statistics (diagnostics)
const mainStatsOn = params.get('mainstats') === '1';
const mainStats = new FrameStats(600);
const mainSummary = emptySummary();
if (mainStatsOn) {
    let mainLast = -1;
    let mainWindow = performance.now();
    const mainTick = (t: number): void => {
        if (mainLast >= 0) mainStats.push(t - mainLast, true);
        mainLast = t;
        if (t - mainWindow >= 1000) {
            mainWindow = t;
            mainStats.summarizeAndReset(mainSummary);
        }
        requestAnimationFrame(mainTick);
    };
    requestAnimationFrame(mainTick);
}

function heapMB(): number | null {
    const m = (performance as unknown as { memory?: { usedJSHeapSize: number } }).memory;
    return m ? Math.round((m.usedJSHeapSize / 1048576) * 10) / 10 : null;
}

function renderStats(): void {
    const s = lastStats;
    if (!s) return;
    const startup = firstFrameEpoch ? `${Math.round(firstFrameEpoch - startEpoch)} ms` : '—';
    const heap = heapMB();
    statsEl.textContent =
        `mode       ${s.mode} (${s.renderer}, tier ${s.tier}${s.quality === 'auto' ? ', auto' : ''}, noise ${s.noise})\n` +
        `schedule   ${s.schedule}, target ${s.targetFps} fps, motion ${s.motion}, refresh ${(1000 / s.refreshMs).toFixed(0)} Hz\n` +
        `orb fps    ${s.fps.toFixed(1)}  frames ${s.frames}\n` +
        `frame ms   p50 ${s.p50.toFixed(1)}  p95 ${s.p95.toFixed(1)}  p99 ${s.p99.toFixed(1)}  max ${s.max.toFixed(1)}\n` +
        `late       ${s.longFramePct.toFixed(1)} %   tier changes ${s.tierChanges}\n` +
        (mainStatsOn ? `main fps   ${mainSummary.fps.toFixed(1)}  p95 ${mainSummary.p95.toFixed(1)} ms  max ${mainSummary.max.toFixed(1)} ms\n` : '') +
        `protocol   accepted ${protocol.accepted}  rejected ${protocol.rejected}\n` +
        `js heap    ${heap === null ? 'n/a' : heap + ' MB'} (page)\n` +
        `1st frame  ${startup} after page start   transport ${transport.name}`;
}

// Automation hook (browser pane / host scripts). Same validation as the transport.
(window as unknown as { arndayOrb: unknown }).arndayOrb = {
    send: (raw: unknown) => {
        const m = parseOrbMessage(raw);
        if (m) view.send(m);
        return m !== null;
    },
    stats: () => ({ orb: lastStats, protocol: { ...protocol }, heapMB: heapMB(),
                    firstFrameMs: firstFrameEpoch ? firstFrameEpoch - startEpoch : null }),
    startDemo, stopDemo,
    remount: (m: OrbMode) => view.remount(m),
};
