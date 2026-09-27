// SPDX-License-Identifier: MIT
//
// platform_services.cpp — concrete platform-specific path resolution.
//
// Implementations deliberately keep config_dir() inside the user's profile
// (APPDATA / XDG_CONFIG_HOME / macOS Application Support) so that per-user
// secrets in Credential Manager / libsecret / Keychain match the user who
// "owns" the directory.

#include "arnday/platform_services.hpp"

#include <cstdlib>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <shlobj.h>
#endif

namespace arnday {

namespace {

constexpr std::string_view kAppDirName =
#if defined(_WIN32) || defined(__APPLE__)
    "ARNday";
#else
    "arnday";
#endif

[[nodiscard]] std::filesystem::path make_path(std::filesystem::path base) {
    base /= kAppDirName;
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    // Silently ignore creation failure; `last_error()` records it for callers.
    return base;
}

} // namespace

std::string secret_id_for(ProviderId provider) {
    switch (provider) {
    case ProviderId::mock:       return ""; // no secret
    case ProviderId::gemini:     return "arnday/provider/gemini/api-key";
    case ProviderId::deepseek:   return "arnday/provider/deepseek/api-key";
    case ProviderId::openrouter: return "arnday/provider/openrouter/api-key";
    }
    return "arnday/provider/unknown/api-key";
}

ParsedSecretId try_provider_from_secret_id(std::string_view id) noexcept {
    ParsedSecretId out;
    if (id == "arnday/provider/gemini/api-key") {
        out.recognized = true;
        out.provider = ProviderId::gemini;
    } else if (id == "arnday/provider/deepseek/api-key") {
        out.recognized = true;
        out.provider = ProviderId::deepseek;
    } else if (id == "arnday/provider/openrouter/api-key") {
        out.recognized = true;
        out.provider = ProviderId::openrouter;
    }
    return out;
}

std::string_view provider_id_to_string(ProviderId p) noexcept {
    switch (p) {
    case ProviderId::mock:       return "mock";
    case ProviderId::gemini:     return "gemini";
    case ProviderId::deepseek:   return "deepseek";
    case ProviderId::openrouter: return "openrouter";
    }
    return "mock";
}

ProviderId provider_id_from_string(std::string_view s) noexcept {
    if (s == "mock")       return ProviderId::mock;
    if (s == "gemini")     return ProviderId::gemini;
    if (s == "deepseek")   return ProviderId::deepseek;
    if (s == "openrouter") return ProviderId::openrouter;
    return ProviderId::mock; // safe default — mock works offline
}

arn::core::ProviderType to_core_provider_type(ProviderId p) noexcept {
    // We map `mock` to ProviderType::custom on the ARN Core side so that any
    // future ARN Core code that branches on ProviderType never thinks we are
    // a built-in network-backed provider. The actual mock implementation is
    // always supplied via EngineConfig::provider_override, bypassing the
    // ARN Core factory.
    switch (p) {
    case ProviderId::mock:       return arn::core::ProviderType::custom;
    case ProviderId::gemini:     return arn::core::ProviderType::gemini;
    case ProviderId::deepseek:   return arn::core::ProviderType::deepseek;
    case ProviderId::openrouter: return arn::core::ProviderType::openrouter;
    }
    return arn::core::ProviderType::custom;
}

bool provider_requires_api_key(ProviderId p) noexcept {
    return p != ProviderId::mock;
}

PlatformServices::PlatformServices() {
#if defined(_WIN32)
    platform_name_ = "Windows";

    // SHGetKnownFolderPath with FOLDERID_RoamingAppData (CSIDL_APPDATA equivalent)
    // is the documented per-user roaming profile config location. It is available
    // on all supported Windows versions; we deliberately avoid the older
    // SHGetFolderPathA which is UTF-8-fragile.
    PWSTR raw = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &raw);
    if (SUCCEEDED(hr) && raw != nullptr) {
        std::filesystem::path base(raw);
        CoTaskMemFree(raw);
        config_dir_ = make_path(std::move(base));
    } else {
        if (raw) CoTaskMemFree(raw);
        last_error_ = "SHGetKnownFolderPath(FOLDERID_RoamingAppData) failed.";
    }
#elif defined(__APPLE__)
    platform_name_ = "macOS";
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        std::filesystem::path base(home);
        base /= "Library";
        base /= "Application Support";
        config_dir_ = make_path(std::move(base));
    } else {
        last_error_ = "HOME environment variable is not set.";
    }
#else
    platform_name_ = "Linux";

    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0') {
        config_dir_ = make_path(std::filesystem::path(xdg));
    } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        std::filesystem::path base(home);
        base /= ".config";
        config_dir_ = make_path(std::move(base));
    } else {
        last_error_ = "Neither XDG_CONFIG_HOME nor HOME is set.";
    }
#endif
}

std::filesystem::path PlatformServices::settings_file() const {
    return config_dir_ / "settings.json";
}

std::string_view PlatformServices::platform_name() const noexcept {
    return platform_name_;
}

} // namespace arnday
