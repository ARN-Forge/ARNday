// SPDX-License-Identifier: MIT
//
// webview2_shell.hpp — IWebShell on Windows: one Win32 window hosting one
// Microsoft Edge WebView2 (M2). See web_shell.hpp for the contract.

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl.h>

#include <WebView2.h>

#include <atomic>
#include <chrono>
#include <string>

#include "arnday/shell/web_shell.hpp"

namespace arnday::shell {

/// Milestones of the start-up (ms since process creation), for diagnostics.
struct WebShellTimings {
    double window_ms{-1};
    double environment_ms{-1};
    double controller_ms{-1};
    double navigation_ms{-1};
};

class WebView2Shell final : public IWebShell {
public:
    WebView2Shell() = default;
    ~WebView2Shell() override;

    WebView2Shell(const WebView2Shell&) = delete;
    WebView2Shell& operator=(const WebView2Shell&) = delete;

    bool create(const WebShellConfig& config, WebShellCallbacks callbacks, std::wstring* error) override;
    void post_json(const std::string& json_utf8) override;
    void wake() override;
    int run() override;
    void close() override;

    [[nodiscard]] const WebShellTimings& timings() const noexcept { return timings_; }
    /// The window handle (for PostMessage from other threads, e.g. a watchdog).
    [[nodiscard]] HWND native_handle() const noexcept { return hwnd_; }
    [[nodiscard]] std::size_t blocked_navigations() const noexcept { return blocked_navigations_; }
    [[nodiscard]] std::size_t denied_permissions() const noexcept { return denied_permissions_; }
    [[nodiscard]] const std::wstring& runtime_version() const noexcept { return runtime_version_; }
    /// Set when initialisation failed asynchronously (after create() returned).
    [[nodiscard]] const std::wstring& async_error() const noexcept { return async_error_; }

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    HRESULT on_environment(HRESULT result, ICoreWebView2Environment* env);
    HRESULT on_controller(HRESULT result, ICoreWebView2Controller* controller);
    void configure_settings();
    void register_handlers();
    bool allowed_uri(const wchar_t* uri) const;
    void fail_async(const std::wstring& what, HRESULT hr);
    void set_web_visible(bool visible);
    double since_start_ms() const;

    WebShellConfig cfg_;
    WebShellCallbacks cb_;
    HWND hwnd_{nullptr};
    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    std::wstring origin_;            // "https://<virtual_host>"
    std::wstring runtime_version_;
    std::wstring async_error_;
    std::atomic<bool> wake_pending_{false};
    bool closing_{false};
    bool web_visible_{true};
    std::size_t blocked_navigations_{0};
    std::size_t denied_permissions_{0};
    WebShellTimings timings_;
    std::chrono::steady_clock::time_point start_{};
    double process_start_offset_ms_{0};
};

} // namespace arnday::shell
