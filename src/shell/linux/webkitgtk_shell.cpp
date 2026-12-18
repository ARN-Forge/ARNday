// SPDX-License-Identifier: MIT
//
// webkitgtk_shell.cpp — Linux IWebShell (M6): GTK 4 + WebKitGTK 6.0.
//
// Security posture of the web view (defence in depth; ShellBridge validates
// every command independently of all of this) — the same as the WebView2
// shell, mapped onto WebKitGTK:
//   * content only from the custom scheme arnday://<virtual_host>/, served by
//     a handler that reads nothing outside the frontend folder (no "..",
//     no backslashes, no encoded tricks, symlinks resolved and re-checked);
//   * every navigation (top level and frames) restricted to that origin;
//     new windows, downloads, file choosers and every permission request
//     (camera, microphone, location, notifications, clipboard, ...) refused;
//   * no native objects in the page: the only page -> host channel is the
//     script-message handler "arnday" (window.webkit.messageHandlers.arnday);
//     host -> page uses webkit_web_view_call_async_javascript_function with
//     the JSON passed as a function ARGUMENT (data), never spliced into
//     script text;
//   * no context menu, no script dialogs, no saved credentials; the
//     inspector only when explicitly requested;
//   * messages are forwarded with the URI of the main document so the bridge
//     can check the origin; nothing is posted to the page after closing.
//
// Lifetime: everything GTK/WebKit runs on the UI thread that called create().
// On close the backend is stopped first (callbacks.on_closing), then the web
// view and the window are destroyed and the main loop ends.

#include "webkitgtk_shell.hpp"

#include <glib-unix.h>
#include <gtk/gtk.h>
#include <jsc/jsc.h>
#include <webkit/webkit.h>

#include <csignal>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

namespace arnday::shell {

namespace {

/// Body of the host -> page function. `json` arrives as an argument (a JS
/// string), so no message text is ever part of the script source.
constexpr char kDeliverBody[] =
    "window.dispatchEvent(new CustomEvent('arnday-host-message', { detail: JSON.parse(json) }));";

void wipe(char* p, std::size_t n) noexcept {
    if (p && n) explicit_bzero(p, n);
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/// Percent-decodes `in`; false on a malformed escape or a decoded NUL.
bool percent_decode(std::string_view in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '%') {
            if (i + 2 >= in.size()) return false;
            const int hi = hex_value(in[i + 1]);
            const int lo = hex_value(in[i + 2]);
            if (hi < 0 || lo < 0) return false;
            c = static_cast<char>(hi * 16 + lo);
            i += 2;
        }
        if (c == '\0') return false;
        out.push_back(c);
    }
    return true;
}

bool within(const std::filesystem::path& root, const std::filesystem::path& p) {
    auto r = root.begin();
    auto q = p.begin();
    for (; r != root.end(); ++r, ++q) {
        if (q == p.end() || *r != *q) return false;
    }
    return true;
}

} // namespace

// -----------------------------------------------------------------------------
// Pure helpers
// -----------------------------------------------------------------------------

std::string webkit_origin_for(std::string_view virtual_host) {
    std::string o = kWebKitShellScheme;
    o += "://";
    o += virtual_host;
    return o;
}

std::filesystem::path resolve_content_path(const std::filesystem::path& content_dir,
                                           std::string_view expected_host,
                                           std::string_view request_uri) {
    const std::string prefix = webkit_origin_for(expected_host);
    if (request_uri.size() < prefix.size() || request_uri.substr(0, prefix.size()) != prefix) return {};
    std::string_view rest = request_uri.substr(prefix.size());
    // The authority must end exactly here (no "shell.arnday.example.evil", no port, no user info).
    if (!rest.empty() && rest.front() != '/' && rest.front() != '?' && rest.front() != '#') return {};
    const std::size_t cut = rest.find_first_of("?#");
    std::string_view raw_path = rest.substr(0, cut);
    if (raw_path.empty() || raw_path == "/") raw_path = "/index.html";

    std::string path;
    if (!percent_decode(raw_path, path)) return {};
    if (path.front() != '/' || path.back() == '/') return {};   // no directory requests
    if (path.find('\\') != std::string::npos) return {};

    std::filesystem::path rel;
    std::size_t pos = 1;
    while (pos <= path.size()) {
        const std::size_t next = std::min(path.find('/', pos), path.size());
        const std::string_view seg(path.data() + pos, next - pos);
        if (seg.empty() || seg == "." || seg == "..") return {};
        rel /= std::filesystem::path(std::string(seg));
        pos = next + 1;
    }
    if (rel.empty() || rel.is_absolute()) return {};

    std::error_code ec;
    const std::filesystem::path root = std::filesystem::canonical(content_dir, ec);
    if (ec) return {};
    const std::filesystem::path target = std::filesystem::weakly_canonical(root / rel, ec);
    if (ec || !within(root, target) || target == root) return {};
    return target;
}

std::string_view content_type_for(const std::filesystem::path& file) {
    const std::string ext = file.extension().string();
    if (ext == ".html") return "text/html";
    if (ext == ".js" || ext == ".mjs") return "text/javascript";
    if (ext == ".css") return "text/css";
    if (ext == ".json" || ext == ".map") return "application/json";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".webp") return "image/webp";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".woff2") return "font/woff2";
    if (ext == ".woff") return "font/woff";
    if (ext == ".ttf") return "font/ttf";
    if (ext == ".txt") return "text/plain";
    return "application/octet-stream";
}

std::string wide_to_utf8(std::wstring_view w) {
    std::string out;
    out.reserve(w.size());
    for (const wchar_t wc : w) {
        auto c = static_cast<std::uint32_t>(wc);
        if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    std::wstring out;
    gchar* valid = g_utf8_make_valid(s.data(), static_cast<gssize>(s.size()));
    for (const gchar* p = valid; *p; p = g_utf8_next_char(p)) {
        out.push_back(static_cast<wchar_t>(g_utf8_get_char(p)));
    }
    g_free(valid);
    return out;
}

namespace {

// Live child processes of this process that belong to WebKit (its network
// process, its web processes, or the bwrap sandbox that runs them).
std::size_t webkit_child_processes() {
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
        const char state = line[rparen + 2];
        const long ppid = std::strtol(line.c_str() + rparen + 4, nullptr, 10);
        if (ppid != self || state == 'Z') continue;
        std::ifstream cmd(e.path() / "cmdline", std::ios::binary);
        const std::string args((std::istreambuf_iterator<char>(cmd)), std::istreambuf_iterator<char>());
        if (args.find("webkitgtk") != std::string::npos || args.find("WebKit") != std::string::npos) ++n;
    }
    return n;
}

} // namespace

double process_age_ms() {
    // starttime (field 22 of /proc/self/stat, clock ticks since boot) vs /proc/uptime.
    std::ifstream stat("/proc/self/stat");
    std::string line;
    std::getline(stat, line);
    const std::size_t rparen = line.rfind(')');
    if (rparen == std::string::npos) return -1;
    std::istringstream fields(line.substr(rparen + 2));
    std::string f;
    unsigned long long start_ticks = 0;
    for (int i = 3; i <= 22 && (fields >> f); ++i) {
        if (i == 22) start_ticks = std::stoull(f);
    }
    std::ifstream up("/proc/uptime");
    double uptime_s = 0;
    up >> uptime_s;
    const double hz = static_cast<double>(sysconf(_SC_CLK_TCK));
    if (hz <= 0 || uptime_s <= 0) return -1;
    return (uptime_s - static_cast<double>(start_ticks) / hz) * 1000.0;
}

// -----------------------------------------------------------------------------
// WebKitGtkShell
// -----------------------------------------------------------------------------

/// Shared between the shell and queued GLib callbacks: lets a callback that
/// fires after the shell is gone do nothing instead of touching freed memory.
struct WebKitGtkShell::WakeState {
    std::atomic<bool> pump_pending{false};
    WebKitGtkShell* shell{nullptr};     // read/written on the UI thread only
};

struct WebKitGtkShell::Signals {
    using State = WebKitGtkShell::WakeState;

    static void free_hold(gpointer p) { delete static_cast<std::shared_ptr<State>*>(p); }
    static WebKitGtkShell* live(gpointer p) { return (*static_cast<std::shared_ptr<State>*>(p))->shell; }

    static gboolean idle_pump(gpointer p) {
        auto& st = *static_cast<std::shared_ptr<State>*>(p);
        st->pump_pending.store(false);
        if (WebKitGtkShell* self = st->shell; self && !self->closing_ && self->cb_.on_pump) self->cb_.on_pump();
        return G_SOURCE_REMOVE;
    }

    static gboolean unix_signal(gpointer p) {
        // SIGTERM (logout, systemd, kill) or SIGINT (Ctrl+C): the same clean
        // shutdown as closing the window.
        if (WebKitGtkShell* self = live(p); self && self->window_) gtk_window_close(GTK_WINDOW(self->window_));
        return G_SOURCE_CONTINUE;
    }

    static gboolean idle_close(gpointer p) {
        if (WebKitGtkShell* self = live(p); self && self->window_) gtk_window_close(GTK_WINDOW(self->window_));
        return G_SOURCE_REMOVE;
    }

    static void scheme(WebKitURISchemeRequest* request, gpointer p) {
        if (WebKitGtkShell* self = live(p)) {
            self->serve(request);
        } else {
            GError* e = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CLOSED, "closed");
            webkit_uri_scheme_request_finish_error(request, e);
            g_error_free(e);
        }
    }

    static void script_message(WebKitUserContentManager*, JSCValue* value, gpointer data) {
        auto* self = static_cast<WebKitGtkShell*>(data);
        if (self->closing_ || !self->cb_.on_message || !self->view_) return;
        const char* src = webkit_web_view_get_uri(self->view_);
        const std::string source = src ? src : "";
        char* json = jsc_value_to_json(value, 0);   // UTF-8 copy we own
        if (!json) {
            self->cb_.on_message(std::string_view{}, source);   // not serialisable: the bridge rejects it
            return;
        }
        const std::size_t n = std::strlen(json);
        self->cb_.on_message(std::string_view(json, n), source);
        // M3: a message may carry an API key (secrets.set_api_key); wipe the
        // copy we own before it is released.
        wipe(json, n);
        g_free(json);
    }

    static gboolean decide_policy(WebKitWebView*, WebKitPolicyDecision* d, WebKitPolicyDecisionType t, gpointer data) {
        auto* self = static_cast<WebKitGtkShell*>(data);
        switch (t) {
        case WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION: {
            WebKitNavigationAction* a = webkit_navigation_policy_decision_get_navigation_action(
                WEBKIT_NAVIGATION_POLICY_DECISION(d));
            const char* uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(a));
            if (!self->closing_ && uri && self->allowed_uri(uri)) {
                webkit_policy_decision_use(d);
            } else {
                webkit_policy_decision_ignore(d);
                ++self->blocked_navigations_;
            }
            return TRUE;
        }
        case WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION:
            webkit_policy_decision_ignore(d);
            ++self->blocked_navigations_;
            return TRUE;
        case WEBKIT_POLICY_DECISION_TYPE_RESPONSE: {
            auto* r = WEBKIT_RESPONSE_POLICY_DECISION(d);
            if (!webkit_response_policy_decision_is_mime_type_supported(r)) {   // would be a download
                webkit_policy_decision_ignore(d);
                ++self->blocked_navigations_;
            } else {
                webkit_policy_decision_use(d);
            }
            return TRUE;
        }
        default:
            webkit_policy_decision_ignore(d);
            return TRUE;
        }
    }

    static void load_changed(WebKitWebView*, WebKitLoadEvent ev, gpointer data) {
        auto* self = static_cast<WebKitGtkShell*>(data);
        if (self->closing_) return;
        if (ev == WEBKIT_LOAD_STARTED) {
            self->load_failed_ = false;
            if (self->cb_.on_navigation_starting) self->cb_.on_navigation_starting();
        } else if (ev == WEBKIT_LOAD_FINISHED) {
            if (self->timings_.navigation_ms < 0) self->timings_.navigation_ms = self->since_start_ms();
            if (self->cb_.on_navigation_completed) self->cb_.on_navigation_completed(!self->load_failed_);
        }
    }

    static gboolean load_failed(WebKitWebView*, WebKitLoadEvent, gchar*, GError*, gpointer data) {
        static_cast<WebKitGtkShell*>(data)->load_failed_ = true;
        return FALSE;   // WebKit shows its error page
    }

    static gboolean permission(WebKitWebView*, WebKitPermissionRequest* req, gpointer data) {
        webkit_permission_request_deny(req);
        ++static_cast<WebKitGtkShell*>(data)->denied_permissions_;
        return TRUE;
    }

    static gboolean context_menu(WebKitWebView*, WebKitContextMenu*, WebKitHitTestResult*, gpointer data) {
        return static_cast<WebKitGtkShell*>(data)->cfg_.devtools ? FALSE : TRUE;   // TRUE = no menu
    }

    static gboolean script_dialog(WebKitWebView*, WebKitScriptDialog*, gpointer) {
        return TRUE;   // handled: no alert/confirm/prompt windows
    }

    static gboolean file_chooser(WebKitWebView*, WebKitFileChooserRequest* req, gpointer data) {
        webkit_file_chooser_request_cancel(req);
        ++static_cast<WebKitGtkShell*>(data)->denied_permissions_;
        return TRUE;
    }

    static gboolean refuse(WebKitWebView*, gpointer) { return TRUE; }   // fullscreen, notifications

    static gboolean authenticate(WebKitWebView*, WebKitAuthenticationRequest* req, gpointer) {
        webkit_authentication_request_cancel(req);
        return TRUE;
    }

    static void web_process_terminated(WebKitWebView* view, WebKitWebProcessTerminationReason reason, gpointer data) {
        auto* self = static_cast<WebKitGtkShell*>(data);
        if (self->closing_ || reason == WEBKIT_WEB_PROCESS_TERMINATED_BY_API) return;
        ++self->web_process_crashes_;
        webkit_web_view_reload(view);   // the page sends app.ready again
    }

    static void download_started(WebKitNetworkSession*, WebKitDownload* download, gpointer data) {
        webkit_download_cancel(download);
        ++static_cast<WebKitGtkShell*>(data)->blocked_navigations_;
    }

    static gboolean close_request(GtkWindow*, gpointer data) {
        static_cast<WebKitGtkShell*>(data)->begin_close();
        return FALSE;   // let GTK destroy the window
    }

    static void window_destroyed(GtkWidget*, gpointer data) {
        auto* self = static_cast<WebKitGtkShell*>(data);
        self->begin_close();          // destroyed without close-request (should not happen)
        self->window_ = nullptr;
        self->view_ = nullptr;
        if (self->loop_) g_main_loop_quit(self->loop_);
    }

    static void js_done(GObject* src, GAsyncResult* res, gpointer) {
        GError* err = nullptr;
        JSCValue* v = webkit_web_view_call_async_javascript_function_finish(WEBKIT_WEB_VIEW(src), res, &err);
        if (v) g_object_unref(v);
        if (err) g_error_free(err);   // page gone / navigating: the bridge resyncs on app.ready
    }
};

WebKitGtkShell::WebKitGtkShell() : wake_(std::make_shared<WakeState>()) {
    wake_->shell = this;
}

WebKitGtkShell::~WebKitGtkShell() {
    release();
    if (loop_) g_main_loop_unref(loop_);
}

void WebKitGtkShell::release() {
    for (unsigned& id : signal_sources_) {
        if (id) g_source_remove(id);
        id = 0;
    }
    wake_->shell = nullptr;   // queued idle callbacks and the scheme handler become no-ops
    if (ucm_) g_signal_handlers_disconnect_by_data(ucm_, this);
    if (session_) g_signal_handlers_disconnect_by_data(session_, this);
    if (view_) g_signal_handlers_disconnect_by_data(view_, this);
    if (window_) {
        g_signal_handlers_disconnect_by_data(window_, this);
        gtk_window_destroy(GTK_WINDOW(window_));
        window_ = nullptr;
        view_ = nullptr;
    }
    if (ucm_) g_object_unref(ucm_);
    if (session_) g_object_unref(session_);
    if (context_) g_object_unref(context_);
    ucm_ = nullptr;
    session_ = nullptr;
    context_ = nullptr;
}

double WebKitGtkShell::since_start_ms() const {
    return process_age_ms();
}

bool WebKitGtkShell::allowed_uri(std::string_view uri) const {
    if (uri.size() < origin_.size() || uri.substr(0, origin_.size()) != origin_) return false;
    return uri.size() == origin_.size() || uri[origin_.size()] == '/';
}

bool WebKitGtkShell::create(const WebShellConfig& config, WebShellCallbacks callbacks, std::wstring* error) {
    cfg_ = config;
    cb_ = std::move(callbacks);
    start_ = std::chrono::steady_clock::now();
    host_ = wide_to_utf8(cfg_.virtual_host);
    origin_ = webkit_origin_for(host_);

    // 1. A display is required; nothing is installed or started here.
    if (!gtk_init_check()) {
        if (error) {
            *error = L"No graphical display is available (neither WAYLAND_DISPLAY nor DISPLAY works).\n"
                     L"ARNday needs a desktop session to show its interface.";
        }
        return false;
    }
    runtime_version_ = utf8_to_wide(
        "WebKitGTK " + std::to_string(webkit_get_major_version()) + "." + std::to_string(webkit_get_minor_version())
        + "." + std::to_string(webkit_get_micro_version()) + ", GTK " + std::to_string(gtk_get_major_version()) + "."
        + std::to_string(gtk_get_minor_version()) + "." + std::to_string(gtk_get_micro_version()));

    std::error_code ec;
    if (!std::filesystem::exists(cfg_.content_dir / "index.html", ec)) {
        if (error) *error = L"The ARNday interface files are missing:\n" + cfg_.content_dir.wstring();
        return false;
    }
    content_root_ = std::filesystem::canonical(cfg_.content_dir, ec);
    if (ec) {
        if (error) *error = L"The ARNday interface folder cannot be read:\n" + cfg_.content_dir.wstring();
        return false;
    }

    loop_ = g_main_loop_new(nullptr, FALSE);
    const int sigs[2] = {SIGTERM, SIGINT};
    for (int i = 0; i < 2; ++i) {
        signal_sources_[i] = g_unix_signal_add_full(G_PRIORITY_DEFAULT, sigs[i], &Signals::unix_signal,
                                                    new std::shared_ptr<WakeState>(wake_), &Signals::free_hold);
    }

    // 2. Window.
    window_ = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(window_), wide_to_utf8(cfg_.window_title).c_str());
    gtk_window_set_default_size(GTK_WINDOW(window_), cfg_.width, cfg_.height);
    g_signal_connect(window_, "close-request", G_CALLBACK(&Signals::close_request), this);
    g_signal_connect(window_, "destroy", G_CALLBACK(&Signals::window_destroyed), this);
    timings_.window_ms = since_start_ms();

    // 3. Web context (scheme handler) + network session (per-user profile).
    context_ = WEBKIT_WEB_CONTEXT(g_object_new(WEBKIT_TYPE_WEB_CONTEXT, nullptr));
    webkit_web_context_set_cache_model(context_, WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);
    webkit_web_context_register_uri_scheme(context_, kWebKitShellScheme, &Signals::scheme,
                                           new std::shared_ptr<WakeState>(wake_), &Signals::free_hold);
    WebKitSecurityManager* sec = webkit_web_context_get_security_manager(context_);
    webkit_security_manager_register_uri_scheme_as_secure(sec, kWebKitShellScheme);

    if (cfg_.user_data_dir.empty()) {
        session_ = webkit_network_session_new_ephemeral();
    } else {
        const std::filesystem::path data = cfg_.user_data_dir;
        const std::filesystem::path cache = cfg_.cache_dir.empty() ? data / "cache" : cfg_.cache_dir;
        for (const auto& d : {data, cache}) {
            std::filesystem::create_directories(d, ec);
            std::filesystem::permissions(d, std::filesystem::perms::owner_all, ec);   // 0700
        }
        session_ = webkit_network_session_new(data.c_str(), cache.c_str());
    }
    webkit_network_session_set_persistent_credential_storage_enabled(session_, FALSE);
    g_signal_connect(session_, "download-started", G_CALLBACK(&Signals::download_started), this);

    ucm_ = webkit_user_content_manager_new();
    g_signal_connect(ucm_, (std::string("script-message-received::") + kWebKitMessageHandler).c_str(),
                     G_CALLBACK(&Signals::script_message), this);
    if (!webkit_user_content_manager_register_script_message_handler(ucm_, kWebKitMessageHandler, nullptr)) {
        if (error) *error = L"WebKitGTK refused the message handler.";
        return false;
    }
    timings_.environment_ms = since_start_ms();

    // 4. Web view.
    view_ = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
                                         "web-context", context_,
                                         "network-session", session_,
                                         "user-content-manager", ucm_,
                                         nullptr));
    WebKitSettings* s = webkit_web_view_get_settings(view_);
    webkit_settings_set_enable_javascript(s, TRUE);
    webkit_settings_set_javascript_can_open_windows_automatically(s, FALSE);
    webkit_settings_set_javascript_can_access_clipboard(s, FALSE);
    webkit_settings_set_enable_developer_extras(s, cfg_.devtools ? TRUE : FALSE);
    webkit_settings_set_allow_file_access_from_file_urls(s, FALSE);
    webkit_settings_set_allow_universal_access_from_file_urls(s, FALSE);
    webkit_settings_set_allow_modal_dialogs(s, FALSE);
    webkit_settings_set_enable_back_forward_navigation_gestures(s, FALSE);
    webkit_settings_set_enable_media_stream(s, FALSE);
    webkit_settings_set_enable_webrtc(s, FALSE);
    webkit_settings_set_enable_encrypted_media(s, FALSE);
    // Diagnostics: with --devtools, or ARNDAY_WEBKIT_CONSOLE=1, the page's
    // console messages go to stdout (never in production by default).
    const char* console_env = std::getenv("ARNDAY_WEBKIT_CONSOLE");
    if (cfg_.devtools || (console_env && std::strcmp(console_env, "1") == 0)) {
        webkit_settings_set_enable_write_console_messages_to_stdout(s, TRUE);
    }

    const GdkRGBA bg{15.0f / 255.0f, 17.0f / 255.0f, 21.0f / 255.0f, 1.0f};
    webkit_web_view_set_background_color(view_, &bg);

    g_signal_connect(view_, "decide-policy", G_CALLBACK(&Signals::decide_policy), this);
    g_signal_connect(view_, "load-changed", G_CALLBACK(&Signals::load_changed), this);
    g_signal_connect(view_, "load-failed", G_CALLBACK(&Signals::load_failed), this);
    g_signal_connect(view_, "permission-request", G_CALLBACK(&Signals::permission), this);
    g_signal_connect(view_, "context-menu", G_CALLBACK(&Signals::context_menu), this);
    g_signal_connect(view_, "script-dialog", G_CALLBACK(&Signals::script_dialog), this);
    g_signal_connect(view_, "run-file-chooser", G_CALLBACK(&Signals::file_chooser), this);
    g_signal_connect(view_, "enter-fullscreen", G_CALLBACK(&Signals::refuse), this);
    g_signal_connect(view_, "show-notification", G_CALLBACK(&Signals::refuse), this);
    g_signal_connect(view_, "authenticate", G_CALLBACK(&Signals::authenticate), this);
    g_signal_connect(view_, "web-process-terminated", G_CALLBACK(&Signals::web_process_terminated), this);

    gtk_window_set_child(GTK_WINDOW(window_), GTK_WIDGET(view_));
    gtk_window_present(GTK_WINDOW(window_));
    timings_.controller_ms = since_start_ms();

    const std::string url = origin_ + "/" + wide_to_utf8(cfg_.start_page);
    webkit_web_view_load_uri(view_, url.c_str());
    return true;
}

void WebKitGtkShell::serve(WebKitURISchemeRequest* request) {
    auto refuse = [&](int code, const char* text) {
        ++refused_resources_;
        GError* e = g_error_new_literal(G_IO_ERROR, code, text);
        webkit_uri_scheme_request_finish_error(request, e);
        g_error_free(e);
    };
    const char* method = webkit_uri_scheme_request_get_http_method(request);
    if (method && std::strcmp(method, "GET") != 0) return refuse(G_IO_ERROR_PERMISSION_DENIED, "method not allowed");
    const char* uri = webkit_uri_scheme_request_get_uri(request);
    const std::filesystem::path file = resolve_content_path(content_root_, host_, uri ? uri : "");
    std::error_code ec;
    if (file.empty() || !std::filesystem::is_regular_file(file, ec)) return refuse(G_IO_ERROR_NOT_FOUND, "not found");

    gchar* data = nullptr;
    gsize len = 0;
    if (!g_file_get_contents(file.c_str(), &data, &len, nullptr)) return refuse(G_IO_ERROR_NOT_FOUND, "not readable");
    GBytes* bytes = g_bytes_new_take(data, len);
    GInputStream* stream = g_memory_input_stream_new_from_bytes(bytes);
    g_bytes_unref(bytes);

    WebKitURISchemeResponse* resp = webkit_uri_scheme_response_new(stream, static_cast<gint64>(len));
    g_object_unref(stream);
    webkit_uri_scheme_response_set_status(resp, 200, nullptr);
    webkit_uri_scheme_response_set_content_type(resp, std::string(content_type_for(file)).c_str());
    SoupMessageHeaders* h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
    // With custom HTTP headers set, WebKit takes the MIME type from them, so
    // Content-Type has to be among them or nosniff refuses the scripts.
    soup_message_headers_append(h, "Content-Type", std::string(content_type_for(file)).c_str());
    soup_message_headers_append(h, "X-Content-Type-Options", "nosniff");
    soup_message_headers_append(h, "Cache-Control", "no-store");
    soup_message_headers_append(h, "Referrer-Policy", "no-referrer");
    webkit_uri_scheme_response_set_http_headers(resp, h);   // takes ownership
    webkit_uri_scheme_request_finish_with_response(request, resp);
    g_object_unref(resp);
}

void WebKitGtkShell::post_json(const std::string& json_utf8) {
    if (closing_ || !view_) return;
    if (!g_utf8_validate(json_utf8.data(), static_cast<gssize>(json_utf8.size()), nullptr)) return;
    GVariantDict dict;
    g_variant_dict_init(&dict, nullptr);
    g_variant_dict_insert_value(&dict, "json", g_variant_new_string(json_utf8.c_str()));
    GVariant* args = g_variant_dict_end(&dict);   // floating; consumed by the call
    webkit_web_view_call_async_javascript_function(view_, kDeliverBody, -1, args, nullptr, nullptr, nullptr,
                                                   &Signals::js_done, nullptr);
}

void WebKitGtkShell::wake() {
    // Any thread. g_idle_add_full is thread-safe (default main context).
    const std::shared_ptr<WakeState> st = wake_;
    if (!st->pump_pending.exchange(true)) {
        g_idle_add_full(G_PRIORITY_DEFAULT, &Signals::idle_pump, new std::shared_ptr<WakeState>(st),
                        &Signals::free_hold);
    }
}

void WebKitGtkShell::close() {
    g_idle_add_full(G_PRIORITY_DEFAULT, &Signals::idle_close, new std::shared_ptr<WakeState>(wake_),
                    &Signals::free_hold);
}

void WebKitGtkShell::begin_close() {
    if (closing_) return;
    closing_ = true;
    // 1. Backend first: stops the engine and joins its worker, so no thread
    //    can call wake() or post anything afterwards.
    if (cb_.on_closing) cb_.on_closing();
    // 2. No more page -> host messages.
    if (ucm_) {
        g_signal_handlers_disconnect_by_data(ucm_, this);
        webkit_user_content_manager_unregister_script_message_handler(ucm_, kWebKitMessageHandler, nullptr);
    }
}

int WebKitGtkShell::run() {
    if (!loop_ || !window_) return 1;
    g_main_loop_run(loop_);
    // One shell runs once: drop the web view, its context (the web processes)
    // and its network session (the network process) so WebKit's helper
    // processes exit now, not when this object is destroyed. Then let WebKit
    // finish tearing down (process termination messages).
    release();
    // WebKit ends its helper processes from this main context, so keep
    // iterating it until they are gone (at most 5 s).
    GMainContext* ctx = g_main_context_default();
    const auto t0 = std::chrono::steady_clock::now();
    const auto until = t0 + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until) {
        while (g_main_context_iteration(ctx, FALSE)) {
        }
        if (webkit_child_processes() == 0) {
            timings_.helpers_exit_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            break;
        }
        g_usleep(20 * 1000);
    }
    while (g_main_context_iteration(ctx, FALSE)) {
    }
    return async_error_.empty() ? 0 : 3;
}

void WebKitGtkShell::destroy_view() {
    if (window_) gtk_window_destroy(GTK_WINDOW(window_));
}

} // namespace arnday::shell
