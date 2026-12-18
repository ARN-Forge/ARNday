// SPDX-License-Identifier: MIT
//
// tests/shell_e2e_linux.cpp — end-to-end test of the real Linux shell (M6),
// the counterpart of tests/shell_e2e_main.cpp (Windows): a real GTK window
// with WebKitGTK loads the real frontend bundle
// and the self-test page mounts the REAL app UI, driving it through the DOM
// against the real ShellBridge + AssistantEngine over the real web-message
// transport. Only the model is scripted (offline Mock).
//
// M3 scenario (see shell/frontend/src/selftest.ts): start + snapshot, send,
// streaming + Markdown, Stop, confirmation card, a REAL page reload while the
// confirmation is pending, restore from the snapshot, approve after the
// reload (double click sends once), reject, stale confirmation, model change
// with the conversation carried, API key saved and removed through Settings,
// rapid view switching, New chat, protocol rejections, seq checks; then the
// window is closed and this host verifies the clean exit (engine stopped, no
// WebKit child process left), that the page really reloaded, and that the test key
// went only to the (in-memory) secret store — never to settings.json or the
// diagnostics log.
//
// Isolation: temporary settings file, temporary WebKitGTK profile and an
// in-memory secret store — the user's ARNday settings and keyring are never
// read or written.
//
// Needs a display (run under `xvfb-run` headless); without one it exits 77
// (ctest: skipped) instead of pretending to pass.

#include "../src/shell/linux/shell_app.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <random>

#include "arnday/mock_model_provider.hpp"
#include "arnday/secret_store.hpp"

using arnday::testing::MockConfig;
using arnday::testing::MockModelProvider;
using arnday::testing::MockTurnStep;

namespace {

/// Must match TEST_KEY in shell/frontend/src/selftest.ts.
constexpr const char* kTestKey = "sk-e2e-test-0123456789abcdef";

MockConfig scripted() {
    MockConfig cfg;
    MockTurnStep hello;
    hello.text = "Hello from the **ARNday** shell.";
    MockTurnStep call1;
    call1.kind = MockTurnStep::Kind::CallTool;
    call1.text = "Let me note that.";
    call1.tool_name = "memory_note";
    call1.tool_id = "call-1";
    call1.tool_arguments = {{"note", "dark mode"}};
    MockTurnStep saved;
    saved.text = "Saved.";
    MockTurnStep call2 = call1;
    call2.text.clear();
    call2.tool_id = "call-2";
    MockTurnStep not_saved;
    not_saved.text = "Okay, not saved.";
    // turn 1: hello | turn 2: stopped while the model "thinks" (consumes no
    // step) | turn 3: call-1 (+ text), approved after a page reload, "Saved."
    // | turn 4: call-2, rejected, "Okay, not saved." | after the model change
    // a new provider instance starts the script again ("hello").
    cfg.script = {hello, call1, saved, call2, not_saved};
    cfg.simulate_latency = std::chrono::milliseconds(600);
    return cfg;
}

/// In-memory secret store: records what it was given, never touches the OS.
class MemorySecretStore final : public arnday::ISecretStore {
public:
    arnday::SecretStoreStatus store_secret(std::string_view id, std::string_view value) noexcept override {
        std::lock_guard lock(m_);
        ++writes_;
        if (value == kTestKey) ++test_key_writes_;
        values_[std::string(id)] = std::string(value);
        return arnday::SecretStoreStatus::Ok;
    }
    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        std::lock_guard lock(m_);
        const auto it = values_.find(std::string(id));
        if (it == values_.end()) return std::nullopt;
        return it->second;
    }
    arnday::SecretStoreStatus delete_secret(std::string_view id) noexcept override {
        std::lock_guard lock(m_);
        return values_.erase(std::string(id)) ? arnday::SecretStoreStatus::Ok : arnday::SecretStoreStatus::NotFound;
    }
    bool has_secret(std::string_view id) noexcept override {
        std::lock_guard lock(m_);
        return values_.contains(std::string(id));
    }
    std::string_view backend_name() const noexcept override { return "Memory (e2e)"; }
    std::string last_error() const noexcept override { return {}; }

    int writes() const { std::lock_guard lock(m_); return writes_; }
    int test_key_writes() const { std::lock_guard lock(m_); return test_key_writes_; }
    std::size_t size() const { std::lock_guard lock(m_); return values_.size(); }

private:
    mutable std::mutex m_;
    std::map<std::string, std::string> values_;
    int writes_{0};
    int test_key_writes_{0};
};

/// Soak / performance mode (ARNDAY_E2E_SOAK=N): a model that streams a
/// Markdown answer of ~1.2 KB in 8-byte deltas, a 1 ms pause per 16 (the offline Mock
/// emits a whole answer as one delta, which would not exercise streaming).
class ChunkedStreamProvider final : public arn::core::ChatModelProvider {
public:
    [[nodiscard]] arn::core::ProviderType type() const noexcept override { return arn::core::ProviderType::custom; }
    [[nodiscard]] std::string_view name() const noexcept override { return "Soak"; }
    [[nodiscard]] std::string preferred_model(const std::vector<std::string>&) const override { return "soak-stream"; }
    [[nodiscard]] arn::core::ApiResult list_models(const std::string&, const std::atomic_bool*) override {
        arn::core::ApiResult r;
        r.ok = true;
        r.models = {"soak-stream"};
        return r;
    }
    [[nodiscard]] bool requires_api_key() const noexcept override { return false; }
    void cancel_active_request() override { cancelled_ = true; }

    static std::string answer() {
        std::string s = "## Soak answer\n\nThis paragraph has **bold**, *emphasis* and `inline code`.\n\n";
        for (int i = 1; i <= 12; ++i) {
            s += std::to_string(i) + ". Item number " + std::to_string(i) + " with a [link](https://example.com/" + std::to_string(i) + ")\n";
        }
        s += "\n```cpp\nint main() {\n    return 0;\n}\n```\n\n| col | value |\n|---|---|\n";
        for (int i = 0; i < 20; ++i) s += "| row " + std::to_string(i) + " | " + std::to_string(i * i) + " |\n";
        s += "\n> A quote to finish the answer, long enough to wrap across the line in the chat view.\n";
        return s;
    }

protected:
    [[nodiscard]] arn::core::Result<arn::core::ChatResponse> complete(
        const arn::core::ChatRequest&, const arn::core::GenerationSettings&,
        const arn::core::StreamCallbacks& cb, const std::atomic_bool* cancel) override {
        cancelled_ = false;
        const std::string text = answer();
        // Pause once per 16 deltas (kept identical to the Windows soak so the
        // numbers are comparable).
        for (std::size_t i = 0, n = 0; i < text.size(); i += 8, ++n) {
            if (cancelled_ || (cancel && cancel->load())) {
                return arn::core::fail(arn::core::ErrorCode::canceled, "Soak request cancelled.");
            }
            if (cb.on_text) cb.on_text(std::string_view(text).substr(i, 8));
            if (n % 16 == 15) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        arn::core::ChatResponse response;
        response.finish_reason = arn::core::FinishReason::stop;
        response.message = arn::core::ChatMessage::assistant_message(text);
        return response;
    }

private:
    std::atomic_bool cancelled_{false};
};

std::string read_all(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

int main() {
    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if ((!display || !*display) && (!wayland || !*wayland)) {
        std::printf("no display (DISPLAY / WAYLAND_DISPLAY): SHELL E2E SKIPPED (run under xvfb-run)\n");
        return 77;
    }

    std::mt19937_64 rng{std::random_device{}()};
    const auto tmp = std::filesystem::temp_directory_path() / ("arnday-shell-e2e-" + std::to_string(rng()));
    std::filesystem::create_directories(tmp);

    auto store = std::make_shared<MemorySecretStore>();
    arnday::shell::ShellRunOptions opt;
    opt.e2e = true;
    opt.settings_file = tmp / "settings.json";
    opt.user_data_dir = tmp / "webkitgtk";
    opt.content_dir = arnday::shell::executable_dir() / "frontend";
    opt.start_page = L"selftest.html";
    opt.log_file = tmp / "shell-e2e.jsonl";
    opt.e2e_timeout = std::chrono::seconds(120);
    opt.secret_store = store;
    opt.provider_factory = [](arnday::ProviderId) {
        return std::shared_ptr<arn::core::IModelProvider>(std::make_shared<MockModelProvider>(scripted()));
    };
    // Soak / performance mode: N streamed turns, a reload, view switching.
    int soak = 0;
    if (const char* v = std::getenv("ARNDAY_E2E_SOAK")) soak = std::max(0, std::atoi(v));
    if (soak > 0) {
        opt.start_page = L"selftest.html?soak=" + std::to_wstring(soak);
        opt.e2e_timeout = std::chrono::seconds(120 + soak * 3);
        opt.provider_factory = [](arnday::ProviderId) {
            return std::shared_ptr<arn::core::IModelProvider>(std::make_shared<ChunkedStreamProvider>());
        };
        std::printf("soak mode          : %d turns, %zu-byte answers in 8-byte deltas\n",
                    soak, ChunkedStreamProvider::answer().size());
    }

    const arnday::shell::ShellRunResult r = arnday::shell::run_shell(opt);

    const std::string settings_text = read_all(opt.settings_file);
    const std::string log_text = read_all(opt.log_file);
    const bool key_in_settings = settings_text.find(kTestKey) != std::string::npos;
    const bool key_in_log = log_text.find(kTestKey) != std::string::npos;

    std::printf("runtime            : %s\n", arnday::shell::wide_to_utf8(r.runtime_version).c_str());
    std::printf("startup (ms)       : window %.0f, environment %.0f, controller %.0f, page %.0f, app.ready %.0f\n",
                r.timings.window_ms, r.timings.environment_ms, r.timings.controller_ms,
                r.timings.navigation_ms, r.first_message_ms);
    std::printf("shutdown (ms)      : %.1f, engine stopped: %s\n", r.shutdown_ms, r.engine_stopped ? "yes" : "NO");
    std::printf("leftover children  : %zu (children gone %.0f ms after the window closed)\n",
                r.leftover_child_processes, r.children_exit_ms);
    std::printf("rejected messages  : %zu, foreign origin: %zu, blocked navigations: %zu, refused resources: %zu\n",
                r.rejected_messages, r.forbidden_origin, r.blocked_navigations, r.refused_resources);
    std::printf("page reloads seen  : %zu\n", r.page_detaches);
    std::printf("secret store       : %d writes, test key written %d time(s), %zu entries left\n",
                store->writes(), store->test_key_writes(), store->size());
    std::printf("key in settings    : %s, key in log: %s\n", key_in_settings ? "YES" : "no", key_in_log ? "YES" : "no");
    if (!r.error.empty()) std::printf("error              : %s\n", arnday::shell::wide_to_utf8(r.error).c_str());
    if (r.timed_out) std::printf("TIMED OUT\n");
    if (r.selftest) {
        std::printf("self-test          : %s — %s\n", r.selftest->ok ? "PASS" : "FAIL", r.selftest->summary.c_str());
        if (!r.selftest->details.is_null()) std::printf("details            : %s\n", r.selftest->details.dump(2).c_str());
    } else {
        std::printf("self-test          : NO REPORT\n");
    }

    const bool keys_ok = soak > 0 || (store->test_key_writes() == 1 && store->size() == 0);
    const bool ok = r.error.empty() && !r.timed_out && r.selftest && r.selftest->ok && r.engine_stopped
                 && r.leftover_child_processes == 0 && r.shutdown_ms >= 0 && r.shutdown_ms < 2000
                 && r.page_detaches >= 1 && keys_ok
                 && !key_in_settings && !key_in_log;
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec); // best effort
    std::printf("%s\n", ok ? "SHELL E2E PASSED" : "SHELL E2E FAILED");
    return ok ? 0 : 1;
}
