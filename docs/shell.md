# ARNday shell (M2 + M3 + M6): C++23 + WebView2 / WebKitGTK + TypeScript

`arnday_shell` is the new ARNday window: a native C++23 executable that hosts
the TypeScript frontend in Microsoft Edge WebView2 (Windows) or WebKitGTK
(Linux, M6) and drives the existing
backend (`AssistantEngine`) through **ShellBridge v1**. It does not use Qt.
The Qt GUI (`arnday_gui`) is unchanged and still builds.

M3 turned the M2 page into the desktop UI: Chat and Settings views, streaming
with safe Markdown, Stop, New chat, confirmation cards, a conversation
snapshot that survives page reloads and renderer crashes, and write-only API
key entry.

The platform seam is `arnday::shell::IWebShell`
(`include/arnday/shell/web_shell.hpp`): WebView2 on Windows, GTK 4 +
WebKitGTK 6.0 on Linux (see [Linux (M6)](#linux-m6-gtk-4--webkitgtk-60)).
macOS has no shell yet.

## Layout

```
include/arnday/shell/   protocol.hpp      ShellBridge v1: envelope, commands, validation, events, SecretText
                        shell_bridge.hpp  platform-neutral bridge: commands -> AssistantEngine, events -> JSON
                        transcript.hpp    display transcript = source of conversation.snapshot (M3)
                        web_shell.hpp     IWebShell (native window + web view seam)
src/shell/              protocol.cpp, shell_bridge.cpp, transcript.cpp  (library arnday_shellbridge, no WebView2/Qt)
src/shell/windows/      webview2_shell.*  IWebShell on WebView2
                        shell_app.*       one window + one bridge + one engine (shared with the e2e test)
                        main.cpp          arnday_shell.exe
src/shell/linux/        webkitgtk_shell.* IWebShell on GTK 4 + WebKitGTK 6.0 (M6)
                        shell_app.*       one window + one bridge + one engine (shared with the e2e test)
                        main.cpp          arnday_shell (Linux)
src/platform/linux/     secret_store_libsecret.cpp  Secret Service backend of ISecretStore (M6)
shell/frontend/         TypeScript frontend (npm project)
  src/                  protocol.ts     envelope + inbound validation (incl. snapshot items)
                        transport.ts    WebView2 / WebKitGTK / in-page mock transport
                        shellbridge.ts  request/response, events, seq (stale + gap detection)
                        state.ts        turn state machine
                        conversation.ts ConversationStore (live events + snapshot restore)
                        assistant.ts    AssistantController (commands, connect/reconnect, resync)
                        markdown.ts     safe Markdown (marked as lexer only, DOM builder)
                        dom.ts chat.ts settings.ts app.ts main.ts   views
                        mock-backend.ts (dev/test only), selftest.ts (e2e only)
  public/               index.html, styles.css (ARNday design system, shipped)
  selftest/             selftest.html (e2e only, never shipped)
  tests/                node --test suites (happy-dom for the DOM tests)
cmake/ArndayWebView2.cmake   explicit WebView2 SDK dependency
tests/shell_protocol_test.cpp, shell_bridge_test.cpp, shell_transcript_test.cpp, shell_e2e_main.cpp
tests/shell_e2e_linux.cpp, webkitgtk_shell_test.cpp, run_with_test_keyring.sh   (Linux, M6)
```

## Building

The steps below are for Windows; Linux is under
[Linux (M6)](#linux-m6-gtk-4--webkitgtk-60).

Requirements: Visual Studio 2022+/2026 (MSVC, C++23), CMake ≥ 3.20, OpenSSL (as
for ARN Core), Node.js ≥ 22.18 for the frontend, and the **WebView2 Runtime**
at run time (part of Windows 11 / current Windows 10; the shell shows an error
if it is missing and never installs it).

1. Frontend (once, and after frontend changes):

   ```bat
   cd shell\frontend
   npm ci
   npm run check        :: typecheck + tests + build -> dist\ and dist-selftest\
   npm run build:dev    :: optional: dist-dev\ with the in-page mock backend (browser development)
   ```

   Runtime dependency: `marked` 18.1.3 (MIT, no dependencies; used only as a
   lexer). Dev dependencies: `typescript`, `esbuild`, `happy-dom` (tests). All
   versions are pinned exactly. The build fails if the production bundle
   contains the mock backend or any HTML-string / eval sink.

2. Configure — the shell is **off by default**; turn it on and provide the
   WebView2 SDK (headers + static loader only) in one of two ways:

   ```bat
   :: a) download the pinned SDK 1.0.4258.31 from nuget.org (SHA-256 verified, ~10 MB)
   cmake -S . -B build -DARNDAY_BUILD_SHELL=ON -DARNDAY_FETCH_WEBVIEW2_SDK=ON

   :: b) use an already extracted Microsoft.Web.WebView2 package
   cmake -S . -B build -DARNDAY_BUILD_SHELL=ON -DARNDAY_WEBVIEW2_SDK_DIR=C:\path\to\microsoft.web.webview2

   :: without Qt (the shell does not need it):
   cmake -S . -B build -DARNDAY_BUILD_SHELL=ON -DARNDAY_FETCH_WEBVIEW2_SDK=ON -DARNDAY_BUILD_QT_GUI=OFF
   ```

3. Build and test:

   ```bat
   cmake --build build --config Release
   ctest --test-dir build -C Release --output-on-failure
   build\Release\arnday_shell.exe [--devtools] [--log shell.jsonl]
   ```

Soak / performance run (test only): `set ARNDAY_E2E_SOAK=300` before running
`build\shell_e2e\Release\arnday_shell_e2e_test.exe` — 300 streamed Markdown
turns, a real reload in the middle, 2×300 view switches, New chat; the report
prints turn latency, deltas/s, restore time, JS heap and DOM sizes.

The build copies `shell/frontend/dist` to `<exe dir>\frontend`. The e2e test
(`arnday_shell_e2e`) gets its own output folder (`build\shell_e2e\<config>`)
because its copy also contains the self-test page.

## Runtime

* Settings: the same `settings.json` as the Qt GUI (provider, model, the id of
  the last saved key — never a key).
* API keys (M3): entered in **Settings → API key**, written to the same OS
  secret store the Qt GUI uses (Windows Credential Manager). The page can set
  or remove a key but never read one: it only sees `api_key_configured`.
* Web view profile: `%LOCALAPPDATA%\ARNday\WebView2`.
* Origin: `https://shell.arnday.example` (virtual host mapped to the frontend
  folder; a `.local` name would cost ~2 s per start because of mDNS).
* One engine per process; the Qt GUI is a separate process with its own engine.
* The conversation shown in the window lives as long as the process (M3 adds
  no history persistence). A page reload or renderer crash loses nothing.

## Linux (M6): GTK 4 + WebKitGTK 6.0

The same frontend, ShellBridge and engine as on Windows; only the window and
web view (`src/shell/linux/webkitgtk_shell.*`) and the secret store
(`src/platform/linux/secret_store_libsecret.cpp`) are Linux-specific.

### Why GTK 4 + WebKitGTK 6.0

WebKitGTK 6.0 is the current API (GTK 3 + WebKitGTK 4.1 is the legacy one)
and the one distributions keep updating. It also gives a per-view
`WebKitNetworkSession`, which keeps the profile and cache in ARNday's own
folders. Tested with WebKitGTK 2.52.6 and GTK 4.14.5 (Ubuntu 24.04).

### Building and testing

```sh
# Debian / Ubuntu 24.04
sudo apt install build-essential cmake ninja-build pkg-config libssl-dev \
                 libwebkitgtk-6.0-dev libgtk-4-dev libsecret-1-dev
# for the tests: a virtual display and a throwaway keyring
sudo apt install xvfb dbus gnome-keyring

cd shell/frontend && npm ci && npm run check && cd ../..
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DARNDAY_BUILD_SHELL=ON -DARNDAY_BUILD_QT_GUI=OFF
cmake --build build
ctest --test-dir build --output-on-failure
./build/arnday_shell [--devtools] [--log shell.jsonl]
```

* Tested with GCC 13.3. Clang 18 cannot build ARN Core with libstdc++ 13
  (`std::expected` is not available to it); the Linux-specific files compile
  cleanly with both under `-Wall -Wextra -Wpedantic`.
* Needs the `wip/arnday-core-changes` branch of ARN Core (or a later `main`):
  `main` at `af15723` lacks headers ARNday uses.
* The tests that need a display (`arnday_webkitgtk_shell`, `arnday_shell_e2e`)
  run under `xvfb-run` automatically when it is installed; without a display
  they report SKIPPED (exit code 77).
* The frontend is copied next to the executables in a post-build step, which
  runs only when that executable is linked again. After a frontend-only change,
  delete the executable (or touch a C++ source) before building.
* `ARNDAY_USE_LIBSECRET=OFF` builds the stub secret store instead (every call
  `Unsupported`, keys cannot be saved).

Soak run: `ARNDAY_E2E_SOAK=200 xvfb-run -a build/shell_e2e/arnday_shell_e2e_test`.

### Runtime on Linux

* Origin: `arnday://shell.arnday.example`. A custom URI scheme serves files
  from the `frontend` folder only (no `..`, no symlinks out of it, no
  backslashes or NUL, GET only), with `X-Content-Type-Options: nosniff`,
  `Cache-Control: no-store` and `Referrer-Policy: no-referrer`. The scheme is
  registered as secure, so the page is a secure context and `script-src 'self'`
  in the shipped CSP works unchanged.
* Page → host: `window.webkit.messageHandlers.arnday.postMessage(object)`;
  the host reads it as JSON (`jsc_value_to_json`) and passes it with the
  page's URI to ShellBridge, which checks the origin as on Windows.
* Host → page: the host calls a fixed function with the JSON **as an
  argument** (never pasted into script text), which dispatches the parsed
  value as the `arnday-host-message` window event.
  `WebKitGtkTransport` (`transport.ts`) listens for it; the page picks
  WebView2, then WebKitGTK, and outside both the mock (dev bundle only).
* Navigation: only the shell origin; new windows, foreign frames and
  top-level navigations are refused (counted as blocked navigations),
  downloads cancelled, permission requests (camera, location, notifications,
  ...) denied, file choosers, script dialogs, fullscreen and the context menu
  (except with `--devtools`) refused. No clipboard access from script, no
  file URL access, no WebRTC, media stream or EME.
* Web process crash: the page is reloaded and the bridge restores it from the
  conversation snapshot, as on Windows (checked by hand under xvfb: the web
  process killed with SIGKILL after a chat turn, the page came back with the
  conversation; not part of the automated tests).
* Closing: the window, SIGTERM and SIGINT all take the same path (backend
  stopped first, then the view). WebKit's helper processes (network process,
  web process in its bubblewrap sandbox) are gone about 80–170 ms after the
  window closes; the e2e test checks that none are left.
* Paths (XDG; the folder name is lowercase `arnday`, as `PlatformServices`
  already used before M6):
  * settings: `${XDG_CONFIG_HOME:-~/.config}/arnday/settings.json` (shared
    with the Qt GUI),
  * web view data: `${XDG_DATA_HOME:-~/.local/share}/arnday/webkitgtk`,
  * web view cache: `${XDG_CACHE_HOME:-~/.cache}/arnday/webkitgtk`,
  * both created with mode 0700. Persistent HTTP credential storage is off.
* API keys: the freedesktop Secret Service through libsecret (GNOME Keyring,
  KWallet's Secret Service, KeePassXC, ...). One item per secret id in the
  default collection, under the schema `org.arnforge.ARNday.Secret` with the
  attribute `arnday-id`. An empty value deletes the item. Without a session
  bus, or with no service for `org.freedesktop.secrets`, every call reports
  `Unsupported` and the page shows that the key cannot be saved; there is no
  plaintext fallback. A locked keyring is unlocked by the Secret Service's own
  prompt.

### Tests on Linux

* `arnday_webkitgtk_shell`: path resolution and origin checks without a
  display; under xvfb a real window checks origin, secure context, CSP with
  the custom scheme, byte-identical echo of a tricky string, refused traversal
  and symlink resources, refused window.open / foreign iframe / top-level
  navigation, reload, `wake()` from another thread (2000 calls coalesce into
  a few pumps on the UI thread) and a clean close from another thread; then
  the real production `dist/` page sends `app.ready` over WebKitGTK.
* `arnday_secret_store_libsecret`: a fake key round-trips through a
  throwaway gnome-keyring in a private D-Bus session and a temporary HOME
  (`tests/run_with_test_keyring.sh`; never the user's keyring), plus replace,
  empty value, non-ASCII id and value, and no value in `last_error()`.
* `arnday_secret_store_no_bus`: with no reachable session bus every write
  reports `Unsupported`.
* `arnday_shell_e2e`: the Windows e2e scenario unchanged (real app UI, real
  ShellBridge and engine, scripted model, reload mid-confirmation, Settings,
  write-only API key, protocol rejections, clean exit, no leftover helper
  processes).

### Known differences from Windows

* `sessionStorage` written right before a navigation can be lost under load:
  WebKit may start the next page in a new web process. The app does not use
  web storage; the e2e self-test passes its state in the URL fragment instead.
* `performance.memory` does not exist in WebKit, so the soak report shows the
  JS heap as -1.
* Startup under xvfb in a container: window ~110 ms, page loaded ~470 ms,
  `app.ready` ~440 ms after process start.

## ShellBridge v1 in one page

Envelope (both directions): `{protocol_version: 1, message_id, type, payload}`.
Backend messages may add `in_reply_to` and always carry `seq` (M3). Limits:
64 KiB per inbound message, JSON depth 8, prompt 32 KiB, API key 1 KiB;
`message_id` = `[A-Za-z0-9_.:-]{1,64}`. All M3 changes are additive — the
protocol version stays 1.

| Frontend → backend | payload |
|---|---|
| `app.ready` | `{}` |
| `assistant.submit` | `{text}` |
| `assistant.cancel` | `{turn_id?}` |
| `confirmation.respond` | `{confirmation_id, turn_id, approved}` |
| `conversation.new` | `{}` |
| `conversation.sync` (M3) | `{}` → a `conversation.snapshot` |
| `settings.get` | `{}` |
| `settings.update` | `{selected_provider?, selected_model?}` |
| `secrets.set_api_key` (M3) | `{provider, api_key}` — write-only |
| `secrets.clear_api_key` (M3) | `{provider}` |

Every command gets exactly one `command.result` `{ok: true, ...}` or
`{ok: false, error: {code, message}}` (codes: `too_large`, `too_deep`,
`malformed_json`, `not_an_object`, `bad_envelope`, `unsupported_version`,
`bad_message_id`, `unknown_type`, `invalid_payload`, `duplicate_message`,
`engine_not_ready`, `busy`, `unknown_turn`, `not_pending`, `turn_mismatch`,
`unknown_provider`, `settings_save_failed`; M3: `invalid_api_key`,
`key_not_required`, `secret_store_unsupported`, `secret_store_failed`).
Messages from a foreign origin get no reply at all.

| Backend → frontend | payload (turn-scoped ones carry `turn_id`) |
|---|---|
| `app.initialized` | version, app/core versions, engine status, settings, limits, active turn, `conversation_id` |
| `engine.status` | `{state: starting\|ready\|unavailable\|error, ready, provider?, model?, models?, error?}` |
| `assistant.started` | `{turn_id, request_id}` |
| `assistant.progress` | `{turn_id\|null, text}` |
| `assistant.message_delta` | `{turn_id, text}` |
| `assistant.message_completed` | `{turn_id, text}` |
| `assistant.error` | `{turn_id, code, message, retryable, stage, http_status?, provider?}` — never ends a turn |
| `assistant.done` | `{turn_id, status: completed\|cancelled\|failed}` — the only event that ends a turn |
| `tool.started` / `tool.finished` | `{turn_id, call_id, name}` / `+ status, error?` |
| `confirmation.requested` | `{turn_id, confirmation_id, call_id, tool_name, summary, changes_state, preview}` |
| `confirmation.resolved` | `{turn_id, confirmation_id, tool_name, outcome: approved\|rejected\|timeout\|canceled}` |
| `conversation.updated` | `{reason: reset\|turn_completed\|turn_rolled_back\|restored\|restore_failed, context_turn_ids?, ...}` |
| `conversation.snapshot` (M3) | see below |
| `conversation.notice` (M3) | `{notice: restored\|restore_failed\|engine_changed, text}` |
| `settings.updated` | settings snapshot (booleans about keys, never keys) |

### Conversation snapshot and synchronisation (M3)

ARN Core's history is the model's *context* (no timestamps; cancelled/failed
turns rolled back; oldest turns trimmed). What the user sees is kept by the
bridge in a bounded **display transcript** (`transcript.hpp`, ≤ 1000 items /
≈ 4 MiB, oldest whole turns dropped first, never the running turn):

```
conversation.snapshot {
  reason: ready | sync | reset, conversation_id, revision, truncated,
  items: [ user | assistant | tool | confirmation | error | notice ],
  active_turn: null | {turn_id, phase: thinking|responding|running_tool|waiting_confirmation|cancelling,
                       confirmation_id|null},
  context_turns: n | null, engine: {...}
}
```

Items carry real backend-observed timestamps (`created_at`, `finished_at`,
`resolved_at`, Unix ms). A user item's `in_context` comes from the engine's
`context_turns` (Ready/Done): ARN Core trims at the *start* of a request, so
it reflects what the history holds after the turn.

* The snapshot is sent after `app.ready`, after `conversation.new` and on
  `conversation.sync`.
* `seq` grows by exactly one per posted message. The page drops a message whose
  `seq` is not newer than the last (stale/replayed) and asks for
  `conversation.sync` when it sees a jump (lost or refused message).
* On a top-level navigation (reload, renderer-crash recovery) the host calls
  `ShellBridge::frontend_detached()`: nothing is posted until the new page's
  `app.ready`. **A running turn is not cancelled any more** (M2 cancelled it);
  the new page restores the turn, its streamed text and a pending confirmation
  from the snapshot and can still answer it.

### API keys (M3)

* `secrets.set_api_key` hands the key straight to `ISecretStore::store_secret`;
  the result is `{provider, api_key_configured: true}`. Nothing returns the key.
* The key exists in: the WebView2 message buffer and its UTF-8 copy (both
  wiped with `SecureZeroMemory` after dispatch), the parsed JSON document
  (wiped on every path), a move-only `SecretText` (wiped on destruction), the
  Windows store's temporary blob (wiped after `CredWriteW`). Known residue we
  cannot reach: nlohmann's lexer token buffer (freed, not wiped), the JS
  string in the page (garbage-collected; the field is cleared after saving,
  on provider change and when leaving Settings), and WebView2's own processes.
* Never in `settings.json`, logs, diagnostics, error messages, events, URLs or
  browser storage. Store errors are reported as codes with fixed messages
  (`last_error()` is never forwarded). An unsupported store is reported as
  such — never as a successful save.

## Frontend architecture (M3)

* `ConversationStore` mirrors the backend transcript; live events extend it,
  a snapshot replaces it. Views subscribe to fine-grained changes
  (`add`/`update`/`text`/`remove`/`reset`/`state`), so a streamed delta
  re-renders one message (at most once per frame), never the list.
* Turn state machine (`state.ts`): idle → sending → thinking ⇄ responding /
  running_tool / waiting_confirmation → (cancelling) → idle | error. Only
  `assistant.done` ends a turn; Stop ends in idle with outcome "cancelled",
  shown as *Stopped*, distinct from a failure.
* Markdown: `marked` lexer + allow-listed DOM builder; raw HTML shown as text;
  links not clickable (address shown; non-http(s)/mailto removed); no images.
* No `innerHTML`, `eval`, inline script or style; strict CSP; strict TS
  (`exactOptionalPropertyTypes`, `noUncheckedIndexedAccess`, no `any`).
* Connection: `app.ready` retried with back-off until the backend answers;
  "offline" after the retry budget; resync on seq gaps.

## Qt GUI and ShellBridge: shared logic (assessment, not refactored in M3)

`EngineBridge` (Qt) and `ShellBridge` both: normalise settings, build an
`EngineConfig` per provider, check the key, replace the engine while carrying
the conversation (`take_conversation` / `initial_conversation`), and map
engine events to UI state. That is ~150 duplicated lines. A shared
`EngineHost` (settings + key check + engine replacement + carried
conversation, no UI types) would remove it, but touching the Qt bridge is a
regression risk with no M3 benefit, so it is deliberately left for a later
stage with its own regression run.
