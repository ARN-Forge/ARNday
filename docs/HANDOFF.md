# ARNday — handoff

Written 2026-12-18 so another agent/machine can continue the work. Read this
first, then `docs/shell.md` (design and protocol details).

## What ARNday is

A native C++23 personal AI assistant built on **ARN Core** (`arn::core`, a
separate repo: <https://github.com/ARN-Forge/arn-core>). ARN Core must never be
modified from this repository.

## Decision already made: frontend "option B" (approved 2026-11-17)

A thin C++23 shell hosts the system web view (WebView2 on Windows, WebKitGTK on
Linux), a TypeScript frontend (chat UI + WebGL orb), and the C++ backend
(ARN Core + `AssistantEngine` + future voice layer) in the **same process**,
talking through a validated JSON protocol (**ShellBridge v1**).

* Rejected: A (Qt WebEngine + WebChannel), C (separate frontend process + IPC).
  No Rust.
* Evidence (measured on an Intel i3-N305 / UHD / 8 GB machine) is in
  `experiments/frontend-prototype/results/`. Do not re-litigate without new data.
* The JSON protocol must stay transport-agnostic so option C stays possible.
* The Qt/QML GUI (`arnday_gui`) must keep building and working until the new
  shell reaches feature parity. Retiring Qt (M7) needs a separate decision from
  the owner.

## Milestones

| Stage | Content | Status |
|---|---|---|
| M0 | Frontend prototype/measurements (`experiments/frontend-prototype/`) | done, accepted |
| M1 | Engine bug fixes B1–B7 (`tests/engine_m1_regression_test.cpp`, `engine_bridge_m1_test.cpp`) | done, accepted |
| M2 | `arnday_shell` + ShellBridge v1 | done, accepted |
| M3 | TS desktop UI: Chat/Settings, streaming, safe Markdown, Stop, confirmation cards, conversation snapshot/sync, write-only API keys | delivered; owner said they would accept it |
| M4 | Voice layer | **not started — wait for the owner's M4 brief** |
| M5 | Companion / tray | planned |
| M6 | Linux shell (WebKitGTK behind `IWebShell`) | planned, not implemented |
| M7 | Retire the Qt GUI | planned, needs owner decision |

Do not start M4 or later on your own; the owner gives a brief per stage.

## Repository map

* `include/arnday/`, `src/engine`, `src/tools`, `src/platform` — backend
  (`AssistantEngine`, event bus, tools, settings, secret store).
* `include/arnday/shell/`, `src/shell/` — ShellBridge v1, transcript, `IWebShell`
  seam; `src/shell/windows/` — WebView2 host and `arnday_shell.exe`.
* `shell/frontend/` — TypeScript frontend (npm project, own tests).
* `src/qt/`, `src/qml/` — the Qt GUI (kept working).
* `experiments/frontend-prototype/` — M0 prototype and measurement results.
* `tests/` — C++ tests (engine, Qt bridge, shell protocol/bridge/transcript, e2e).
* `.claude/launch.json` — dev-server configs for browser previews of the
  frontend (`shell-ui-dev` serves `shell/frontend/dist-dev`).

## Building

Prerequisites: Windows, Visual Studio 2022+ (MSVC, C++23), CMake ≥ 3.20,
OpenSSL, Node.js ≥ 22.18, WebView2 Runtime. Qt is only needed for `arnday_gui`
(`-DARNDAY_BUILD_QT_GUI=OFF` skips it).

**ARN Core is required as a sibling checkout** at `../arn-core` (or an installed
`arn_core 0.1.0` package, or `-DARNDAY_ARN_CORE_DIR=...`). Clone it next to this
repo first.

```bat
cd shell\frontend
npm ci
npm run check
cd ..\..
cmake -S . -B build-m3 -DARNDAY_BUILD_SHELL=ON -DARNDAY_FETCH_WEBVIEW2_SDK=ON
cmake --build build-m3 --config Release
ctest --test-dir build-m3 -C Release --output-on-failure
```

Details (WebView2 SDK options, soak test, run flags) are in `docs/shell.md`.
This handoff did not re-run the build or tests: run them first and treat any
failure as a pre-existing state to report, not to hide.

## Rules for working on this project

* Backend-observed truth only: the UI must not invent timestamps or state.
* API keys are write-only from the page and must never reach `settings.json`,
  logs, events, URLs, browser storage or error messages. Test values only
  (fake dummies); never commit a real key.
* The production frontend bundle must not contain the mock backend or any
  HTML-string/`eval` sink (the build checks this). No `innerHTML`, strict CSP,
  strict TypeScript.
* Protocol changes stay additive; protocol version stays 1 unless the owner
  says otherwise.
* Never use a `.local` virtual host name in WebView2 (+~1.85 s start via mDNS).
  Continuous 60 fps animation in Chromium costs ~45% of a core, so idle must cap
  FPS or pause.
* Do not modify ARN Core. Do not touch the Qt bridge for refactors without its
  own regression run.
* Report test results honestly, including what was not run.

## Known debt

* ~150 duplicated lines between `EngineBridge` (Qt) and `ShellBridge`
  (settings normalisation, `EngineConfig` per provider, key check, engine
  replacement with carried conversation, event mapping). A shared `EngineHost`
  is intended for a later stage with its own regression run.
* No conversation history persistence between process runs.
* `docs/architecture.md` is referenced by `README.md` but does not exist yet.
* `README.md` still describes only Phase 1 / Slice 1.

## Language

The owner writes briefs in Ukrainian or English; reply in the language of the
latest message.
