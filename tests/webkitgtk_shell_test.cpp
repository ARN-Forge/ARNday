// SPDX-License-Identifier: MIT
//
// tests/webkitgtk_shell_test.cpp — the Linux IWebShell (WebKitGtkShell, M6)
// without the engine.
//
// Part 1 (no display needed): the scheme handler's path resolution (no path
// traversal, nothing outside the content folder), origin, MIME types and the
// wstring <-> UTF-8 helpers.
//
// Part 2 (needs a display, e.g. `xvfb-run`): a real GTK window + WebKitGTK
// view loads a small test page from the arnday:// scheme and checks, through
// the real transport in both directions:
//   * page -> host messages arrive with the right source URI (origin check);
//   * host -> page JSON is delivered as data (quotes, backslashes,
//     "</script>", U+2028 and non-ASCII survive byte for byte);
//   * the page runs in a secure context with a real origin (sessionStorage);
//   * a traversal request (%2e%2e) and a file outside the folder are refused;
//   * top-level / frame navigation to a foreign origin and window.open are
//     blocked; a reload reports navigation_starting again;
//   * wake() from another thread is coalesced and runs on the UI thread;
//   * close() from another thread runs on_closing exactly once.
// Part 3 (needs a display; only when argv[1] names a built frontend dist/ with
// index.html): the REAL production page loads in the shell under its own CSP
// and its first ShellBridge command (app.ready) arrives over WebKitGtkTransport.
// No backend answers here; the engine-backed end-to-end test is shell_e2e.
//
// Without a display parts 2 and 3 are reported as SKIPPED (exit code 77).

#include "../src/shell/linux/webkitgtk_shell.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
using namespace arnday::shell;

namespace {

int failures = 0;
void check(bool cond, const std::string& what) {
    if (!cond) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

void write_file(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

const std::string kTricky = "quote\" back\\slash </script> line\u2028sep \u00e9\u4e2d\U0001F600 ${x} `tick` '\n";

void unit_tests(const fs::path& root) {
    const fs::path content = root / "content";
    write_file(content / "index.html", "<!doctype html>");
    write_file(content / "sub" / "a.js", "1");
    write_file(root / "secret.txt", "outside");
    fs::create_symlink(root / "secret.txt", content / "link-out.txt");
    const std::string o = "arnday://shell.arnday.example";
    const fs::path canon = fs::canonical(content);

    check(webkit_origin_for("shell.arnday.example") == o, "origin");
    check(resolve_content_path(content, "shell.arnday.example", o + "/index.html") == canon / "index.html", "index");
    check(resolve_content_path(content, "shell.arnday.example", o + "/") == canon / "index.html", "root -> index");
    check(resolve_content_path(content, "shell.arnday.example", o) == canon / "index.html", "bare origin -> index");
    check(resolve_content_path(content, "shell.arnday.example", o + "/sub/a.js?x=1#h") == canon / "sub" / "a.js", "query/fragment");
    check(resolve_content_path(content, "shell.arnday.example", o + "/selftest.html?phase=after-reload") == canon / "selftest.html",
          "missing file still maps inside (existence checked by the handler)");
    const char* refused[] = {
        "/../secret.txt", "/sub/../../secret.txt", "/%2e%2e/secret.txt", "/%2E%2E%2Fsecret.txt", "/sub/%2e%2e/index.html",
        "/./index.html", "//etc/passwd", "/sub/", "/sub", "/a\\b", "/%5c..%5csecret.txt", "/%00index.html", "/%zz", "/%2",
        "/link-out.txt",
    };
    for (const char* r : refused) {
        check(resolve_content_path(content, "shell.arnday.example", o + r).empty() || (std::string(r) == "/sub"),
              std::string("refused: ") + r);
    }
    // "/sub" is a directory: resolves inside, but the handler serves regular files only.
    check(!fs::is_regular_file(resolve_content_path(content, "shell.arnday.example", o + "/sub")), "directory not a file");
    check(resolve_content_path(content, "shell.arnday.example", "arnday://shell.arnday.example.evil/index.html").empty(), "host suffix");
    check(resolve_content_path(content, "shell.arnday.example", "arnday://shell.arnday.example:80/index.html").empty(), "port");
    check(resolve_content_path(content, "shell.arnday.example", "arnday://evil/index.html").empty(), "other host");
    check(resolve_content_path(content, "shell.arnday.example", "https://shell.arnday.example/index.html").empty(), "other scheme");
    check(resolve_content_path(content, "shell.arnday.example", "file:///etc/passwd").empty(), "file scheme");

    check(content_type_for("a.js") == "text/javascript", "js mime");
    check(content_type_for("a.html") == "text/html", "html mime");
    check(content_type_for("a.bin") == "application/octet-stream", "default mime");

    check(wide_to_utf8(L"ARNday \u00e9\U0001F600") == "ARNday \u00e9\U0001F600", "wide -> utf8");
    check(utf8_to_wide("\u00e9\U0001F600") == L"\u00e9\U0001F600", "utf8 -> wide");
    check(utf8_to_wide("\xff") == L"\uFFFD", "invalid utf8 replaced");
}

constexpr const char* kPageJs = R"JS(
'use strict';
const h = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.arnday;
const post = (m) => h.postMessage(m);
// Not sessionStorage: a write right before a navigation can be lost under
// load when WebKit starts the new page in a new web process.
const reloaded = new URLSearchParams(location.search).get('phase') === 'after-reload';
window.addEventListener('arnday-host-message', (e) => {
    const m = e.detail;
    if (m && m.cmd === 'echo') post({ type: 'echo', payload: m.payload, n: m.n });
    if (m && m.cmd === 'probe') {
        // Refused resources: traversal and a symlink pointing outside the folder.
        const results = {};
        let pending = 2;
        const done = () => { if (--pending === 0) post({ type: 'probe', results, opened }); };
        for (const [k, src] of [['traversal', 'arnday://shell.arnday.example/%2e%2e/outside.png'],
                                ['symlink', 'link-out.png']]) {
            const img = new Image();
            img.onload = () => { results[k] = 'loaded'; done(); };
            img.onerror = () => { results[k] = 'refused'; done(); };
            img.src = src;
        }
        // Navigation attempts that must be blocked. window.open is refused by
        // WebKit itself (scripts may not open windows), the iframe by the host.
        let opened = 'threw';
        try { opened = window.open('https://example.com/') === null ? 'null' : 'window'; } catch (e) {}
        const f = document.createElement('iframe');
        f.src = 'https://example.com/frame';
        document.body.appendChild(f);
    }
    if (m && m.cmd === 'navigate-away') location.href = 'https://example.com/top';
    if (m && m.cmd === 'reload') location.replace('index.html?phase=after-reload');
});
let storage = false;
try { sessionStorage.setItem('probe', '1'); storage = sessionStorage.getItem('probe') === '1'; } catch (e) {}
post({ type: 'hello', origin: location.origin, href: location.href, secure: window.isSecureContext, storage, reloaded });
)JS";

constexpr const char* kPageHtml = R"HTML(<!doctype html>
<html><head><meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; script-src 'self'; img-src 'self'; frame-src https://example.com; connect-src 'none'; base-uri 'none'; form-action 'none'">
<title>shell test</title></head><body><p>WebKitGtkShell test</p><script src="test.js"></script></body></html>
)HTML";

int display_tests(const fs::path& root) {
    const fs::path content = root / "web";
    write_file(content / "index.html", kPageHtml);
    write_file(content / "test.js", kPageJs);
    write_file(content / "inside.png", "not really a png");
    write_file(root / "outside.png", "outside");
    fs::create_symlink(root / "outside.png", content / "link-out.png");

    WebKitGtkShell web;
    std::vector<nlohmann::json> got;
    std::vector<std::string> sources;
    std::atomic<int> pumps{0};
    int closing_calls = 0, nav_starts = 0, nav_ok = 0;
    std::thread::id ui = std::this_thread::get_id();
    bool pump_on_ui = true;
    bool echoed = false, probed = false, reload_seen = false, navigate_sent = false;
    std::thread waker, closer;

    WebShellCallbacks cb;
    cb.on_message = [&](std::string_view json, std::string_view source) {
        sources.emplace_back(source);
        nlohmann::json m = nlohmann::json::parse(json, nullptr, false);
        got.push_back(m);
        const std::string type = m.value("type", "");
        if (type == "hello" && !m.value("reloaded", false)) {
            nlohmann::json e = {{"cmd", "echo"}, {"payload", kTricky}, {"n", 1}};
            web.post_json(e.dump());
            // Hammer wake() from another thread: must coalesce and run on the UI thread.
            waker = std::thread([&] { for (int i = 0; i < 2000; ++i) web.wake(); });
        } else if (type == "echo") {
            echoed = m.value("payload", "") == kTricky;
            web.post_json(nlohmann::json{{"cmd", "probe"}}.dump());
        } else if (type == "probe") {
            probed = true;
            check(m["results"].value("traversal", "") == "refused", "traversal image refused");
            check(m["results"].value("symlink", "") == "refused", "symlink-out image refused");
            check(m.value("opened", "") != "window", "window.open gave the page no window");
            web.post_json(nlohmann::json{{"cmd", "reload"}}.dump());
        } else if (type == "hello" && m.value("reloaded", false)) {
            reload_seen = true;
            web.post_json(nlohmann::json{{"cmd", "navigate-away"}}.dump());
            navigate_sent = true;
            // Give the blocked navigation a moment, then close from another thread.
            closer = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                web.close();
            });
        }
    };
    cb.on_pump = [&] {
        ++pumps;
        if (std::this_thread::get_id() != ui) pump_on_ui = false;
    };
    cb.on_navigation_starting = [&] { ++nav_starts; };
    cb.on_navigation_completed = [&](bool ok) { if (ok) ++nav_ok; };
    cb.on_closing = [&] { ++closing_calls; };

    WebShellConfig cfg;
    cfg.content_dir = content;
    cfg.user_data_dir = root / "profile";
    cfg.window_title = L"ARNday WebKitGTK shell test";
    std::wstring err;
    if (!web.create(cfg, std::move(cb), &err)) {
        std::cerr << "create failed: " << wide_to_utf8(err) << '\n';
        return 1;
    }
    std::cout << "runtime            : " << wide_to_utf8(web.runtime_version()) << '\n';

    // Watchdog: a hung page must not hang the test.
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 600 && !finished; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!finished) {
            std::cerr << "TIMEOUT\n";
            ++failures;
            web.close();
        }
    });
    const int rc = web.run();
    finished = true;
    watchdog.join();
    if (waker.joinable()) waker.join();
    if (closer.joinable()) closer.join();

    nlohmann::json hello = got.empty() ? nlohmann::json::object() : got.front();
    std::cout << "page origin        : " << hello.value("origin", "?") << " (secure context: "
              << (hello.value("secure", false) ? "yes" : "no") << ", sessionStorage: "
              << (hello.value("storage", false) ? "yes" : "no") << ")\n";
    std::cout << "messages           : " << got.size() << ", pumps " << pumps.load() << " for 2000 wake() calls\n";
    std::cout << "navigation         : " << nav_starts << " started, " << nav_ok << " completed, "
              << web.blocked_navigations() << " blocked; refused resources " << web.refused_resources() << '\n';

    check(rc == 0, "run() returns 0");
    check(!got.empty(), "page -> host message arrived");
    check(hello.value("origin", "") == "arnday://shell.arnday.example", "page origin is arnday://shell.arnday.example");
    check(hello.value("secure", false), "secure context");
    check(hello.value("storage", false), "sessionStorage works (real origin)");
    for (const auto& s : sources) check(s.rfind("arnday://shell.arnday.example/", 0) == 0, "source uri " + s);
    check(echoed, "host -> page -> host echo is byte-identical");
    check(probed, "probe answered");
    check(reload_seen, "reload: new page said hello again");
    check(navigate_sent, "navigate-away requested");
    check(nav_starts == 2, "navigation_starting twice (load + reload), got " + std::to_string(nav_starts));
    check(nav_ok == 2, "navigation_completed ok twice, got " + std::to_string(nav_ok));
    check(web.blocked_navigations() >= 2, "foreign iframe + top-level navigation blocked (>= 2), got "
                                              + std::to_string(web.blocked_navigations()));
    check(web.refused_resources() >= 2, "traversal + symlink refused by the scheme handler");
    check(pumps >= 1 && pumps < 2000, "wake() coalesced");
    check(pump_on_ui, "on_pump runs on the UI thread");
    check(closing_calls == 1, "on_closing exactly once");
    return 0;
}

int frontend_test(const fs::path& dist, const fs::path& profile) {
    WebKitGtkShell web;
    nlohmann::json first;
    std::string source;
    int commands = 0;
    WebShellCallbacks cb;
    cb.on_message = [&](std::string_view json, std::string_view src) {
        ++commands;
        if (commands == 1) {
            first = nlohmann::json::parse(json, nullptr, false);
            source = std::string(src);
            web.close();
        }
    };
    WebShellConfig cfg;
    cfg.content_dir = dist;
    cfg.user_data_dir = profile;
    cfg.window_title = L"ARNday frontend under WebKitGTK";
    std::wstring err;
    if (!web.create(cfg, std::move(cb), &err)) {
        std::cerr << "create failed: " << wide_to_utf8(err) << '\n';
        return 1;
    }
    std::atomic<bool> finished{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 300 && !finished; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!finished) {
            std::cerr << "TIMEOUT (frontend part)\n";
            web.close();
        }
    });
    web.run();
    finished = true;
    watchdog.join();
    std::cout << "frontend           : first command " << (first.is_object() ? first.value("type", "?") : "none")
              << " from " << (source.empty() ? "?" : source) << '\n';
    check(first.is_object() && first.value("type", "") == "app.ready", "real page sent app.ready over WebKitGTK");
    check(first.is_object() && first.value("protocol_version", 0) == 1, "protocol_version 1");
    check(first.is_object() && first.contains("message_id") && first["message_id"].is_string(), "message_id present");
    check(source.rfind(web.origin() + "/", 0) == 0, "real page source is the shell origin");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::mt19937_64 rng{std::random_device{}()};
    const fs::path root = fs::temp_directory_path() / ("arnday-webkitgtk-test-" + std::to_string(rng()));
    fs::create_directories(root);

    unit_tests(root / "unit");
    std::cout << "path/origin unit tests: " << (failures ? "FAILED" : "passed") << '\n';

    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    int rc = 0;
    if ((!display || !*display) && (!wayland || !*wayland)) {
        std::cout << "display tests      : SKIPPED (no DISPLAY / WAYLAND_DISPLAY; run under xvfb-run)\n";
        rc = failures ? 1 : 77;
    } else {
        rc = display_tests(root / "display");
        if (argc > 1) {
            const fs::path dist = argv[1];
            if (fs::exists(dist / "index.html")) {
                frontend_test(dist, root / "frontend-profile");
            } else {
                std::cout << "frontend part      : SKIPPED (no " << (dist / "index.html").string()
                          << "; run npm run build in shell/frontend)\n";
            }
        }
        if (failures) rc = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    std::cout << (failures ? "WEBKITGTK SHELL TEST FAILED" : (rc == 77 ? "WEBKITGTK SHELL TEST (unit part) PASSED"
                                                                       : "WEBKITGTK SHELL TEST PASSED"))
              << '\n';
    return rc;
}
