// SPDX-License-Identifier: MIT
//
// settings.cpp — minimal versioned JSON-backed Settings implementation.
//
// Implementation notes:
//   * JSON is loaded/saved with nlohmann::json. nlohmann::json is exposed as
//     PUBLIC by arn::core, so it is reachable through that link only.
//   * Any input JSON that contains a top-level "api_key" field is scrubbed:
//     the value is replaced with an explicit error marker. This is a
//     defensive fallback for users who hand-edit their settings and try to
//     store plaintext there — we refuse to round-trip it.
//   * Save serializes Settings to a deterministic layout and writes via
//     "<path>.tmp" + std::filesystem::rename, so an interrupted write cannot
//     corrupt the previous settings file.

#include "arnday/settings.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace arnday {

namespace {

constexpr const char* kForbiddenKey = "api_key";
constexpr const char* kForbiddenMarker = "[refused: see secret_store]";

using json = nlohmann::json;

void scrub_secrets(json& j) {
    if (!j.is_object()) return;
    auto it = j.find(kForbiddenKey);
    if (it != j.end()) {
        // Replace value, do not remove — keeps the schema self-documenting
        // and prevents users from thinking the field was accepted.
        (*it) = kForbiddenMarker;
    }
    for (auto& [_, child] : j.items()) {
        if (child.is_object() || child.is_array()) scrub_secrets(child);
    }
}

} // namespace

std::string_view to_string(SettingsTheme t) noexcept {
    switch (t) {
    case SettingsTheme::system: return "system";
    case SettingsTheme::light:  return "light";
    case SettingsTheme::dark:   return "dark";
    }
    return "system";
}

std::optional<SettingsTheme> parse_theme(std::string_view s) noexcept {
    if (s == "system") return SettingsTheme::system;
    if (s == "light")  return SettingsTheme::light;
    if (s == "dark")   return SettingsTheme::dark;
    return std::nullopt;
}

Settings Settings::defaults() noexcept {
    return Settings{};
}

Settings Settings::load(const std::filesystem::path& path, std::string* out_error) {
    if (out_error) out_error->clear();

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return defaults(); // first run
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (out_error) *out_error = "Could not open settings file for reading.";
        return defaults();
    }

    json j;
    try {
        in >> j;
    } catch (const std::exception& ex) {
        if (out_error) *out_error = std::string("Invalid JSON: ") + ex.what();
        return defaults();
    }

    if (!j.is_object()) {
        if (out_error) *out_error = "Settings root must be a JSON object.";
        return defaults();
    }

    // Defensive: refuse to read any embedded api_key into Settings.
    scrub_secrets(j);

    Settings s = defaults();
    int stored_version = 1;
    if (auto it = j.find("version"); it != j.end() && it->is_number_integer()) {
        stored_version = it->get<int>();
    }
    if (stored_version < 1 || stored_version > 2) {
        if (out_error) *out_error = "Unsupported settings schema version.";
        return defaults();
    }

    // Migration is based on which field is actually present. This preserves
    // an explicit v2 "mock" selection while still migrating v1's provider.
    if (stored_version >= 2) {
        if (auto it = j.find("selected_provider"); it != j.end() && it->is_string()) {
            s.selected_provider = it->get<std::string>();
        }
        if (auto it = j.find("selected_model"); it != j.end() && it->is_string()) {
            s.selected_model = it->get<std::string>();
        }
    } else {
        s.migrated_from_legacy = true;
        if (auto it = j.find("provider"); it != j.end() && it->is_string()) {
            s.selected_provider = it->get<std::string>();
        }
        if (auto it = j.find("model"); it != j.end() && it->is_string()) {
            s.selected_model = it->get<std::string>();
        }
        if (auto it = j.find("secret_id"); it != j.end() && it->is_string()) {
            s.active_secret_id = it->get<std::string>();
        }
    }
    s.version = 2;

    if (auto it = j.find("active_secret_id"); it != j.end() && it->is_string()) {
        s.active_secret_id = it->get<std::string>();
    }

    if (auto it = j.find("ui"); it != j.end() && it->is_object()) {
        const auto& ju = *it;
        if (auto tit = ju.find("theme"); tit != ju.end() && tit->is_string()) {
            if (auto t = parse_theme(tit->get<std::string>())) {
                s.ui.theme = *t;
            }
        }
    }

    return s;
}

bool save(const Settings& s, const std::filesystem::path& path, std::string* out_error) {
    if (out_error) out_error->clear();

    json j;
    j["version"]          = s.version;
    j["selected_provider"] = s.selected_provider;
    j["selected_model"]    = s.selected_model;
    j["active_secret_id"]  = s.active_secret_id;
    j["ui"]              = json::object();
    j["ui"]["theme"]     = std::string(to_string(s.ui.theme));

    // Belt-and-braces: scrub again before write.
    scrub_secrets(j);

    const std::filesystem::path tmp = path.string() + ".tmp";

    try {
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                if (out_error) *out_error = "Could not open temp file for writing.";
                return false;
            }
            out << j.dump(2) << '\n';
            if (!out) {
                if (out_error) *out_error = "Failed to flush settings tmp file.";
                return false;
            }
        }
#if defined(_WIN32)
        if (!MoveFileExW(tmp.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            if (out_error) {
                *out_error = "Atomic replace failed with Windows error "
                           + std::to_string(GetLastError()) + ".";
            }
            return false;
        }
#else
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            if (out_error) *out_error = "Atomic rename failed: " + ec.message();
            return false;
        }
#endif
        return true;
    } catch (const std::exception& ex) {
        if (out_error) *out_error = std::string("Settings save failed: ") + ex.what();
        return false;
    }
}

} // namespace arnday
