// SPDX-License-Identifier: MIT
//
// main.cpp — arnday_shell.exe: the new ARNday window (C++ backend +
// TypeScript frontend in WebView2), M2.
//
//   arnday_shell.exe [--devtools] [--log <file.jsonl>]
//
// Uses the same settings.json and OS secret store as the Qt GUI. The web
// view profile lives in %LOCALAPPDATA%\ARNday\WebView2 (never next to the
// executable); the frontend is loaded from <exe dir>\frontend.

#include "shell_app.hpp"

#include <shellapi.h>

namespace {

std::filesystem::path local_app_data() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::filesystem::path(buf);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

    arnday::shell::ShellRunOptions opt;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--devtools") opt.devtools = true;
        else if (a == L"--log" && i + 1 < argc) opt.log_file = argv[++i];
    }
    LocalFree(argv);

    arnday::PlatformServices platform;
    opt.settings_file = platform.settings_file();
    opt.content_dir = arnday::shell::executable_dir() / "frontend";
    const auto lad = local_app_data();
    opt.user_data_dir = lad.empty() ? std::filesystem::path{} : lad / "ARNday" / "WebView2";

    const arnday::shell::ShellRunResult r = arnday::shell::run_shell(opt);
    if (!r.error.empty()) {
        MessageBoxW(nullptr, r.error.c_str(), L"ARNday", MB_OK | MB_ICONERROR);
    }
    CoUninitialize();
    return r.exit_code;
}
