// SPDX-License-Identifier: MIT
//
// platform_services.hpp — abstract, OS-dependent configuration paths and small
// utilities. The application code consumes this interface; concrete per-OS
// implementations live in src/platform/.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace arnday {

/// Strongly-typed enumeration of provider identifiers whose credentials the
/// secret store may persist. Used as a stable mapping from "selectable
/// provider in the UI" to "secret reference identifier".
enum class ProviderId {
    gemini,
    deepseek,
    openrouter,
};

/// Returns the canonical ARNday secret identifier for a provider's API key.
/// Stable across versions; safe to write into settings.json.
[[nodiscard]] std::string secret_id_for(ProviderId provider);

/// Parses a secret identifier back into a ProviderId. Returns std::nullopt-equivalent
/// (false from `try_provider_from_secret_id`) for unknown identifiers.
struct ParsedSecretId {
    bool recognized{false};
    ProviderId provider{ProviderId::gemini};
};

/// Returns ParsedSecretId describing the provider whose API key the secret id
/// refers to. `recognized == false` means the id is not an ARNday provider key
/// reference (it may be a test or user-defined identifier).
[[nodiscard]] ParsedSecretId try_provider_from_secret_id(std::string_view id) noexcept;

/// Cross-platform per-user configuration directory for ARNday.
///   Windows : %APPDATA%\ARNday     (created on demand)
///   Linux   : ${XDG_CONFIG_HOME:-~/.config}/arnday
///   macOS   : ~/Library/Application Support/ARNday
///
/// The directory is created if it does not exist. Returns an empty path if the
/// platform location cannot be resolved (which is also reported by
/// `last_error()`).
class PlatformServices {
public:
    PlatformServices();

    /// Returns the per-user configuration directory (no trailing separator).
    [[nodiscard]] const std::filesystem::path& config_dir() const noexcept { return config_dir_; }

    /// Returns the canonical location of settings.json (does not check existence).
    [[nodiscard]] std::filesystem::path settings_file() const;

    /// A short human-readable description of the platform (e.g. "Windows",
    /// "Linux", "macOS", "Unknown").
    [[nodiscard]] std::string_view platform_name() const noexcept;

    /// Most recent initialization / lookup error; empty when none.
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

private:
    std::filesystem::path config_dir_;
    std::string platform_name_;
    std::string last_error_;
};

} // namespace arnday
