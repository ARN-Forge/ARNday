// SPDX-License-Identifier: MIT
//
// shell_app.cpp — see shell_app.hpp.

#include "shell_app.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <stop_token>
#include <thread>

#include "arnday/shell/shell_bridge.hpp"

namespace arnday::shell {

namespace {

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
    std::error_code ec;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::current_path() : exe.parent_path();
}

std::size_t child_process_count() {
    const pid_t self = getpid();
    std::size_t n = 0;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string name = e.path().filename().string();
        if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
        std::ifstream stat(e.path() / "stat");
        std::string line;
        if (!std::getline(stat, line)) continue;
        const std::size_t rparen = line.rfind(')');
        if (rparen == std::string::npos || rparen + 4 >= line.size()) continue;
        // ") S ppid ..." : state is one char, then the parent pid.
        char state = line[rparen + 2];
        const long ppid = std::strtol(line.c_str() + rparen + 4, nullptr, 10);
        if (ppid == self && state != 'Z') ++n;
    }
    return n;
}

ShellRunResult run_shell(const ShellRunOptions& options) {
    ShellRunResult result;
    DiagLog log(options.log_file);
    log.line({{"event", "start"}, {"ms", process_age_ms()}});

    WebKitGtkShell web;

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
    wc.cache_dir = options.cache_dir;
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
        watchdog = std::jthread([&web, &result, timeout = options.e2e_timeout](std::stop_token st) {
            std::mutex m;
            std::condition_variable_any cv;
            std::unique_lock lock(m);
            if (!cv.wait_for(lock, st, timeout, [] { return false; })) {
                if (!st.stop_requested()) {
                    result.timed_out = true;
                    web.close();   // thread-safe on Linux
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
    result.refused_resources = web.refused_resources();
    result.page_detaches = bridge.detach_count();
    result.selftest = bridge.selftest_report();
    if (!web.async_error().empty()) {
        result.error = web.async_error();
        if (result.exit_code == 0) result.exit_code = 3;
    }

    // run() already waited (up to 5 s) for WebKit's helper processes to exit
    // after the window was gone; wait up to 15 s more for any child and report
    // the total time.
    const auto exit_start = std::chrono::steady_clock::now();
    const auto deadline = exit_start + std::chrono::seconds(15);
    while ((result.leftover_child_processes = child_process_count()) > 0
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (result.leftover_child_processes == 0) {
        result.children_exit_ms = std::max(0.0, result.timings.helpers_exit_ms)
                                + std::chrono::duration<double, std::milli>(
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
