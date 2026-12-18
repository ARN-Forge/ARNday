// SPDX-License-Identifier: MIT
//
// web_shell.hpp — IWebShell: the platform seam between the native window +
// web view and the rest of ARNday (M2).
//
// The backend (ShellBridge, AssistantEngine) only needs to exchange JSON text
// with the frontend; everything platform-specific lives behind this
// interface. Implementations:
//   * Windows: WebView2Shell (src/shell/windows/webview2_shell.*)
//   * Linux:   WebKitGtkShell (src/shell/linux/webkitgtk_shell.*, M6)
//
// Threading: an IWebShell lives on the UI thread that created it. post_json()
// must be called on that thread; `wake()` is the only member that may be
// called from any thread (it asks the UI thread to run the pump callback).

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace arnday::shell {

struct WebShellConfig {
    std::wstring window_title{L"ARNday"};
    int width{960};                       ///< logical pixels (scaled by DPI)
    int height{720};
    /// Folder with the built frontend (index.html, main.js, ...). It is mapped
    /// to `virtual_host` (WebView2: https://<virtual_host>; WebKitGTK:
    /// arnday://<virtual_host>); nothing outside it is reachable from the page.
    std::filesystem::path content_dir;
    /// Host name of the virtual origin, e.g. "shell.arnday.example". Do not use
    /// a ".local" name (mDNS lookup costs ~2 s per start-up; measured in M0).
    std::wstring virtual_host{L"shell.arnday.example"};
    /// Page to load inside the virtual origin (path + optional query).
    std::wstring start_page{L"index.html"};
    /// Per-user web view profile folder (never the program folder).
    std::filesystem::path user_data_dir;
    /// Per-user web view cache folder (M6, used by WebKitGTK only; empty =
    /// a "cache" folder inside user_data_dir). WebView2 ignores it.
    std::filesystem::path cache_dir;
    bool devtools{false};
};

struct WebShellCallbacks {
    /// A message posted by the page. `json` is UTF-8 JSON text; `source_uri`
    /// is the URI of the sending document. Called on the UI thread. The text
    /// buffer is wiped after the call returns (it may carry an API key, M3).
    std::function<void(std::string_view json, std::string_view source_uri)> on_message;
    /// Engine events are waiting: drain them. Called on the UI thread.
    std::function<void()> on_pump;
    /// A top-level navigation to an allowed URI is starting (first load,
    /// reload, renderer-crash recovery): the current document is going away.
    /// Called on the UI thread (M3).
    std::function<void()> on_navigation_starting;
    /// The page finished loading (success flag). Called on the UI thread.
    std::function<void(bool ok)> on_navigation_completed;
    /// The window is closing: stop the backend now. Called once, on the UI thread,
    /// before the web view is destroyed.
    std::function<void()> on_closing;
};

class IWebShell {
public:
    virtual ~IWebShell() = default;

    /// Create the window and the web view, then load the start page.
    /// Returns false (with a human-readable reason) when the web runtime is
    /// missing or initialisation fails; nothing is downloaded or installed.
    virtual bool create(const WebShellConfig& config, WebShellCallbacks callbacks, std::wstring* error) = 0;

    /// Send one JSON message to the page. Ignored after the window closed.
    virtual void post_json(const std::string& json_utf8) = 0;

    /// Thread-safe: ask the UI thread to call `on_pump` soon (coalesced).
    virtual void wake() = 0;

    /// Run the UI message loop until the window is closed. Returns the exit code.
    virtual int run() = 0;

    /// Close the window programmatically (e.g. the e2e host when done).
    virtual void close() = 0;
};

} // namespace arnday::shell
