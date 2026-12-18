# ARNday frontend prototype — animated orb + native host evaluation

**Status: isolated experiment.** Nothing here is part of the ARNday build.
The root `CMakeLists.txt` never references this folder, no production source
includes it, and deleting `experiments/frontend-prototype/` (plus the dev-server
entry in `/.claude/launch.json`) removes it completely.

Purpose:

1. Prove that a smooth, audio-reactive, GPU-rendered ARNday orb is feasible in a
   TypeScript/WebGL frontend on low-end hardware (8 GB RAM, integrated GPU).
2. Measure what a web frontend inside a native C++ shell actually costs
   (RAM, CPU, GPU, start-up), instead of guessing.
3. Keep the orb's animation logic independent of the renderer and of the host,
   so it can later be driven by the real ARNday `VoiceController`.

## Layout

```
frontend-prototype/
├── src/
│   ├── orb/
│   │   ├── protocol.ts         backend <-> orb JSON contract + validation
│   │   ├── controller.ts       OrbAnimationController: states + levels + motion -> smoothed params (pure)
│   │   ├── engine.ts           frame scheduler (continuous / capped / sleep / paused) + governor wiring
│   │   ├── quality-governor.ts adaptive quality: step down, step up, exponential back-off (pure)
│   │   ├── shaders.ts          GLSL ES 1.00 orb shader (3 quality tiers) + noise texture
│   │   ├── renderer-webgl.ts   WebGL2/WebGL1 renderer (HTMLCanvas or OffscreenCanvas)
│   │   ├── renderer-css.ts     no-WebGL fallback
│   │   ├── worker.ts           runs the engine in a Worker on an OffscreenCanvas
│   │   ├── worker-protocol.ts  page <-> worker messages
│   │   └── view.ts             OrbView: picks worker / main / css mode
│   ├── audio/level-generator.ts  synthetic speech-like levels (stands in for STT/TTS audio)
│   ├── host/transport.ts       WebView2 / WebKitGTK / none transport detection
│   ├── metrics/frame-stats.ts  allocation-free frame statistics
│   └── main.ts                 demo page: controls + live metrics
├── public/                     index.html, blank.html (baseline), styles.css
├── tests/                      node --test suites (no GPU needed):
│   ├── controller.test.ts      transitions, continuity, robustness, motion modes
│   ├── engine.test.ts          scheduler with a fake 60 Hz vsync (fake-clock.ts)
│   ├── governor.test.ts        adaptive quality with synthetic frame windows
│   └── protocol.test.ts        validation, fuzzing, pollution, no code-execution sinks
├── host-webview2/              standalone C++23 Win32 + WebView2 test host (CMake)
├── scripts/build.mjs           esbuild bundle -> dist/
├── scripts/measure.ps1         process-tree RAM/CPU/GPU + frame-stat sampler
├── scripts/analyze.py          per-phase analysis (states, hidden phases, memory slope)
└── results/                    measurement summaries (*.json); raw logs in results/raw (git-ignored)
```

## Architecture of the orb

```
 backend (C++)                         page main thread                 orb Worker
 ─────────────                         ────────────────                 ──────────
 VoiceController ──state/level JSON──► transport ──parseOrbMessage──►  OrbEngine
 (here: host-webview2                  (validates)       postMessage    ├─ OrbAnimationController  (pure TS)
  audio thread @ 50 Hz)                                                 ├─ WebGLOrbRenderer        (GPU)
                                                                        └─ governor + idle cap
```

* **OrbAnimationController** knows nothing about rendering, DOM, timers or the host.
  Input: `setState()`, `setLevel(channel, 0..1)`, `update(dt)`. Output: one
  preallocated `params` object (energy, deform, speed, hue, scale, glow, swirl,
  level, ring, pulse). Every parameter moves through an exponential approach, so
  no state change or level spike can make a visual jump (tested).
* **States:** idle (slow, calm), listening (cyan, reacts to the *input* level),
  thinking (violet, swirl + pulse), speaking (warm, reacts to the *output* level),
  interrupted (contracts, then returns to idle by itself after 0.45 s).
* **Renderers:** WebGL (one full-screen triangle, 11 float uniforms per frame, no
  per-frame allocation) with three tiers, and a CSS fallback. Context loss is handled.
* **Worker mode** (default): the orb renders on an OffscreenCanvas inside a Worker,
  so main-thread work (chat rendering, markdown, settings) cannot stall it.
* **Frame scheduler** (CPU is dominated by Chromium's per-frame pipeline, so the
  engine only asks for frames it needs; at most one callback is ever pending):
  * `continuous` — rAF every vsync: active voice states, transitions;
  * `capped` — timer + rAF paced by rAF timestamps: idle (default **20 fps**),
    reduced motion (30 fps active, 15 fps idle). No rAF is requested between frames;
  * `sleep` — nothing scheduled: motion "off" once the image has settled;
  * `paused` — window hidden or minimised (page `visibilitychange`, which the host
    triggers with `ICoreWebView2Controller::put_IsVisible(FALSE)`).
* **Adaptive quality** (`quality-governor.ts`): steps down after two consecutive bad
  2-second windows (median > 1.2× refresh, or > 25 % late frames), steps up after 20 s
  of good windows, and doubles the cool-down after a failed step-up (20 s … 10 min),
  so an alternating load converges instead of flapping. Capped and hidden periods are
  never judged. The refresh rate comes from the backend (`display` message) or a
  one-off 40-frame probe.
* **Motion setting** (`motion` message, for the future ARNday settings):
  `system` (follow the OS "reduce motion" preference), `full`, `reduced` (~40–50 %
  amplitudes, lower frame rates), `off` (no continuous motion: states cross-fade by
  colour, then rendering stops).

### Message protocol (backend → orb)

```json
{"type":"state","state":"idle|listening|thinking|speaking|interrupted"}
{"type":"level","channel":"input|output","value":0.0}
{"type":"quality","quality":"auto|high|medium|low|css"}
{"type":"idleFpsCap","fps":20}
{"type":"motion","mode":"system|full|reduced|off"}
{"type":"display","refreshHz":60}
{"type":"ping","id":1}
```

Page → backend: `first-frame`, `stats` (once per second, includes protocol counters),
`tier` (adaptive-quality changes), `pong`.

Validation rules (`parseOrbMessage`, tested in `tests/protocol.test.ts`): strict
allow-list of types; every field type- and range-checked (levels must be finite and
within 0..1, enums ≤ 16 chars); the result is a fresh object with known fields only;
`type` must be an own property. Messages are data only: the frontend has no
eval/Function/innerHTML sinks (enforced by a test) and the CSP forbids inline/eval'd
script and all network access. The host accepts page messages only from its own
origin and caps them at 64 KB.

## Build, test, run

Requirements: Node ≥ 22.18 (tested with 24.22), Visual Studio 2026 (MSVC) for the host,
WebView2 Runtime (preinstalled on Windows 10/11).

```bash
npm install          # typescript 6.0.3 + esbuild 0.28.2, local to this folder
npm run typecheck
npm test             # 53 tests, no GPU needed
npm run build        # -> dist/
```

WebView2 SDK for the host (headers + static loader, not committed):

```bash
mkdir -p host-webview2/third_party/dl
curl -L -o host-webview2/third_party/dl/webview2.nupkg https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/1.0.4258.31/microsoft.web.webview2.1.0.4258.31.nupkg
unzip -o host-webview2/third_party/dl/webview2.nupkg "build/native/include/*" "build/native/x64/*" LICENSE.txt -d host-webview2/third_party/webview2
```

```bash
cmake -S host-webview2 -B host-webview2/build -G "Visual Studio 18 2026" -A x64
cmake --build host-webview2/build --config Release
host-webview2/build/Release/orb_host_webview2.exe --script cycle
```

Host options: `--script cycle|idle|listening|thinking|speaking|protocol-test|none`,
`--query "quality=auto&idlecap=20&motion=system&mode=worker&ui=min"`, `--seconds N`,
`--log file.jsonl`, `--page blank.html`, `--hostname name`, `--devtools`,
`--hide-every S --hide-for S --hide-mode minimize|hide|alternate`,
`--user-data DIR`, `--x PX --y PX`.

Test-only page parameters: `stress=AT,FOR,PASSES` (extra shader passes, to overload the
GPU for the adaptive-quality test), `jank=1`, `mainstats=1` (an extra main-thread rAF
loop for diagnostics — it costs ~14 % of a core by itself).

In a normal browser: serve `dist/` (e.g. `python -m http.server 5180 --directory dist`)
and open `index.html` — the page then drives itself with the synthetic generator.

## Measurements

```powershell
powershell -ExecutionPolicy Bypass -File scripts\measure.ps1 -Name speaking-high -Seconds 60 -Script speaking -Query "ui=min&quality=high"
```

Measures the host's whole process tree (host + WebView2 browser/GPU/renderer/
utility processes): working set, private memory, CPU time, GPU 3D utilisation
(Windows performance counters), plus the page's own frame statistics.
Results of the evaluation run are in `results/`.

**Start-up gotcha:** do not use a `.local` virtual host name. `.local` is the mDNS
TLD; Windows tries to resolve it first and every launch loses ~1.85 s
(first frame 2.57 s with `arnday-orb.local` vs 0.73 s with `arnday-orb.example`,
see `results/15-startup-hostname.json`).

## Known limitations

* Measured on one machine only (Intel i3-N305, UHD Graphics, 7.6 GB RAM, Windows 11,
  WebView2 Runtime 157). Qt WebEngine could not be measured: no Qt installation was
  available on this machine.
* No Linux host yet (WebKitGTK transport is implemented in `transport.ts` but untested).
* The CSS fallback is visually simpler than the WebGL orb.
* GPU utilisation comes from Windows counters sampled every ~5 s; treat it as indicative.
