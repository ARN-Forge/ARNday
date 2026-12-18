// SPDX-License-Identifier: MIT
//
// main.cpp — arnday_shell on Linux: the ARNday window (C++ backend +
// TypeScript frontend in WebKitGTK), M6.
//
//   arnday_shell [--devtools] [--log <file.jsonl>]
//
// Uses the same settings.json as the Qt GUI (${XDG_CONFIG_HOME:-~/.config}/arnday)
// and the Secret Service (libsecret) for API keys. The web view profile lives
// in ${XDG_DATA_HOME:-~/.local/share}/arnday/webkitgtk and its cache in
// ${XDG_CACHE_HOME:-~/.cache}/arnday/webkitgtk (never next to the
// executable); the frontend is loaded from <exe dir>/frontend.

#include "shell_app.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

/// $<env_var> if set to an absolute path, else $HOME/<fallback>; empty if neither.
std::filesystem::path xdg_dir(const char* env_var, const char* fallback) {
    if (const char* v = std::getenv(env_var); v && *v == '/') return std::filesystem::path(v);
    if (const char* home = std::getenv("HOME"); home && *home) return std::filesystem::path(home) / fallback;
    return {};
}

} // namespace

int main(int argc, char** argv) {
    arnday::shell::ShellRunOptions opt;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--devtools") == 0) opt.devtools = true;
        else if (std::strcmp(argv[i], "--log") == 0 && i + 1 < argc) opt.log_file = argv[++i];
    }

    arnday::PlatformServices platform;
    opt.settings_file = platform.settings_file();
    opt.content_dir = arnday::shell::executable_dir() / "frontend";
    if (const auto data = xdg_dir("XDG_DATA_HOME", ".local/share"); !data.empty()) {
        opt.user_data_dir = data / "arnday" / "webkitgtk";
    }
    if (const auto cache = xdg_dir("XDG_CACHE_HOME", ".cache"); !cache.empty()) {
        opt.cache_dir = cache / "arnday" / "webkitgtk";
    }

    const arnday::shell::ShellRunResult r = arnday::shell::run_shell(opt);
    if (!r.error.empty()) {
        std::fprintf(stderr, "ARNday: %s\n", arnday::shell::wide_to_utf8(r.error).c_str());
    }
    return r.exit_code;
}
