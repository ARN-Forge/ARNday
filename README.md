# ARNday

[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.wikipedia.org/wiki/C%2B%2B23)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![Status: Phase 1 / Slice 1](https://img.shields.io/badge/Status-Phase%201%20%2F%20Slice%201-orange.svg)]()

**ARNday** is an evolving native C++23 personal AI assistant. It is built on
top of **[ARN Core](https://github.com/ARN-Forge/arn-core)** (`arn::core`), a
headless, reusable C++23 orchestration framework.

> **This repository is under active early-stage development.**
> The architecture and roadmap are tracked in [`docs/architecture.md`](docs/architecture.md).

---

## Current status — Phase 1 / Slice 1

This slice establishes the foundation only:

- Independent C++23 project with its own version (`ARNday 0.1.0`).
- Consumes `arn::core` (currently `0.1.0`) as an external dependency.
- Prints the dual-version banner at startup.
- Resolves a per-user config directory on Windows / Linux / macOS.
- Persists a minimal, versioned, JSON-backed `Settings` file (`settings.json`)
  with atomic temp-file + rename writes.
- Provides an OS-backed secret store abstraction (`arnday::ISecretStore`).
- Uses **Windows Credential Manager** (DPAPI-encrypted under the user's
  profile) as the Windows backend. Linux/macOS backends are intentionally
  unimplemented; the stub returns `Unsupported` rather than falling back to
  plaintext.
- Offline unit tests for the version banner, settings persistence, and secret
  store round-trip / delete / has_secret.

**Not in this slice**: UI, Qt, chat loop, `AgentSession`, providers, tools,
voice, memory, system-tray.

---

## Building on Windows (MSVC)

```cmd
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The build will pick up the local ARN Core checkout at `../arn-core`
(`add_subdirectory`) if no installed `arn_core` package is found. ARN Core
itself is never modified.

## Running

```cmd
build\Release\arnday.exe
```

Expected output (paths and platform vary):

```text
ARNday 0.1.0
ARN Core 0.1.0
Platform: Windows
Config:   C:\Users\<you>\AppData\Roaming\ARNday
Settings: C:\Users\<you>\AppData\Roaming\ARNday\settings.json
Secret storage: Windows Credential Manager
```

The banner never prints API keys, encrypted secret blobs, or credential
contents.

---

## Repository layout

```
arnday/
├── CMakeLists.txt
├── LICENSE
├── README.md
├── cmake/                       (reserved; future exports)
├── include/arnday/              public headers
│   ├── version.hpp
│   ├── platform_services.hpp
│   ├── settings.hpp
│   └── secret_store.hpp
├── src/
│   ├── app/main.cpp             executable entry point
│   ├── version.cpp
│   ├── settings/settings.cpp
│   └── platform/
│       ├── platform_services.cpp
│       ├── windows/secret_store_windows.cpp
│       └── stub/secret_store_stub.cpp
└── tests/
    ├── version_test.cpp
    ├── settings_test.cpp
    └── secret_store_test.cpp
```

---

## Security model (slice 1)

| Concern | How ARNday handles it |
|---|---|
| API key storage | Routed to the OS-backed secret store via `store_secret(id, value)`. ARNday itself never writes a key to disk in plaintext. |
| API key in `settings.json` | Schema deliberately has no `api_key` field. Load/save scrubs any top-level `api_key` value the user may add by hand. |
| API key in process memory | Exists only inside the `std::string` returned by `load_secret()` and the local copy in the call site; cleared via `clear_secret_value()` as soon as the value is no longer needed. |
| API key in logs / crash dumps | ARNday never prints secret values. Tests use obviously fake dummies (`CANARY-DUMMY-MUST-NEVER-APPEAR-IN-DISK-FILE`, `DUMMY-NOT-A-REAL-KEY-…`) and assert the canary never reaches disk. |
| Encryption | We do not invent, derive, or hard-code a key. Windows encryption is delegated to DPAPI (via Credential Manager). Linux/macOS backends will delegate to libsecret / Keychain respectively. |
| Unsupported platform | The stub returns `Unsupported`. ARNday will refuse to ask the user for a key on those platforms rather than silently downgrade security. |

---

## Roadmap (high-level)

The full phase roadmap is tracked in [`docs/architecture.md`](docs/architecture.md).
Roughly:

1. **Phase 1 — Minimal text assistant.** Slice 1 (this slice) bootstraps the
   project. Slice 2 wires `AgentSession`. Slice 3+ add UI.
2. **Phase 2 — Settings + provider management.**
3. **Phase 3 — Basic safe desktop tools.**
4. **Phase 4 — Voice.**
5. **Phase 5 — Persistent memory.**
6. **Phase 6+ — Deeper desktop integration.**

---

## License

MIT. See [`LICENSE`](LICENSE).
