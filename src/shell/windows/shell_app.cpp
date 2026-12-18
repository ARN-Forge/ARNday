// SPDX-License-Identifier: MIT
//
// shell_app.cpp — see shell_app.hpp.

#include "shell_app.hpp"

#include <tlhelp32.h>

#include <condition_variable>
#include <fstream>
#include <mutex>
#include <stop_token>
#include <thread>

#include "arnday/shell/shell_bridge.hpp"

namespace arnday::shell {

namespace {

double process_age_ms() {
    FILETIME create{}, exit_{}, kernel{}, user{}, now{};
    GetProcessTimes(GetCurrentProcess(), &create, &exit_, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    ULARGE_INTEGER c{{create.dwLowDateTime, create.dwHighDateTime}};
    ULARGE_INTEGER n{{now.dwLowDateTime, now.dwHighDateTime}};
    return static_cast<double>(n.QuadPart - c.QuadPart) / 10000.0;
}

/// Processes whose parent is this process (WebView2 browser process and any
/// helper it did not re-parent). conhost.exe is not counted: Windows attaches
/// it to a console program started with its own console (e.g. a test host
/// launched with redirected output); it is not ours and lives until we exit.
std::size_t child_process_count() {
    const DWORD self = GetCurrentProcessId();
    std::size_t n = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ParentProcessID == self && pe.th32ProcessID != self
            && _wcsicmp(pe.szExeFile, L"conhost.exe") != 0) ++n;
    }
    CloseHandle(snap);
    return n;
}

class DiagLog {
public:
    explicit DiagLog(const std::filesystem::path& p) {
        if (!p.empty()) out_.open(p, std::ios::out | std::ios::trunc | std::ios::binary);
    }
    void line(const nlohmann::json& j) {
        std::lock_guard lock(m_);
        if (out_) out_ << j.dump() << '\n' << std::flush;
    }
private:
    std::mutex m_;
    std::ofstream out_;
};

} // namespace

std::filesystem::path executable_dir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

ShellRunResult run_shell(const ShellRunOptions& options) {
    ShellRunResult result;
    DiagLog log(options.log_file);
    log.line({{"event", "start"}, {"ms", process_age_ms()}});

    WebView2Shell web;

    ShellBridgeOptions bo;
    bo.settings_file = options.settings_file;
    bo.allowed_origin = kShellOrigin;
    bo.allow_test_messages = options.e2e;
    bo.provider_factory = options.provider_factory;
    bo.confirmation_timeout = options.confirmation_timeout;
    bo.secret_store = options.secret_store;
    ShellBridge bridge(std::move(bo),
                       [&web](std::string json) { web.post_json(json); },
                       [&web] { web.wake(); });

    double close_started_ms = -1;
    WebShellCallbacks cb;
    cb.on_message = [&](std::string_view json, std::string_view source) {
        if (result.first_message_ms < 0) {
            result.first_message_ms = process_age_ms();
            log.line({{"event", "first_message"}, {"ms", result.first_message_ms}});
        }
        bridge.handle_message(json, source);
        if (options.e2e && bridge.selftest_report()) web.close();
    };
    cb.on_pump = [&] { bridge.pump(); };
    cb.on_navigation_starting = [&] {
        bridge.frontend_detached();   // M3: keep the turn running; the new page resyncs
        log.line({{"event", "navigation_starting"}, {"ms", process_age_ms()}});
    };
    cb.on_navigation_completed = [&](bool ok) {
        log.line({{"event", "navigation_completed"}, {"ok", ok}, {"ms", process_age_ms()}});
    };
    cb.on_closing = [&] {
        close_started_ms = process_age_ms();
        bridge.shutdown();   // cancels a running turn / confirmation, joins the engine worker
        result.shutdown_ms = process_age_ms() - close_started_ms;
        result.engine_stopped = bridge.is_shut_down() && !bridge.engine_exists();
        log.line({{"event", "backend_stopped"}, {"ms", result.shutdown_ms}});
    };

    WebShellConfig wc;
    wc.content_dir = options.content_dir;
    wc.user_data_dir = options.user_data_dir;
    wc.start_page = options.start_page;
    wc.virtual_host = kShellVirtualHost;
    wc.devtools = options.devtools;
    wc.window_title = options.e2e ? L"ARNday (shell self-test)" : L"ARNday";

    if (!web.create(wc, std::move(cb), &result.error)) {
        result.exit_code = 2;
        log.line({{"event", "init_failed"}});
        return result;
    }
    result.runtime_version = web.runtime_version();
    bridge.start();

    // e2e watchdog: a hung self-test must not hang the test run.
    std::jthread watchdog;
    if (options.e2e) {
        HWND hwnd = web.native_handle();
        watchdog = std::jthread([hwnd, &result, timeout = options.e2e_timeout](std::stop_token st) {
            std::mutex m;
            std::condition_variable_any cv;
            std::unique_lock lock(m);
            if (!cv.wait_for(lock, st, timeout, [] { return false; })) {
                if (!st.stop_requested()) {
                    result.timed_out = true;
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
        });
    }

    result.exit_code = web.run();
    if (watchdog.joinable()) {
        watchdog.request_stop();
        watchdog.join();
    }

    result.timings = web.timings();
    result.forbidden_origin = bridge.forbidden_origin_count();
    result.rejected_messages = bridge.rejected_count();
    result.blocked_navigations = web.blocked_navigations();
    result.denied_permissions = web.denied_permissions();
    result.page_detaches = bridge.detach_count();
    result.selftest = bridge.selftest_report();
    if (!web.async_error().empty()) {
        result.error = web.async_error();
        if (result.exit_code == 0) result.exit_code = 3;
    }

    // The WebView2 browser process exits once the last reference is gone.
    // M3: a long session (large DOM) can take several seconds to tear down;
    // wait up to 15 s and report how long it actually took.
    const auto exit_start = std::chrono::steady_clock::now();
    const auto deadline = exit_start + std::chrono::seconds(15);
    while ((result.leftover_child_processes = child_process_count()) > 0
           && std::chrono::steady_clock::now() < deadline) {
        Sleep(50);
    }
    if (result.leftover_child_processes == 0) {
        result.children_exit_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - exit_start).count();
    }
    log.line({{"event", "exit"}, {"leftover_children", result.leftover_child_processes},
              {"children_exit_ms", result.children_exit_ms},
              {"window_ms", result.timings.window_ms}, {"environment_ms", result.timings.environment_ms},
              {"controller_ms", result.timings.controller_ms}, {"navigation_ms", result.timings.navigation_ms},
              {"first_message_ms", result.first_message_ms}, {"shutdown_ms", result.shutdown_ms}});
    return result;
}

} // namespace arnday::shell
