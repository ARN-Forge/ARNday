// SPDX-License-Identifier: MIT
//
// webkitgtk_shell.hpp — IWebShell on Linux: one GTK 4 window hosting one
// WebKitGTK 6.0 web view (M6). See web_shell.hpp for the contract.
//
// Why GTK 4 + WebKitGTK 6.0 (and not GTK 3 + WebKitGTK 4.1): 6.0 is the
// current, maintained API (WebKitNetworkSession for a per-user profile,
// script-message handlers that hand over a JSCValue, call_async_javascript_
// function for passing data to the page as arguments). It is packaged by the
// distributions we target (Ubuntu 24.04: 2.52.x). 4.1 would only be needed for
// older distributions.
//
// Origin: the frontend is served from a custom URI scheme,
// `arnday://<virtual_host>/...` (default arnday://shell.arnday.example), by a
// scheme handler that only reads files inside WebShellConfig::content_dir.
// The bridge's allowed origin on Linux is therefore kWebKitShellOrigin.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "arnday/shell/web_shell.hpp"

// Forward declarations (keeps GTK / WebKit headers out of shell_app and tests).
typedef struct _GtkWidget GtkWidget;
typedef struct _WebKitWebView WebKitWebView;
typedef struct _WebKitWebContext WebKitWebContext;
typedef struct _WebKitNetworkSession WebKitNetworkSession;
typedef struct _WebKitUserContentManager WebKitUserContentManager;
typedef struct _WebKitURISchemeRequest WebKitURISchemeRequest;
typedef struct _GMainLoop GMainLoop;

namespace arnday::shell {

/// URI scheme that serves the frontend folder on Linux.
inline constexpr char kWebKitShellScheme[] = "arnday";
/// Name of the page -> host script-message handler
/// (window.webkit.messageHandlers.arnday in the page; see transport.ts).
inline constexpr char kWebKitMessageHandler[] = "arnday";
/// DOM event the host dispatches on `window` for host -> page messages
/// (see transport.ts, WebKitGtkTransport).
inline constexpr char kWebKitHostEvent[] = "arnday-host-message";

/// Milestones of the start-up (ms since process start), for diagnostics.
/// Same shape as the Windows struct so shell_app code reads alike.
struct WebShellTimings {
    double window_ms{-1};
    double environment_ms{-1};   ///< web context + network session created
    double controller_ms{-1};    ///< web view created
    double navigation_ms{-1};    ///< first page load finished
    double helpers_exit_ms{-1};  ///< run(): window gone -> WebKit's helper processes gone
};

/// Pure helper (unit-tested without a display): maps the path of a request
/// for `arnday://<host>/<path>` to a file inside `content_dir`. Returns an
/// empty path when the request must be refused: wrong scheme or host, ".."
/// or "." segments, backslashes, NUL, bad percent-encoding, an absolute path
/// after decoding, or a target (after resolving symlinks) outside
/// `content_dir`. "/" maps to index.html.
[[nodiscard]] std::filesystem::path resolve_content_path(const std::filesystem::path& content_dir,
                                                         std::string_view expected_host,
                                                         std::string_view request_uri);

/// MIME type served for a frontend file (by extension; unknown -> octet-stream).
[[nodiscard]] std::string_view content_type_for(const std::filesystem::path& file);

/// The origin of the Linux shell for a given virtual host, e.g.
/// "arnday://shell.arnday.example". ShellBridgeOptions::allowed_origin.
[[nodiscard]] std::string webkit_origin_for(std::string_view virtual_host);

/// Milliseconds since this process started (diagnostics; /proc based).
[[nodiscard]] double process_age_ms();

/// UTF-8 <-> std::wstring for WebShellConfig's wide strings (wchar_t is
/// UTF-32 on Linux). Invalid input is replaced by U+FFFD.
[[nodiscard]] std::string wide_to_utf8(std::wstring_view w);
[[nodiscard]] std::wstring utf8_to_wide(std::string_view s);

class WebKitGtkShell final : public IWebShell {
public:
    WebKitGtkShell();
    ~WebKitGtkShell() override;

    WebKitGtkShell(const WebKitGtkShell&) = delete;
    WebKitGtkShell& operator=(const WebKitGtkShell&) = delete;

    /// Initialises GTK (once per process). Returns false when there is no
    /// display or the content folder is missing. UI thread only.
    bool create(const WebShellConfig& config, WebShellCallbacks callbacks, std::wstring* error) override;
    /// UI thread only.
    void post_json(const std::string& json_utf8) override;
    /// Any thread. Coalesced: at most one pump is queued at a time.
    void wake() override;
    /// UI thread: runs the main loop until the window is gone.
    int run() override;
    /// Any thread (Linux addition to the contract: the e2e watchdog calls it
    /// from its own thread); the close happens on the UI thread.
    void close() override;

    [[nodiscard]] const WebShellTimings& timings() const noexcept { return timings_; }
    [[nodiscard]] std::size_t blocked_navigations() const noexcept { return blocked_navigations_; }
    [[nodiscard]] std::size_t denied_permissions() const noexcept { return denied_permissions_; }
    [[nodiscard]] std::size_t refused_resources() const noexcept { return refused_resources_; }
    [[nodiscard]] std::size_t web_process_crashes() const noexcept { return web_process_crashes_; }
    [[nodiscard]] const std::wstring& runtime_version() const noexcept { return runtime_version_; }
    /// Set when something failed after create() returned.
    [[nodiscard]] const std::wstring& async_error() const noexcept { return async_error_; }
    /// The origin the page runs in (e.g. "arnday://shell.arnday.example").
    [[nodiscard]] const std::string& origin() const noexcept { return origin_; }

    // GLib signal trampolines (public so the C callbacks in the .cpp can reach them).
    struct Signals;
    friend struct Signals;

private:
    struct WakeState;

    void serve(WebKitURISchemeRequest* request);
    bool allowed_uri(std::string_view uri) const;
    void begin_close();
    void destroy_view();
    void release();   // drops the window, the view and WebKit's context and session
    double since_start_ms() const;

    WebShellConfig cfg_;
    WebShellCallbacks cb_;
    std::string origin_;            // "arnday://<virtual_host>"
    std::string host_;              // "<virtual_host>"
    std::filesystem::path content_root_;   // canonical content_dir
    GtkWidget* window_{nullptr};
    WebKitWebView* view_{nullptr};
    WebKitWebContext* context_{nullptr};
    WebKitNetworkSession* session_{nullptr};
    WebKitUserContentManager* ucm_{nullptr};
    GMainLoop* loop_{nullptr};
    unsigned signal_sources_[2]{0, 0};   // SIGTERM / SIGINT -> close the window like the user did
    std::shared_ptr<WakeState> wake_;
    std::wstring runtime_version_;
    std::wstring async_error_;
    bool closing_{false};
    bool load_failed_{false};
    std::size_t blocked_navigations_{0};
    std::size_t denied_permissions_{0};
    std::size_t refused_resources_{0};
    std::size_t web_process_crashes_{0};
    WebShellTimings timings_;
    std::chrono::steady_clock::time_point start_{};
};

} // namespace arnday::shell
