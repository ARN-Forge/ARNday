// SPDX-License-Identifier: MIT
//
// version.hpp — ARNday application version identity.

#pragma once

#include <string_view>

namespace arnday {

/// Major version number of the ARNday application.
inline constexpr int version_major = 0;
/// Minor version number of the ARNday application.
inline constexpr int version_minor = 1;
/// Patch version number of the ARNday application.
inline constexpr int version_patch = 0;

/// SemVer version string for the ARNday application (e.g. "0.1.0").
inline constexpr std::string_view version_string = "0.1.0";

/// Returns the ARNday version string (e.g. "0.1.0").
[[nodiscard]] constexpr std::string_view version() noexcept {
    return version_string;
}

} // namespace arnday
