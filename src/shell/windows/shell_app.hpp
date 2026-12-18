// SPDX-License-Identifier: MIT
//
// shell_app.hpp — runs the Windows shell: WebView2Shell + ShellBridge +
// AssistantEngine, one window, one engine (M2). Shared by the arnday_shell
// executable and the arnday_shell_e2e test so the test exercises exactly the
// production code path.

#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "arnday/platform_services.hpp"
#include "arnday/shell/protocol.hpp"
#include "webview2_shell.hpp"

namespace arn::core { class IModelProvider; }
namespace arnday { class ISecretStore; }

namespace arnday::shell {

inline constexpr wchar_t kShellVirtualHost[] = L"shell.arnday.example";
inline constexpr char kShellOrigin[] = "https://shell.arnday.example";

struct ShellRunOptions {
    std::filesystem::path settings_file;
    std::filesystem::path content_dir;
    std::filesystem::path user_data_dir;
    std::wstring start_page{L"index.html"};
    bool devtools{false};
    /// e2e mode: accept selftest.report and close the window when it arrives.
    bool e2e{false};
    std::chrono::seconds e2e_timeout{std::chrono::seconds(90)};
    std::function<std::shared_ptr<arn::core::IModelProvider>(ProviderId)> provider_factory;
    std::chrono::milliseconds confirmation_timeout{std::chrono::seconds(60)};
    /// Secret store override (the e2e test uses an in-memory store so it never
    /// touches the user's Credential Manager). nullptr = the OS store.
    std::shared_ptr<ISecretStore> secret_store;
    /// Optional JSON-lines diagnostics log (start-up milestones, counters).
    std::filesystem::path log_file;
};

struct ShellRunResult {
    int exit_code{0};
    std::wstring error;                       ///< initialisation failure, if any
    std::wstring runtime_version;
    WebShellTimings timings;
    double first_message_ms{-1};              ///< app.ready arrived (ms since process start)
    double shutdown_ms{-1};                   ///< WM_CLOSE -> backend stopped
    bool engine_stopped{false};
    std::size_t leftover_child_processes{0};  ///< WebView2 processes still alive 15 s after close
    double children_exit_ms{-1};              ///< window closed -> last WebView2 child gone (M3)
    std::size_t forbidden_origin{0};
    std::size_t rejected_messages{0};
    std::size_t blocked_navigations{0};
    std::size_t denied_permissions{0};
    std::size_t page_detaches{0};             ///< reloads seen by the bridge (M3)
    std::optional<SelftestReport> selftest;
    bool timed_out{false};
};

/// Runs the shell until its window is closed. Must be called on a thread that
/// has initialised COM as single-threaded apartment.
ShellRunResult run_shell(const ShellRunOptions& options);

/// Folder of the running executable.
std::filesystem::path executable_dir();

} // namespace arnday::shell
