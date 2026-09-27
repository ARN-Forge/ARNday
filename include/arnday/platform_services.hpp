// SPDX-License-Identifier: MIT
//
// platform_services.hpp — abstract, OS-dependent configuration paths and small
// utilities. The application code consumes this interface; concrete per-OS
// implementations live in src/platform/.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <arn/core/provider/model_provider.hpp>

namespace arnday {

/// Strongly-typed enumeration of selectable AI providers ARNday can use.
/// Production entries (gemini/deepseek/openrouter) require a real secret;
/// `mock` is the offline deterministic development/test provider.
enum class ProviderId {
    mock,
    gemini,
    deepseek,
    openrouter,
};

/// Returns the canonical ARNday secret identifier for a provider's API key.
/// Stable across versions; safe to write into settings.json.
/// Returns an empty string for ProviderId::mock (no secret required).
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

/// Convert between the ARNday-facing ProviderId enum and the persisted string
/// used in settings.json. `provider_id_to_string` returns a stable lower-case
/// identifier ("mock", "gemini", "deepseek", "openrouter"); `provider_id_from_string`
/// returns ProviderId::mock for an unknown name (deliberate fallback for the
/// default ARNday-offline case so the GUI stays usable with a corrupt or older
/// settings file).
[[nodiscard]] std::string_view provider_id_to_string(ProviderId p) noexcept;
[[nodiscard]] ProviderId       provider_id_from_string(std::string_view s) noexcept;

/// Translate an ARNday ProviderId into the corresponding ARN Core
/// ProviderType. `ProviderId::mock` returns ProviderType::custom (used to mark
/// a non-built-in provider; the ARN Core factory is bypassed and the mock
/// provider is injected instead). Unknown input is treated as ProviderId::mock.
[[nodiscard]] arn::core::ProviderType to_core_provider_type(ProviderId p) noexcept;

/// True iff the provider requires an API key from the user. The mock provider
/// does not.
[[nodiscard]] bool provider_requires_api_key(ProviderId p) noexcept;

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
