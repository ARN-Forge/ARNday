// SPDX-License-Identifier: MIT
//
// settings.hpp — minimal, versioned, JSON-backed settings.
//
// Design rules (enforced by code, not just convention):
//   * `secret_id` is a non-secret reference (e.g. "arnday/provider/gemini/api-key").
//   * `api_key` is intentionally NOT a field. There is no in-memory cell
//     shaped like an API key inside Settings.
//   * The serialized form must never contain plaintext API keys. The
//     serialization layer scrubs any accidental "api_key" key defensively.
//   * Writes go through a temp-file + atomic rename, so a crash mid-write
//     cannot corrupt the existing settings.json.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace arnday {

enum class SettingsTheme {
    system,
    light,
    dark,
};

[[nodiscard]] std::string_view to_string(SettingsTheme t) noexcept;
[[nodiscard]] std::optional<SettingsTheme> parse_theme(std::string_view s) noexcept;

struct SettingsUi {
    SettingsTheme theme{SettingsTheme::system};
};

struct Settings {
    /// Settings schema version. Bumped on incompatible changes.
    int version{1};

    /// Logical provider chosen by the user. Not a secret.
    /// Empty string means "not configured yet".
    std::string provider;

    /// Selected model identifier within that provider. Empty if unset.
    std::string model;

    /// Reference into the secure secret store for the active provider's key.
    /// Empty string means "no key reference stored"; the key may still come
    /// from an environment variable at runtime.
    std::string secret_id;

    /// UI preferences.
    SettingsUi ui;

    /// Returns a fresh Settings containing default values.
    [[nodiscard]] static Settings defaults() noexcept;

    /// Loads settings from the given JSON file. If the file does not exist,
    /// returns `defaults()`. Invalid JSON or wrong schema version is treated
    /// as missing and reported via `out_error`.
    ///
    /// Backed by nlohmann::json — transitively available through arn::core
    /// (which exposes nlohmann::json as PUBLIC).
    [[nodiscard]] static Settings load(const std::filesystem::path& path,
                                       std::string* out_error = nullptr);
};

/// Atomically writes settings to `path`. Writes to "<path>.tmp" first, then
/// renames atomically via std::filesystem::rename. Returns true on success.
[[nodiscard]] bool save(const Settings& s,
                        const std::filesystem::path& path,
                        std::string* out_error = nullptr);

} // namespace arnday
