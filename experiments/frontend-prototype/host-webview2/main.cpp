// SPDX-License-Identifier: MIT
//
// orb_host_webview2 — isolated C++ test host for the ARNday orb prototype.
//
// It stands in for the future ARNday backend and is NOT the ARNday backend:
//   * an "audio" thread produces normalised input/output levels at 50 Hz,
//     the way the real C++ audio layer will;
//   * the UI thread forwards them to the page with PostWebMessageAsJson;
//   * a state script drives idle / listening / thinking / speaking / interrupted;
//   * it records start-up milestones and C++ <-> JS round-trip latency.
//
// Security model exercised here (what the real shell would keep):
//   * content comes only from a virtual host mapped to the local dist/ folder
//     (https://arnday-orb.local), never from the network;
//   * every navigation to another origin is cancelled;
//   * web messages are accepted only from that origin;
//   * no host objects are exposed to script, default context menus are off,
//     DevTools are off unless --devtools is passed.
//
// Usage:
//   orb_host_webview2.exe [--seconds N] [--script cycle|idle|listening|thinking|speaking]
//                         [--query "quality=auto&idlecap=30"] [--page index.html|blank.html]
//                         [--log path.jsonl] [--width W --height H] [--devtools]

#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <wrl.h>

#include <WebView2.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT WM_APP_LEVEL = WM_APP + 1;
constexpr UINT_PTR TIMER_SCRIPT = 1;
constexpr UINT_PTR TIMER_PING = 2;
constexpr UINT_PTR TIMER_EXIT = 3;
constexpr UINT_PTR TIMER_HIDE = 4;
constexpr UINT_PTR TIMER_SHOW = 5;
constexpr UINT_PTR TIMER_PROTOCOL_REPORT = 6;
constexpr size_t kMaxInboundMessageChars = 64 * 1024;
// Virtual host for the local dist/ folder. Overridable with --hostname for the
// start-up experiment (".local" is the mDNS TLD; see README, start-up section).
std::wstring kHostStr = L"arnday-orb.example";
std::wstring kOriginStr = L"https://arnday-orb.example/";
#define kHost kHostStr.c_str()
#define kOrigin kOriginStr.c_str()

// ----------------------------------------------------------------- options
struct Options {
    int seconds = 0;                 // 0 = run until closed
    std::wstring script = L"cycle";
    std::wstring query;
    std::wstring page = L"index.html";
    std::wstring log;
    int width = 900;
    int height = 560;
    bool devtools = false;
    std::wstring dist;               // folder mapped to the virtual host
    std::wstring userData;           // WebView2 profile folder (default under LOCALAPPDATA)
    int hideEvery = 0;               // seconds between automatic hide/show cycles (0 = off)
    int hideFor = 0;                 // seconds the window stays hidden
    std::wstring hideMode = L"alternate"; // minimize | hide | alternate
    int x = -1;                      // window position (physical px); -1 = bottom-right corner
    int y = -1;
};

Options parse_options() {
    Options o;
#ifdef ARNDAY_ORB_DIST_DIR
    o.dist = ARNDAY_ORB_DIST_DIR;
#endif
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--seconds") o.seconds = _wtoi(next().c_str());
        else if (a == L"--script") o.script = next();
        else if (a == L"--query") o.query = next();
        else if (a == L"--page") o.page = next();
        else if (a == L"--log") o.log = next();
        else if (a == L"--width") o.width = _wtoi(next().c_str());
        else if (a == L"--height") o.height = _wtoi(next().c_str());
        else if (a == L"--dist") o.dist = next();
        else if (a == L"--devtools") o.devtools = true;
        else if (a == L"--hostname") { kHostStr = next(); kOriginStr = L"https://" + kHostStr + L"/"; }
        else if (a == L"--user-data") o.userData = next();
        else if (a == L"--hide-every") o.hideEvery = _wtoi(next().c_str());
        else if (a == L"--hide-for") o.hideFor = _wtoi(next().c_str());
        else if (a == L"--hide-mode") o.hideMode = next();
        else if (a == L"--x") o.x = _wtoi(next().c_str());
        else if (a == L"--y") o.y = _wtoi(next().c_str());
    }
    LocalFree(argv);
    return o;
}

// ------------------------------------------------------------------ timing
double epoch_ms_now() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u{ { ft.dwLowDateTime, ft.dwHighDateTime } };
    return static_cast<double>(u.QuadPart - 116444736000000000ULL) / 10000.0;
}

double process_start_epoch_ms() {
    FILETIME create, exit_, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &create, &exit_, &kernel, &user);
    ULARGE_INTEGER u{ { create.dwLowDateTime, create.dwHighDateTime } };
    return static_cast<double>(u.QuadPart - 116444736000000000ULL) / 10000.0;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// Tiny field extractor for the few numbers the host needs from page JSON.
bool json_number(const std::wstring& json, const wchar_t* key, double& out) {
    std::wstring k = L"\"";
    k += key;
    k += L"\":";
    size_t p = json.find(k);
    if (p == std::wstring::npos) return false;
    out = wcstod(json.c_str() + p + k.size(), nullptr);
    return true;
}

// ------------------------------------------------------------------ logging
class Log {
public:
    explicit Log(const std::wstring& path) {
        if (!path.empty()) out_.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
    }
    void line(const std::string& json) {
        std::lock_guard lock(m_);
        if (out_) { out_ << json << '\n'; out_.flush(); }
        std::fputs(json.c_str(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
private:
    std::mutex m_;
    std::ofstream out_;
};

// -------------------------------------------------- simulated audio layer
// Same idea as src/audio/level-generator.ts: syllables at 3-6 Hz grouped into
// words with pauses. Runs on its own thread like a real capture callback.
class SpeechEnvelope {
public:
    explicit SpeechEnvelope(unsigned seed, double floor, double loud)
        : rng_(seed), floor_(floor), loud_(loud) {}
    double next(double dt) {
        std::uniform_real_distribution<double> u(0.0, 1.0);
        if (pause_ > 0) { pause_ -= dt; return floor_ * (0.5 + u(rng_)); }
        if (left_ <= 0) {
            if (syl_ <= 0) {
                if (u(rng_) < 0.35) { pause_ = 0.12 + u(rng_) * 0.45; return floor_; }
                syl_ = 1 + static_cast<int>(u(rng_) * 4);
            }
            --syl_;
            dur_ = 1.0 / (3.0 + u(rng_) * 3.0);
            left_ = dur_;
            peak_ = loud_ * (0.45 + u(rng_) * 0.55);
        }
        left_ -= dt;
        double phase = 1.0 - std::max(left_, 0.0) / dur_;
        double v = floor_ + peak_ * std::sin(3.14159265358979 * phase) * (0.9 + 0.2 * u(rng_));
        return std::clamp(v, 0.0, 1.0);
    }
private:
    std::mt19937 rng_;
    double floor_, loud_;
    double pause_ = 0, left_ = 0, dur_ = 0.2, peak_ = 0;
    int syl_ = 0;
};

// ------------------------------------------------------------------- state
struct App {
    Options opt;
    std::unique_ptr<Log> log;
    HWND hwnd = nullptr;
    ComPtr<ICoreWebView2Environment> env;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> webview;
    double startEpoch = 0;
    std::atomic<int> state{0};           // index into kStates
    std::atomic<bool> running{true};
    std::thread audio;
    size_t scriptIndex = 0;
    int pingId = 0;
    std::vector<double> pingSent = std::vector<double>(100000, 0.0);
    bool firstFrameLogged = false;
    long long levelMessages = 0;
    long long levelsSkippedHidden = 0;
    bool webVisible = true;          // what we last told WebView2 (put_IsVisible)
    int hideCount = 0;
    int protocolSentInvalid = 0;
    int protocolSentValid = 0;
};
App g;

const wchar_t* kStates[] = { L"idle", L"listening", L"thinking", L"speaking", L"interrupted" };
struct Step { int state; UINT ms; };
const Step kCycle[] = { {0, 4000}, {1, 5000}, {2, 3500}, {3, 6000}, {4, 1500}, {1, 3000}, {2, 2500}, {3, 5000} };
// Long-run soak (~9 min per cycle): long phases of every state (so idle really
// reaches its capped 20 fps mode and memory per state can be judged) plus three
// rounds of quick transitions.
const Step kSoak[] = {
    {0, 240000},
    {1, 5000}, {2, 3500}, {3, 6000}, {4, 1500}, {1, 3000}, {2, 2500}, {3, 5000},
    {0, 4000}, {1, 5000}, {2, 3500}, {3, 6000}, {4, 1500}, {1, 3000}, {2, 2500}, {3, 5000},
    {0, 4000}, {1, 5000}, {2, 3500}, {3, 6000}, {4, 1500}, {1, 3000}, {2, 2500}, {3, 5000},
    {3, 120000}, {4, 1500}, {1, 60000}, {2, 30000}, {3, 20000}, {4, 1500},
};

void log_event(const char* name, double extra = -1, const char* extraKey = nullptr) {
    char buf[256];
    double t = epoch_ms_now() - g.startEpoch;
    if (extraKey) std::snprintf(buf, sizeof buf, "{\"host\":\"%s\",\"tMs\":%.1f,\"%s\":%.3f}", name, t, extraKey, extra);
    else std::snprintf(buf, sizeof buf, "{\"host\":\"%s\",\"tMs\":%.1f}", name, t);
    g.log->line(buf);
}

void post_json(const std::wstring& json) {
    if (g.webview) g.webview->PostWebMessageAsJson(json.c_str());
}

void send_state(int s) {
    g.state = s;
    post_json(std::wstring(L"{\"type\":\"state\",\"state\":\"") + kStates[s] + L"\"}");
}

// --------------------------------------------------- visibility (ShellBridge)
// WebView2 does not pause on its own when the parent window is minimised or
// hidden: the host must call put_IsVisible(FALSE). The page then receives
// visibilitychange (=> the orb engine pauses) and Chromium stops producing
// frames for it. While hidden, the bridge also stops forwarding audio levels
// (nobody can see them); state changes are still forwarded so the orb shows
// the right state the moment it reappears.
void set_web_visible(bool visible) {
    if (!g.controller || visible == g.webVisible) return;
    g.webVisible = visible;
    g.controller->put_IsVisible(visible ? TRUE : FALSE);
    log_event(visible ? "web-visible" : "web-hidden");
}

void send_display_refresh() {
    HMONITOR mon = MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
        && dm.dmDisplayFrequency > 1) {
        post_json(L"{\"type\":\"display\",\"refreshHz\":" + std::to_wstring(dm.dmDisplayFrequency) + L"}");
        log_event("display-refresh", static_cast<double>(dm.dmDisplayFrequency), "hz");
    }
}

// Sends malformed / hostile / flooding messages and records how many invalid
// ones were sent; the page's stats report how many it rejected.
void run_protocol_test() {
    const wchar_t* invalid[] = {
        L"{\"type\":\"eval\",\"code\":\"alert(1)\"}",
        L"{\"type\":\"exec\",\"cmd\":\"calc.exe\"}",
        L"{\"type\":\"navigate\",\"url\":\"https://evil.example\"}",
        L"{\"type\":\"innerHTML\",\"html\":\"<img src=x onerror=alert(1)>\"}",
        L"{\"type\":\"state\",\"state\":\"dancing\"}",
        L"{\"type\":\"state\"}",
        L"{\"type\":\"State\",\"state\":\"idle\"}",
        L"{\"type\":\"level\",\"channel\":\"input\",\"value\":1.5}",
        L"{\"type\":\"level\",\"channel\":\"input\",\"value\":-0.1}",
        L"{\"type\":\"level\",\"channel\":\"input\",\"value\":\"0.5\"}",
        L"{\"type\":\"level\",\"channel\":\"side\",\"value\":0.5}",
        L"{\"type\":\"level\",\"channel\":\"output\"}",
        L"{\"type\":\"quality\",\"quality\":\"ultra\"}",
        L"{\"type\":\"motion\",\"mode\":\"crazy\"}",
        L"{\"type\":\"display\",\"refreshHz\":0}",
        L"{\"type\":\"idleFpsCap\",\"fps\":100000}",
        L"{\"type\":\"ping\",\"id\":-5}",
        L"{\"__proto__\":{\"type\":\"state\",\"state\":\"speaking\"}}",
        L"[1,2,3]",
        L"null",
        L"42",
        L"\"just a string\"",
        L"{}",
    };
    send_state(1); // listening
    for (const wchar_t* m : invalid) { post_json(m); ++g.protocolSentInvalid; }
    std::wstring huge = L"{\"type\":\"state\",\"state\":\"" + std::wstring(100000, L'x') + L"\"}";
    post_json(huge); ++g.protocolSentInvalid;
    g.webview->PostWebMessageAsString(L"not json at all"); ++g.protocolSentInvalid;
    // Flood: 5000 valid level messages in one burst (e.g. a backend flushing a backlog).
    for (int i = 0; i < 5000; ++i) {
        wchar_t buf[96];
        swprintf(buf, 96, L"{\"type\":\"level\",\"channel\":\"input\",\"value\":%.3f}", (i % 100) / 100.0);
        post_json(buf);
        ++g.protocolSentValid;
    }
    // Valid message carrying an extra __proto__ payload: must apply, must not pollute.
    post_json(L"{\"type\":\"state\",\"state\":\"speaking\",\"__proto__\":{\"polluted\":true}}");
    g.state = 3;
    ++g.protocolSentValid;
    log_event("protocol-test-sent", static_cast<double>(g.protocolSentInvalid), "invalid");
    SetTimer(g.hwnd, TIMER_PROTOCOL_REPORT, 3000, nullptr);
}

void run_script_step() {
    if (g.opt.script == L"soak") {
        const Step& st = kSoak[g.scriptIndex % (sizeof kSoak / sizeof kSoak[0])];
        ++g.scriptIndex;
        send_state(st.state);
        SetTimer(g.hwnd, TIMER_SCRIPT, st.ms, nullptr);
        return;
    }
    if (g.opt.script == L"cycle") {
        const Step& st = kCycle[g.scriptIndex % (sizeof kCycle / sizeof kCycle[0])];
        ++g.scriptIndex;
        send_state(st.state);
        SetTimer(g.hwnd, TIMER_SCRIPT, st.ms, nullptr);
        return;
    }
    for (int i = 0; i < 5; ++i) {
        if (g.opt.script == kStates[i]) { send_state(i); return; }
    }
}

void audio_thread_main() {
    // 50 Hz, like a 20 ms audio analysis block.
    SpeechEnvelope in(11, 0.04, 0.8), out(29, 0.0, 0.95);
    auto next = std::chrono::steady_clock::now();
    while (g.running) {
        next += std::chrono::milliseconds(20);
        std::this_thread::sleep_until(next);
        int s = g.state;
        double vin = in.next(0.02), vout = out.next(0.02);
        if (s == 1) PostMessage(g.hwnd, WM_APP_LEVEL, 0, static_cast<LPARAM>(vin * 10000));
        else if (s == 3) PostMessage(g.hwnd, WM_APP_LEVEL, 1, static_cast<LPARAM>(vout * 10000));
    }
}

void on_web_message(const std::wstring& json) {
    double v = 0;
    if (json.find(L"\"type\":\"pong\"") != std::wstring::npos && json_number(json, L"id", v)) {
        int id = static_cast<int>(v);
        if (id >= 0 && id < static_cast<int>(g.pingSent.size()) && g.pingSent[id] > 0) {
            log_event("rtt", epoch_ms_now() - g.pingSent[id], "ms");
        }
        return;
    }
    if (json.find(L"\"type\":\"first-frame\"") != std::wstring::npos && !g.firstFrameLogged
        && json_number(json, L"epochMs", v)) {
        g.firstFrameLogged = true;
        log_event("first-frame", v - g.startEpoch, "sinceProcessStartMs");
        send_display_refresh();
        if (g.opt.hideEvery > 0 && g.opt.hideFor > 0) {
            SetTimer(g.hwnd, TIMER_HIDE, static_cast<UINT>(g.opt.hideEvery) * 1000u, nullptr);
        }
        if (g.opt.script == L"protocol-test") run_protocol_test();
        else if (g.opt.script != L"none") run_script_step();
        return;
    }
    // Stats and anything else: log verbatim with a host timestamp.
    char head[64];
    std::snprintf(head, sizeof head, "{\"tMs\":%.1f,\"page\":", epoch_ms_now() - g.startEpoch);
    g.log->line(std::string(head) + narrow(json) + "}");
}

void create_webview() {
    std::wstring userData = g.opt.userData;
    wchar_t local[MAX_PATH];
    if (userData.empty() && GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
        userData = std::wstring(local) + L"\\ARNdayOrbPrototype\\WebView2";
    }
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(res) || !env) {
                    log_event("error-environment", res, "hr");
                    PostQuitMessage(2);
                    return S_OK;
                }
                g.env = env;
                log_event("environment-ready");
                return env->CreateCoreWebView2Controller(g.hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT r2, ICoreWebView2Controller* ctl) -> HRESULT {
                            if (FAILED(r2) || !ctl) {
                                log_event("error-controller", r2, "hr");
                                PostQuitMessage(3);
                                return S_OK;
                            }
                            g.controller = ctl;
                            ctl->get_CoreWebView2(&g.webview);
                            log_event("controller-ready");

                            // Transparent background so the orb could float over the desktop later.
                            ComPtr<ICoreWebView2Controller2> c2;
                            if (SUCCEEDED(ctl->QueryInterface(IID_PPV_ARGS(&c2)))) {
                                COREWEBVIEW2_COLOR bg{ 255, 11, 13, 20 };
                                c2->put_DefaultBackgroundColor(bg);
                            }

                            ComPtr<ICoreWebView2Settings> s;
                            g.webview->get_Settings(&s);
                            s->put_AreDevToolsEnabled(g.opt.devtools);
                            s->put_AreDefaultContextMenusEnabled(FALSE);
                            s->put_AreHostObjectsAllowed(FALSE);
                            s->put_IsStatusBarEnabled(FALSE);
                            s->put_IsZoomControlEnabled(FALSE);
                            s->put_IsWebMessageEnabled(TRUE);
                            s->put_IsScriptEnabled(TRUE);

                            RECT rc;
                            GetClientRect(g.hwnd, &rc);
                            ctl->put_Bounds(rc);

                            ComPtr<ICoreWebView2_3> w3;
                            if (FAILED(g.webview.As(&w3))) {
                                log_event("error-no-virtual-host");
                                PostQuitMessage(4);
                                return S_OK;
                            }
                            w3->SetVirtualHostNameToFolderMapping(kHost, g.opt.dist.c_str(),
                                COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);

                            // Only our own origin may load.
                            EventRegistrationToken tok;
                            g.webview->add_NavigationStarting(
                                Callback<ICoreWebView2NavigationStartingEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) -> HRESULT {
                                        LPWSTR uri = nullptr;
                                        a->get_Uri(&uri);
                                        if (!uri || std::wcsncmp(uri, kOrigin, wcslen(kOrigin)) != 0) {
                                            a->put_Cancel(TRUE);
                                            log_event("navigation-blocked");
                                        }
                                        CoTaskMemFree(uri);
                                        return S_OK;
                                    }).Get(), &tok);
                            g.webview->add_NavigationCompleted(
                                Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* a) -> HRESULT {
                                        BOOL ok = FALSE;
                                        a->get_IsSuccess(&ok);
                                        log_event(ok ? "navigation-completed" : "navigation-failed");
                                        if (g.opt.page != L"index.html") {
                                            // Baseline page has no orb; start the clock-driven parts anyway.
                                            log_event("first-frame", epoch_ms_now() - g.startEpoch, "sinceProcessStartMs");
                                        }
                                        return S_OK;
                                    }).Get(), &tok);
                            // Messages are accepted only from our origin.
                            g.webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) -> HRESULT {
                                        LPWSTR src = nullptr;
                                        a->get_Source(&src);
                                        bool trusted = src && std::wcsncmp(src, kOrigin, wcslen(kOrigin)) == 0;
                                        CoTaskMemFree(src);
                                        if (!trusted) { log_event("message-rejected"); return S_OK; }
                                        LPWSTR json = nullptr;
                                        if (SUCCEEDED(a->get_WebMessageAsJson(&json)) && json) {
                                            // The page is also untrusted input for the backend: bound the size.
                                            if (wcslen(json) > kMaxInboundMessageChars) log_event("message-too-large");
                                            else on_web_message(json);
                                        }
                                        CoTaskMemFree(json);
                                        return S_OK;
                                    }).Get(), &tok);

                            std::wstring url = std::wstring(kOrigin) + g.opt.page;
                            std::wstring q = L"source=host&demo=0";
                            if (!g.opt.query.empty()) q += L"&" + g.opt.query;
                            url += L"?" + q;
                            g.webview->Navigate(url.c_str());
                            log_event("navigate");
                            return S_OK;
                        }).Get());
            }).Get());
    if (FAILED(hr)) {
        log_event("error-create-environment", hr, "hr");
        PostQuitMessage(1);
    }
}

LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (g.controller) {
            if (wp == SIZE_MINIMIZED) {
                set_web_visible(false);
            } else {
                RECT rc;
                GetClientRect(h, &rc);
                g.controller->put_Bounds(rc);
                if (IsWindowVisible(h)) set_web_visible(true);
            }
        }
        return 0;
    case WM_SHOWWINDOW:
        // Hidden to the tray (SW_HIDE) or shown again.
        if (!wp) set_web_visible(false);
        else if (!IsIconic(h)) set_web_visible(true);
        return 0;
    case WM_DISPLAYCHANGE:
        send_display_refresh();
        return 0;
    case WM_APP_LEVEL: {
        if (!g.webVisible) { ++g.levelsSkippedHidden; return 0; }
        ++g.levelMessages;
        wchar_t buf[96];
        swprintf(buf, 96, L"{\"type\":\"level\",\"channel\":\"%s\",\"value\":%.4f}",
                 wp == 0 ? L"input" : L"output", static_cast<double>(lp) / 10000.0);
        post_json(buf);
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_SCRIPT) { KillTimer(h, TIMER_SCRIPT); run_script_step(); }
        else if (wp == TIMER_PING) {
            int id = g.pingId++;
            if (id < static_cast<int>(g.pingSent.size())) {
                g.pingSent[id] = epoch_ms_now();
                post_json(L"{\"type\":\"ping\",\"id\":" + std::to_wstring(id) + L"}");
            }
        } else if (wp == TIMER_HIDE) {
            KillTimer(h, TIMER_HIDE);
            bool minimize = g.opt.hideMode == L"minimize"
                || (g.opt.hideMode == L"alternate" && g.hideCount % 2 == 0);
            ++g.hideCount;
            log_event(minimize ? "window-minimize" : "window-hide");
            ShowWindow(h, minimize ? SW_MINIMIZE : SW_HIDE);
            SetTimer(h, TIMER_SHOW, static_cast<UINT>(g.opt.hideFor) * 1000u, nullptr);
        } else if (wp == TIMER_SHOW) {
            KillTimer(h, TIMER_SHOW);
            log_event("window-restore");
            ShowWindow(h, SW_RESTORE);
            ShowWindow(h, SW_SHOW);
            SetTimer(h, TIMER_HIDE, static_cast<UINT>(g.opt.hideEvery) * 1000u, nullptr);
        } else if (wp == TIMER_PROTOCOL_REPORT) {
            KillTimer(h, TIMER_PROTOCOL_REPORT);
            char buf[160];
            std::snprintf(buf, sizeof buf,
                "{\"host\":\"protocol-test-report\",\"tMs\":%.1f,\"sentInvalid\":%d,\"sentValid\":%d}",
                epoch_ms_now() - g.startEpoch, g.protocolSentInvalid, g.protocolSentValid);
            g.log->line(buf);
        } else if (wp == TIMER_EXIT) {
            char buf[160];
            std::snprintf(buf, sizeof buf,
                "{\"host\":\"exit\",\"tMs\":%.1f,\"levelMessages\":%lld,\"levelsSkippedHidden\":%lld,\"hides\":%d}",
                epoch_ms_now() - g.startEpoch, g.levelMessages, g.levelsSkippedHidden, g.hideCount);
            g.log->line(buf);
            DestroyWindow(h);
        }
        return 0;
    case WM_DESTROY:
        g.running = false;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    g.startEpoch = process_start_epoch_ms();
    g.opt = parse_options();
    g.log = std::make_unique<Log>(g.opt.log);
    log_event("main-entered");

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;

    WNDCLASSEXW wc{ sizeof wc };
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(11, 13, 20));
    wc.lpszClassName = L"ARNdayOrbHost";
    RegisterClassExW(&wc);

    UINT dpi = GetDpiForSystem();
    int w = MulDiv(g.opt.width, static_cast<int>(dpi), 96);
    int h = MulDiv(g.opt.height, static_cast<int>(dpi), 96);
    // Long unattended test runs: open in the bottom-right corner of the work
    // area and do not take keyboard focus, so the window does not get in the
    // user's way (and is less likely to be minimised by accident).
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = g.opt.x >= 0 ? g.opt.x : std::max<int>(work.left, work.right - w - 16);
    int y = g.opt.y >= 0 ? g.opt.y : std::max<int>(work.top, work.bottom - h - 16);
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"ARNday orb host (WebView2 prototype)",
                             WS_OVERLAPPEDWINDOW, x, y, w, h,
                             nullptr, nullptr, inst, nullptr);
    (void)show;
    ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(g.hwnd);
    log_event("window-shown");

    create_webview();
    g.audio = std::thread(audio_thread_main);
    SetTimer(g.hwnd, TIMER_PING, 1000, nullptr);
    if (g.opt.seconds > 0) SetTimer(g.hwnd, TIMER_EXIT, static_cast<UINT>(g.opt.seconds) * 1000u, nullptr);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g.running = false;
    if (g.audio.joinable()) g.audio.join();
    if (g.controller) g.controller->Close();
    g.webview.Reset();
    g.controller.Reset();
    g.env.Reset();
    CoUninitialize();
    return 0;
}
