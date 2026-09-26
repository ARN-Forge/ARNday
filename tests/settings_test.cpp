// SPDX-License-Identifier: MIT
//
// tests/settings_test.cpp — offline Settings tests.
//
// Strict rules followed here:
//   * Never use a real provider API key — these tests use obvious dummies.
//   * Never print the dummy values.
//   * Each test uses an isolated temp directory so parallel runs don't collide.
//   * All tests must pass on disk failure cleanup paths.

#include "arnday/settings.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

fs::path make_unique_temp_dir(const char* tag) {
    static std::mt19937_64 rng{ std::random_device{}() };
    std::ostringstream name;
    name << "arnday-settings-test-" << tag << "-"
        << std::hex << rng();
    const fs::path dir = fs::temp_directory_path() / name.str();
    fs::create_directories(dir);
    return dir;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool contains_case_sensitive(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// A canary token that must never appear anywhere on disk as part of test
// output. The Settings tests use this to assert that plaintext secrets never
// leak into a saved settings.json.
constexpr const char* kCanary = "CANARY-DUMMY-MUST-NEVER-APPEAR-IN-DISK-FILE";

} // namespace

int main() {
    try {
        // -----------------------------------------------------------------
        // 1. defaults() returns a versioned, empty Settings.
        // -----------------------------------------------------------------
        {
            auto s = arnday::Settings::defaults();
            check(s.version == 1, "default version is 1");
            check(s.provider.empty(), "default provider is empty");
            check(s.model.empty(), "default model is empty");
            check(s.secret_id.empty(), "default secret_id is empty");
            check(s.ui.theme == arnday::SettingsTheme::system,
                  "default theme is system");
        }

        // -----------------------------------------------------------------
        // 2. load() returns defaults when the file does not exist.
        // -----------------------------------------------------------------
        {
            const fs::path dir = make_unique_temp_dir("missing");
            const fs::path nonexistent = dir / "settings.json";
            std::string err;
            auto s = arnday::Settings::load(nonexistent, &err);
            check(err.empty(), "no error when file is missing");
            check(s.version == 1, "load(missing) returns defaults");
            fs::remove_all(dir);
        }

        // -----------------------------------------------------------------
        // 3. save() then load() round-trips.
        // -----------------------------------------------------------------
        {
            const fs::path dir = make_unique_temp_dir("roundtrip");
            const fs::path file = dir / "settings.json";

            arnday::Settings s = arnday::Settings::defaults();
            s.provider  = "gemini";
            s.model     = "gemini-2.0-flash";
            s.secret_id = "arnday/provider/gemini/api-key";
            s.ui.theme  = arnday::SettingsTheme::dark;

            std::string err;
            check(arnday::save(s, file, &err), "save() succeeded");
            check(err.empty(), "save() reported no error");

            std::string load_err;
            auto loaded = arnday::Settings::load(file, &load_err);
            check(load_err.empty(), "load() reported no error");
            check(loaded.version   == 1, "version round-tripped");
            check(loaded.provider  == s.provider,  "provider round-tripped");
            check(loaded.model     == s.model,     "model round-tripped");
            check(loaded.secret_id == s.secret_id, "secret_id round-tripped");
            check(loaded.ui.theme  == s.ui.theme,  "theme round-tripped");

            fs::remove_all(dir);
        }

        // -----------------------------------------------------------------
        // 4. Plaintext api_key MUST NEVER appear in saved settings.json,
        //    and a load() of a hand-edited settings.json containing
        //    api_key MUST scrub it on read.
        // -----------------------------------------------------------------
        {
            const fs::path dir = make_unique_temp_dir("scrub");
            const fs::path file = dir / "settings.json";

            // 4a. Hand-author a JSON document that includes the canary
            //     under "api_key". Load it and assert the canary never
            //     reaches the in-memory Settings (it cannot, because there
            //     is no api_key field in Settings at all), and that the
            //     rewritten JSON does not contain the canary plaintext.
            std::ofstream out(file, std::ios::binary);
            out << R"({
  "version": 1,
  "provider": "gemini",
  "model": "gemini-2.0-flash",
  "api_key": ")" << kCanary << R"(",
  "ui": {"theme":"system"}
})";
            out.close();

            std::string err;
            auto loaded = arnday::Settings::load(file, &err);
            check(err.empty(), "load() did not error on scrub input");

            // Save (rewrite) the scrubbed Settings and check the resulting
            // file does not contain the canary.
            std::string save_err;
            check(arnday::save(loaded, file, &save_err), "save() succeeded after scrub");
            check(save_err.empty(), "save() reported no error");

            const std::string on_disk = slurp(file);
            check(!contains_case_sensitive(on_disk, kCanary),
                  "settings.json must never contain plaintext secrets");

            // 4b. Save the same Settings again. The on-disk json must
            //     never contain anything shaped like a real provider key.
            const std::string on_disk_again = slurp(file);
            check(!contains_case_sensitive(on_disk_again, "sk-"),
                  "settings.json must not contain \"sk-\" key prefix");

            fs::remove_all(dir);
        }

        // -----------------------------------------------------------------
        // 5. Invalid JSON is reported as an error and yields defaults.
        // -----------------------------------------------------------------
        {
            const fs::path dir = make_unique_temp_dir("invalid");
            const fs::path file = dir / "settings.json";
            std::ofstream out(file, std::ios::binary);
            out << "{ this is not valid json ";
            out.close();

            std::string err;
            auto s = arnday::Settings::load(file, &err);
            check(!err.empty(), "invalid JSON reports an error");
            check(s.version == 1, "invalid JSON yields defaults");
            fs::remove_all(dir);
        }

        // -----------------------------------------------------------------
        // 6. Atomic write: if the destination does not exist, the temp
        //    file ends up at the destination after rename.
        // -----------------------------------------------------------------
        {
            const fs::path dir = make_unique_temp_dir("atomic");
            const fs::path file = dir / "settings.json";
            arnday::Settings s = arnday::Settings::defaults();
            s.provider = "openrouter";
            std::string err;
            check(arnday::save(s, file, &err), "atomic save succeeded");
            check(fs::exists(file), "settings.json exists after save");
            check(!fs::exists(file.string() + ".tmp"),
                  "no leftover .tmp after successful save");
            fs::remove_all(dir);
        }

        std::cout << "Settings tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "settings test failed: " << ex.what() << '\n';
        return 1;
    }
}
