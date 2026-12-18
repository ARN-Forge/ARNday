# ARNday shell (M2 + M3): C++23 + WebView2 + TypeScript

`arnday_shell` is the new ARNday window: a native C++23 executable that hosts
the TypeScript frontend in Microsoft Edge WebView2 and drives the existing
backend (`AssistantEngine`) through **ShellBridge v1**. It does not use Qt.
The Qt GUI (`arnday_gui`) is unchanged and still builds.

M3 turned the M2 page into the desktop UI: Chat and Settings views, streaming
with safe Markdown, Stop, New chat, confirmation cards, a conversation
snapshot that survives page reloads and renderer crashes, and write-only API
key entry.

Windows only for now. The platform seam is `arnday::shell::IWebShell`
(`include/arnday/shell/web_shell.hpp`); a WebKitGTK implementation for Linux
is planned but **not implemented**.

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
shell/frontend/         TypeScript frontend (npm project)
  src/                  protocol.ts     envelope + inbound validation (incl. snapshot items)
                        transport.ts    WebView2 / in-page mock transport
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
```

## Building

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
