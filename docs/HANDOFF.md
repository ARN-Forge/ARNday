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
| M6 | Linux shell (WebKitGTK behind `IWebShell`) | delivered on Linux by the Linux agent (Claude Duet), waits for the owner's review and a Windows re-run; see "M6 result" below and `docs/shell.md` → Linux |
| M4 | Voice layer | not started — wait for the owner's M4 brief |
| M5 | Companion / tray | planned |
| M7 | Retire the Qt GUI | planned, needs owner decision |

M6 was moved ahead of M4/M5 because the agent that continues the work runs on
Linux and cannot build or run the Windows shell. Do not start M4, M5 or M7 on
your own; the owner gives a brief per stage.

## M6 brief — Linux shell (WebKitGTK)

Goal: `arnday_shell` runs on Linux with the same ShellBridge v1, same
frontend, same behaviour as on Windows. Everything below is a starting
suggestion from the Windows-side author; it was **not** built or verified on
Linux. Check each point against the code before relying on it.

Environment: the working machine is Linux. The Windows shell
(`src/shell/windows/`) can neither be built nor run there, and the owner will
verify Windows later. Therefore: **do not break the Windows build**. Keep
Windows-only code behind `if (WIN32)`, do not edit Windows files except for
deliberate, minimal, clearly reported interface changes, and say in your final
report exactly which Windows paths you touched and could not test.

Starting points:

1. **Does the platform-neutral part build and pass on Linux?** Build
   `arn-core` (sibling checkout), `arnday_core`, `arnday_engine`,
   `arnday_shellbridge` and run `shell_protocol_test`, `shell_bridge_test`,
   `shell_transcript_test` etc. with `-DARNDAY_BUILD_QT_GUI=OFF`. Fix only real
   portability problems and report them. Some of the CMake (OpenSSL DLL
   deployment, `if (WIN32 ...)` test blocks) assumes Windows.
2. **`IWebShell` implementation** (`include/arnday/shell/web_shell.hpp`):
   add `src/shell/linux/webkitgtk_shell.*` (GTK 4 + WebKitGTK 6.0, or GTK 3 +
   WebKitGTK 4.1 if 6.0 is unavailable — decide and document why). Page →
   host through a `WebKitUserContentManager` script-message handler, host →
   page through `webkit_web_view_evaluate_javascript` (JSON must be passed as
   data, never concatenated into script text without escaping). `wake()` is the
   only thread-safe call: use `g_idle_add`/`g_main_context_invoke` with
   coalescing. Keep the callbacks' contract (`on_message`, `on_pump`,
   `on_navigation_starting`, `on_navigation_completed`, `on_closing`) and wipe
   the message buffer after `on_message` (it may carry an API key).
3. **Origin.** Windows maps `https://shell.arnday.example` to the frontend
   folder. On WebKitGTK use a custom URI scheme or equivalent that serves only
   the frontend folder (no path traversal, nothing outside it). The bridge
   drops messages from a foreign origin without any reply, so the allowed
   origin must be configurable per platform rather than hard-coded
   (`kShellOrigin` in `shell_app.hpp`). Keep the strict CSP; adjust it only as
   far as the new scheme requires and say so.
4. **Interface wrinkles.** `WebShellConfig` uses `std::wstring` for title,
   host and start page, which is awkward on Linux. Prefer a small, additive
   change that leaves the Windows code compiling (e.g. UTF-8 strings or
   conversion helpers), not a rewrite.
5. **Frontend transport.** `shell/frontend/src/transport.ts` selects between
   WebView2 and the in-page mock. Add the WebKitGTK transport (same
   `postMessage`/message-event semantics, same validation). The frontend tests
   (`npm run check`) must keep passing, and the production bundle must still
   contain no mock backend and no HTML-string/`eval` sink.
6. **Secret store.** `src/platform/stub/secret_store_stub.cpp` returns
   `Unsupported` on Linux. Implement a libsecret backend (Secret Service API)
   behind `ISecretStore`, keep the "never fall back to plaintext" rule, and
   keep `Unsupported` where no Secret Service is available. Test with fake
   dummy keys only. The write-only API-key flow (M3) must work end to end.
7. **Settings/config directory** on Linux (`platform_services.cpp`): XDG
   (`$XDG_CONFIG_HOME`/`~/.config/ARNday`); web profile under
   `$XDG_DATA_HOME`/`~/.local/share/ARNday`. Never inside the program folder.
8. **CMake.** Replace the Windows-only guard on `ARNDAY_BUILD_SHELL` with
   per-platform selection (WebView2 on Windows, WebKitGTK on Linux via
   `pkg-config`). A Windows configure with the same options as before must give
   the same targets.
9. **End-to-end.** Mirror `tests/shell_e2e_main.cpp` for Linux (headless, e.g.
   under `xvfb-run`, if the environment allows). If a real display is not
   available, say so; do not claim e2e passed without running it.

Done means: Linux build of `arnday_shell` runs the chat UI against the mock
provider; all platform-neutral tests and the frontend `npm run check` pass on
Linux; the libsecret backend round-trips a fake key; `docs/shell.md` gets a
Linux section; the final report lists what was run, what was not, and which
Windows files were touched.

## M6 result (2026-12-18)

* GTK 4 + WebKitGTK 6.0 shell (`src/shell/linux/`), origin
  `arnday://shell.arnday.example` (custom scheme, registered secure; the
  shipped CSP is unchanged), `WebKitGtkTransport` in the frontend, libsecret
  secret store (`src/platform/linux/`), Linux e2e under `xvfb-run`.
* Needs ARN Core's `wip/arnday-core-changes` branch (or a later `main`).
* Run on Ubuntu 24.04, GCC 13.3: all 17 CTest tests pass (shell built with
  `-DARNDAY_BUILD_QT_GUI=OFF`), `npm run check` passes, the e2e passes 20/20
  under four parallel runs, the 200-turn soak passes.
* Not run: the Windows build and tests (no Windows machine); the Qt GUI on
  Linux (Ubuntu 24.04 has Qt 6.4, the project needs 6.5); Clang (Clang 18
  cannot build ARN Core with libstdc++ 13).
* Shared files changed that Windows also builds: `CMakeLists.txt`,
  `include/arnday/shell/web_shell.hpp` (one additive field, `cache_dir`),
  `tests/secret_store_test.cpp` (GCC compile fix + Linux-only checks behind
  environment variables), `shell/frontend/src/selftest.ts` (state across the
  reload in the URL fragment; waits a frame for streamed text). No file under
  `src/shell/windows/` or `src/platform/windows/` was changed.

## Repository map

* `include/arnday/`, `src/engine`, `src/tools`, `src/platform` — backend
  (`AssistantEngine`, event bus, tools, settings, secret store).
* `include/arnday/shell/`, `src/shell/` — ShellBridge v1, transcript, `IWebShell`
  seam; `src/shell/windows/` — WebView2 host and `arnday_shell.exe`;
  `src/shell/linux/` — WebKitGTK host and `arnday_shell` (M6).
* `shell/frontend/` — TypeScript frontend (npm project, own tests).
* `src/qt/`, `src/qml/` — the Qt GUI (kept working).
* `experiments/frontend-prototype/` — M0 prototype and measurement results.
* `tests/` — C++ tests (engine, Qt bridge, shell protocol/bridge/transcript, e2e).
* `.claude/launch.json` — dev-server configs for browser previews of the
  frontend (`shell-ui-dev` serves `shell/frontend/dist-dev`).

## Building

Prerequisites (Windows): Visual Studio 2022+ (MSVC, C++23), CMake ≥ 3.20,
OpenSSL, Node.js ≥ 22.18, WebView2 Runtime. Qt is only needed for `arnday_gui`
(`-DARNDAY_BUILD_QT_GUI=OFF` skips it).

**ARN Core is required as a sibling checkout** at `../arn-core` (or an installed
`arn_core 0.1.0` package, or `-DARNDAY_ARN_CORE_DIR=...`). ARNday needs ARN Core
changes that are **not on `main`** of `ARN-Forge/arn-core`: use the branch
**`wip/arnday-core-changes`** (it contains the new headers such as `error.hpp`,
`persistence/conversation_store.hpp`, `provider/chat_model_provider.hpp`,
`tool/tool_permissions.hpp`, merged with the current `origin/main`).
`git clone -b wip/arnday-core-changes https://github.com/ARN-Forge/arn-core.git ../arn-core`.
It is a work-in-progress snapshot that was not reviewed as a whole; report any
failure in it rather than patching around it silently.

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

Linux build (M6): see `docs/shell.md` → "Linux (M6)" for packages and
commands (`-DARNDAY_BUILD_SHELL=ON -DARNDAY_BUILD_QT_GUI=OFF`, tests under
`xvfb-run`).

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
* Commits and pushes: only when the owner asks. Report what you changed.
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
