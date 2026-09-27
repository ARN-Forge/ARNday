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
    /// Bumped to 2 in Slice 4 because the schema grew new fields and the
    /// load path now accepts both legacy and current shapes.
    int version{2};

    /// Selected AI provider as a stable lower-case string:
    ///   "mock" | "gemini" | "deepseek" | "openrouter"
    /// Stored as a string (not an enum integer) so settings.json remains
    /// human-readable and stable across enum reorderings. Defaults to
    /// "mock" so the GUI launches offline-capable on first run.
    std::string selected_provider{"mock"};

    /// Selected model identifier within the active provider. Empty means
    /// "use the provider's preferred_model() at configure time". Persisted
    /// in plain settings because model names are not secrets.
    std::string selected_model;

    /// Reference to the secure secret store for the active provider's key.
    /// Empty means "no key reference stored"; the engine then reports a
    /// ProviderConfiguration Error on startup.
    std::string active_secret_id;

    /// UI preferences.
    SettingsUi ui;

    /// Runtime-only load metadata. True when a v1 document was converted to
    /// the v2 shape and should be rewritten once by the application.
    bool migrated_from_legacy{false};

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
