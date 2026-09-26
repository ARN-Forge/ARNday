// SPDX-License-Identifier: MIT
//
// secret_store.hpp — abstraction for OS-backed secret storage.
//
// Why this exists:
//   Plaintext API keys MUST NOT be stored on disk by ARNday. Instead, ARNday
//   hands a short identifier (e.g. "arnday/provider/gemini/api-key") to an
//   OS-backed secret store and lets the OS encrypt / decrypt / namespace the
//   value on behalf of the current user.
//
// Design contract:
//   * Identifiers are opaque to the store. The store treats them as
//     case-sensitive distinct keys and never inspects their format.
//   * Implementations never log the plaintext value.
//   * `load_secret` returns std::nullopt when the entry is absent — distinct
//     from a backend error (which is reported via `last_error()`).
//   * On platforms without an OS-backed backend, the implementation returns
//     `Result::Unsupported` instead of silently falling back to a plaintext
//     file.
//
// Security notes:
//   * The secret value briefly exists in the std::string returned by
//     load_secret(). Callers are responsible for clearing the string via
//     clear_secret_value() ASAP — see header.
//   * We never compare secrets by embedding them in logs or assertions.
//   * No encryption key is created, derived, or hard-coded by ARNday. The
//     only encryption that happens is done by the operating system.

#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace arnday {

/// Outcome of a secret-store operation. Returned by all methods so callers
/// can distinguish "the secret does not exist" from "the backend is
/// unavailable" from "the operation succeeded".
enum class SecretStoreStatus {
    Ok,
    NotFound,    // load_secret only: id was not present
    Unsupported, // backend is not available on this platform
    Error,       // backend failed; see last_error()
};

[[nodiscard]] const char* to_string(SecretStoreStatus s) noexcept;

/// Best-effort scrub of an std::string that held a secret value.
///
/// `memset` is unreliable for `std::string` on most modern standard libraries
/// because small-string optimization may keep the bytes on the stack and the
/// allocator's free-list may keep copies that we cannot reach. This helper
/// overwrites with zeros and resizes to zero to at least remove anything
/// reachable from this object. The OS may still hold copies in its secret
/// store; that is by design.
inline void clear_secret_value(std::string& s) noexcept {
    if (s.empty()) return;
    std::fill(s.begin(), s.end(), '\0');
    s.clear();
    s.shrink_to_fit();
}

/// Abstract secret store interface. Platform-specific implementations live in
/// src/platform/<os>/.
class ISecretStore {
public:
    virtual ~ISecretStore() = default;

    /// Stores (or replaces) a secret. `id` must be non-empty, `value` may be
    /// empty (which means "clear this entry"); whether empty-values are
    /// accepted depends on the backend's policy.
    [[nodiscard]] virtual SecretStoreStatus store_secret(std::string_view id,
                                                        std::string_view value) noexcept = 0;

    /// Loads the secret identified by `id`. Returns std::nullopt with
    /// status == NotFound if the entry does not exist.
    [[nodiscard]] virtual std::optional<std::string> load_secret(std::string_view id) noexcept = 0;

    /// Deletes the secret identified by `id`. NotFound is success here — it
    /// just means there was nothing to delete.
    [[nodiscard]] virtual SecretStoreStatus delete_secret(std::string_view id) noexcept = 0;

    /// Returns true if a secret with the given id exists.
    [[nodiscard]] virtual bool has_secret(std::string_view id) noexcept = 0;

    /// Short human-readable identifier for the backend, e.g.
    /// "Windows Credential Manager", "Stub". Used in the executable banner.
    [[nodiscard]] virtual std::string_view backend_name() const noexcept = 0;

    /// Most recent backend-side error, if any. Reset by any successful call.
    [[nodiscard]] virtual std::string last_error() const noexcept = 0;
};

/// Concrete factory: returns the OS-appropriate backend.
///
/// On Windows this is the Windows Credential Manager backend (DPAPI-backed).
/// On non-Windows platforms Phase 1 returns a stub backend whose every
/// operation reports `Unsupported`. This is deliberate: we never silently
/// fall back to plaintext storage.
[[nodiscard]] std::unique_ptr<ISecretStore> make_platform_secret_store();

} // namespace arnday
