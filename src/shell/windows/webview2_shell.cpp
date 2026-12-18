// SPDX-License-Identifier: MIT
//
// webview2_shell.cpp — Windows IWebShell (M2).
//
// Security posture of the web view (defence in depth; ShellBridge validates
// every command independently of all of this):
//   * content only from a virtual host mapped to the frontend folder;
//   * top-level and frame navigation restricted to that origin;
//   * new windows, downloads and every permission request (camera,
//     microphone, location, notifications, clipboard, ...) refused;
//   * no host objects (no injected native API), no default context menu,
//     no browser accelerator keys, zoom, swipe navigation, autofill or
//     password saving; DevTools only when explicitly requested;
//   * messages are forwarded with the sending document's URI so the bridge
//     can check the origin; nothing is posted to the page after closing.
//
// Lifetime: everything WebView2 runs on the UI thread that called create().
// On WM_CLOSE the backend is stopped first (callbacks.on_closing), then the
// controller is closed and released, then the window is destroyed.

#include "webview2_shell.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cwchar>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace arnday::shell {

namespace {

constexpr UINT WM_APP_PUMP = WM_APP + 0x51;
constexpr wchar_t kWindowClass[] = L"ARNdayShellWindow";

std::wstring to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string to_utf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int len = static_cast<int>(wcslen(w));
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring hr_text(HRESULT hr) {
    wchar_t buf[32];
    swprintf(buf, 32, L"0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

double process_age_ms() {
    FILETIME create{}, exit_{}, kernel{}, user{}, now{};
    GetProcessTimes(GetCurrentProcess(), &create, &exit_, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    ULARGE_INTEGER c{{create.dwLowDateTime, create.dwHighDateTime}};
    ULARGE_INTEGER n{{now.dwLowDateTime, now.dwHighDateTime}};
    return static_cast<double>(n.QuadPart - c.QuadPart) / 10000.0;
}

} // namespace

WebView2Shell::~WebView2Shell() {
    if (controller_) controller_->Close();
    webview_.Reset();
    controller_.Reset();
    env_.Reset();
    if (hwnd_) {
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

double WebView2Shell::since_start_ms() const {
    return process_start_offset_ms_
        + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count();
}

bool WebView2Shell::create(const WebShellConfig& config, WebShellCallbacks callbacks, std::wstring* error) {
    cfg_ = config;
    cb_ = std::move(callbacks);
    start_ = std::chrono::steady_clock::now();
    process_start_offset_ms_ = process_age_ms();
    origin_ = L"https://" + cfg_.virtual_host;

    // 1. The runtime must already be installed; nothing is downloaded here.
    LPWSTR version = nullptr;
    const HRESULT vhr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &version);
    if (FAILED(vhr) || !version) {
        if (error) {
            *error = L"The Microsoft Edge WebView2 Runtime is not installed (" + hr_text(vhr) + L").\n\n"
                     L"ARNday needs it to show its interface. It is part of Windows 11 and of current "
                     L"Windows 10 updates; it can also be installed from Microsoft's WebView2 page.";
        }
        return false;
    }
    runtime_version_ = version;
    CoTaskMemFree(version);

    if (!std::filesystem::exists(cfg_.content_dir / "index.html")) {
        if (error) *error = L"The ARNday interface files are missing:\n" + cfg_.content_dir.wstring();
        return false;
    }

    // 2. Window (not activated twice; per-monitor DPI aware via the manifest/process).
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = &WebView2Shell::wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(15, 17, 21));
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);
    const UINT dpi = GetDpiForSystem();
    hwnd_ = CreateWindowExW(0, kWindowClass, cfg_.window_title.c_str(), WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT,
                            MulDiv(cfg_.width, static_cast<int>(dpi), 96),
                            MulDiv(cfg_.height, static_cast<int>(dpi), 96),
                            nullptr, nullptr, inst, this);
    if (!hwnd_) {
        if (error) *error = L"Could not create the main window.";
        return false;
    }
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    UpdateWindow(hwnd_);
    timings_.window_ms = since_start_ms();

    // 3. Environment (asynchronous; continues in on_environment).
    std::error_code ec;
    std::filesystem::create_directories(cfg_.user_data_dir, ec);
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, cfg_.user_data_dir.empty() ? nullptr : cfg_.user_data_dir.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT r, ICoreWebView2Environment* env) { return on_environment(r, env); }).Get());
    if (FAILED(hr)) {
        if (error) *error = L"WebView2 could not be initialised (" + hr_text(hr) + L").";
        return false;
    }
    return true;
}

void WebView2Shell::fail_async(const std::wstring& what, HRESULT hr) {
    async_error_ = what + L" (" + hr_text(hr) + L")";
    MessageBoxW(hwnd_, async_error_.c_str(), L"ARNday", MB_OK | MB_ICONERROR);
    close();
}

HRESULT WebView2Shell::on_environment(HRESULT result, ICoreWebView2Environment* env) {
    if (closing_) return S_OK;
    if (FAILED(result) || !env) {
        fail_async(L"WebView2 environment creation failed", result);
        return S_OK;
    }
    env_ = env;
    timings_.environment_ms = since_start_ms();
    return env_->CreateCoreWebView2Controller(hwnd_,
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [this](HRESULT r, ICoreWebView2Controller* c) { return on_controller(r, c); }).Get());
}

HRESULT WebView2Shell::on_controller(HRESULT result, ICoreWebView2Controller* controller) {
    if (closing_) {
        if (controller) controller->Close();
        return S_OK;
    }
    if (FAILED(result) || !controller) {
        fail_async(L"WebView2 controller creation failed", result);
        return S_OK;
    }
    controller_ = controller;
    controller_->get_CoreWebView2(&webview_);
    timings_.controller_ms = since_start_ms();

    ComPtr<ICoreWebView2Controller2> c2;
    if (SUCCEEDED(controller_.As(&c2))) {
        c2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{255, 15, 17, 21});
    }
    RECT rc;
    GetClientRect(hwnd_, &rc);
    controller_->put_Bounds(rc);

    configure_settings();
    register_handlers();

    ComPtr<ICoreWebView2_3> w3;
    if (FAILED(webview_.As(&w3))) {
        fail_async(L"This WebView2 Runtime is too old (no virtual host mapping)", E_NOINTERFACE);
        return S_OK;
    }
    w3->SetVirtualHostNameToFolderMapping(cfg_.virtual_host.c_str(), cfg_.content_dir.c_str(),
                                          COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
    const std::wstring url = origin_ + L"/" + cfg_.start_page;
    webview_->Navigate(url.c_str());
    return S_OK;
}

void WebView2Shell::configure_settings() {
    ComPtr<ICoreWebView2Settings> s;
    if (FAILED(webview_->get_Settings(&s))) return;
    s->put_IsScriptEnabled(TRUE);
    s->put_IsWebMessageEnabled(TRUE);
    s->put_AreHostObjectsAllowed(FALSE);          // no native objects injected into the page
    s->put_AreDevToolsEnabled(cfg_.devtools ? TRUE : FALSE);
    s->put_AreDefaultContextMenusEnabled(cfg_.devtools ? TRUE : FALSE);
    s->put_AreDefaultScriptDialogsEnabled(FALSE);
    s->put_IsStatusBarEnabled(FALSE);
    s->put_IsZoomControlEnabled(FALSE);
    s->put_IsBuiltInErrorPageEnabled(TRUE);
    ComPtr<ICoreWebView2Settings3> s3;
    if (SUCCEEDED(s.As(&s3))) s3->put_AreBrowserAcceleratorKeysEnabled(cfg_.devtools ? TRUE : FALSE);
    ComPtr<ICoreWebView2Settings4> s4;
    if (SUCCEEDED(s.As(&s4))) {
        s4->put_IsPasswordAutosaveEnabled(FALSE);
        s4->put_IsGeneralAutofillEnabled(FALSE);
    }
    ComPtr<ICoreWebView2Settings5> s5;
    if (SUCCEEDED(s.As(&s5))) s5->put_IsPinchZoomEnabled(FALSE);
    ComPtr<ICoreWebView2Settings6> s6;
    if (SUCCEEDED(s.As(&s6))) s6->put_IsSwipeNavigationEnabled(FALSE);
}

bool WebView2Shell::allowed_uri(const wchar_t* uri) const {
    if (!uri) return false;
    const std::size_t n = origin_.size();
    if (wcsncmp(uri, origin_.c_str(), n) != 0) return false;
    return uri[n] == L'\0' || uri[n] == L'/';
}

void WebView2Shell::register_handlers() {
    EventRegistrationToken tok{};

    // Top-level navigation: only our origin.
    webview_->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) -> HRESULT {
            LPWSTR uri = nullptr;
            a->get_Uri(&uri);
            if (!allowed_uri(uri)) {
                a->put_Cancel(TRUE);
                ++blocked_navigations_;
            } else if (cb_.on_navigation_starting) {
                cb_.on_navigation_starting();   // the current document is going away
            }
            CoTaskMemFree(uri);
            return S_OK;
        }).Get(), &tok);

    // Frames (iframes) too.
    webview_->add_FrameNavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) -> HRESULT {
            LPWSTR uri = nullptr;
            a->get_Uri(&uri);
            if (!allowed_uri(uri)) {
                a->put_Cancel(TRUE);
                ++blocked_navigations_;
            }
            CoTaskMemFree(uri);
            return S_OK;
        }).Get(), &tok);

    webview_->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* a) -> HRESULT {
            BOOL ok = FALSE;
            a->get_IsSuccess(&ok);
            if (timings_.navigation_ms < 0) timings_.navigation_ms = since_start_ms();
            if (cb_.on_navigation_completed) cb_.on_navigation_completed(ok == TRUE);
            return S_OK;
        }).Get(), &tok);

    // No pop-ups or new windows.
    webview_->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* a) -> HRESULT {
            a->put_Handled(TRUE);
            ++blocked_navigations_;
            return S_OK;
        }).Get(), &tok);

    // No permission is ever granted (camera, microphone, geolocation, ...).
    webview_->add_PermissionRequested(Callback<ICoreWebView2PermissionRequestedEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* a) -> HRESULT {
            a->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            ++denied_permissions_;
            return S_OK;
        }).Get(), &tok);

    // No downloads.
    ComPtr<ICoreWebView2_4> w4;
    if (SUCCEEDED(webview_.As(&w4))) {
        w4->add_DownloadStarting(Callback<ICoreWebView2DownloadStartingEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* a) -> HRESULT {
                a->put_Cancel(TRUE);
                ++blocked_navigations_;
                return S_OK;
            }).Get(), &tok);
    }

    // Web messages: forwarded with the sender's URI; the bridge decides.
    webview_->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
            if (closing_ || !cb_.on_message) return S_OK;
            LPWSTR source = nullptr;
            LPWSTR json = nullptr;
            a->get_Source(&source);
            if (SUCCEEDED(a->get_WebMessageAsJson(&json)) && json) {
                const std::string src = to_utf8(source);
                std::string body = to_utf8(json);
                cb_.on_message(body, src);
                // M3: a message may carry an API key (secrets.set_api_key);
                // wipe both copies we own before the memory is released.
                if (!body.empty()) SecureZeroMemory(body.data(), body.size());
                SecureZeroMemory(json, wcslen(json) * sizeof(wchar_t));
            }
            CoTaskMemFree(json);
            CoTaskMemFree(source);
            return S_OK;
        }).Get(), &tok);

    // A crashed renderer is reloaded; a dead browser process ends the app.
    webview_->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
        [this](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* a) -> HRESULT {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
            a->get_ProcessFailedKind(&kind);
            if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
                fail_async(L"The WebView2 browser process exited unexpectedly", E_FAIL);
            } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED
                       || kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
                if (webview_) webview_->Reload();   // the page sends app.ready again
            }
            return S_OK;
        }).Get(), &tok);
}

void WebView2Shell::post_json(const std::string& json_utf8) {
    if (closing_ || !webview_) return;
    const std::wstring w = to_wide(json_utf8);
    webview_->PostWebMessageAsJson(w.c_str());
}

void WebView2Shell::wake() {
    // Any thread. Coalesced: at most one pump message is queued at a time.
    if (!wake_pending_.exchange(true)) {
        if (!hwnd_ || !PostMessageW(hwnd_, WM_APP_PUMP, 0, 0)) wake_pending_.store(false);
    }
}

void WebView2Shell::set_web_visible(bool visible) {
    if (!controller_ || visible == web_visible_) return;
    web_visible_ = visible;
    controller_->put_IsVisible(visible ? TRUE : FALSE);   // lets Chromium stop rendering (M0)
}

int WebView2Shell::run() {
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return static_cast<int>(m.wParam);
}

void WebView2Shell::close() {
    if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
}

LRESULT CALLBACK WebView2Shell::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        auto* created = static_cast<WebView2Shell*>(cs->lpCreateParams);
        created->hwnd_ = hwnd;   // CreateWindowExW has not returned yet
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
    }
    auto* self = reinterpret_cast<WebView2Shell*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->handle(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT WebView2Shell::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_PUMP:
        wake_pending_.store(false);
        if (!closing_ && cb_.on_pump) cb_.on_pump();
        return 0;
    case WM_SIZE:
        if (controller_) {
            if (wp == SIZE_MINIMIZED) {
                set_web_visible(false);
            } else {
                RECT rc;
                GetClientRect(hwnd_, &rc);
                controller_->put_Bounds(rc);
                set_web_visible(true);
            }
        }
        return 0;
    case WM_CLOSE:
        if (!closing_) {
            closing_ = true;
            // 1. Backend first: stops the engine and joins its worker, so no
            //    thread can call wake() or post anything afterwards.
            if (cb_.on_closing) cb_.on_closing();
            // 2. Then the web view.
            if (controller_) controller_->Close();
            webview_.Reset();
            controller_.Reset();
            env_.Reset();
        }
        DestroyWindow(hwnd_);
        return 0;
    case WM_DESTROY:
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        hwnd_ = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace arnday::shell
