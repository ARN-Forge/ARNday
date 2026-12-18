// SPDX-License-Identifier: MIT
//
// tests/shell_bridge_test.cpp — ShellBridge v1 command/event lifecycle with
// the real AssistantEngine on the offline Mock provider (M2). No WebView2:
// the test plays the frontend (JSON in, JSON out).
//
// Covers: origin checks, duplicate message ids, the command -> command.result
// contract, turn_id consistency, streaming, cancellation, the confirmation
// lifecycle, tool events, errors, conversation.new, settings get/update with
// conversation carry-over, page reload, and shutdown.
// M3: contiguous seq, conversation.snapshot (ready / sync / reset, during a
// turn, after done / cancel / failure, after a provider change), a reload that
// keeps the running turn and its pending confirmation, write-only API keys
// (never echoed, never in settings.json, store failures reported honestly).

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "arnday/mock_model_provider.hpp"
#include "arnday/shell/shell_bridge.hpp"

using namespace std::chrono_literals;
using json = nlohmann::json;
using arnday::testing::MockConfig;
using arnday::testing::MockModelProvider;
using arnday::testing::MockTurnStep;

namespace {

int g_checks = 0;
void check(bool cond, const std::string& msg) {
    ++g_checks;
    if (!cond) throw std::runtime_error(msg);
}

constexpr const char* kOrigin = "https://shell.arnday.example";
constexpr const char* kPage = "https://shell.arnday.example/index.html";

MockTurnStep reply(std::string t) { MockTurnStep s; s.text = std::move(t); return s; }
MockTurnStep tool(std::string id) {
    MockTurnStep s;
    s.kind = MockTurnStep::Kind::CallTool;
    s.tool_name = "memory_note";
    s.tool_id = std::move(id);
    s.tool_arguments = {{"note", "dark mode"}};
    return s;
}

/// In-memory secret store for the tests (never the user's Credential Manager).
class MemoryStore final : public arnday::ISecretStore {
public:
    enum class Mode { Ok, Unsupported, Error };
    Mode mode{Mode::Ok};
    std::map<std::string, std::string, std::less<>> values;
    int writes{0};
    std::string error_text;

    arnday::SecretStoreStatus store_secret(std::string_view id, std::string_view value) noexcept override {
        ++writes;
        if (mode == Mode::Unsupported) return arnday::SecretStoreStatus::Unsupported;
        if (mode == Mode::Error) {
            // Deliberately contains the value: the bridge must never forward last_error().
            error_text = "backend refused " + std::string(value);
            return arnday::SecretStoreStatus::Error;
        }
        values[std::string(id)] = std::string(value);
        return arnday::SecretStoreStatus::Ok;
    }
    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        const auto it = values.find(id);
        if (it == values.end()) return std::nullopt;
        return it->second;
    }
    arnday::SecretStoreStatus delete_secret(std::string_view id) noexcept override {
        if (mode == Mode::Unsupported) return arnday::SecretStoreStatus::Unsupported;
        if (mode == Mode::Error) return arnday::SecretStoreStatus::Error;
        const auto it = values.find(id);
        if (it == values.end()) return arnday::SecretStoreStatus::NotFound;
        values.erase(it);
        return arnday::SecretStoreStatus::Ok;
    }
    bool has_secret(std::string_view id) noexcept override { return values.find(id) != values.end(); }
    std::string_view backend_name() const noexcept override { return "Memory"; }
    std::string last_error() const noexcept override { return error_text; }
};

/// Plays the frontend: sends commands, records every outbound message.
struct Frontend {
    std::filesystem::path settings;
    std::vector<MockConfig> configs;
    std::vector<std::shared_ptr<MockModelProvider>> mocks;
    std::vector<json> out;
    std::size_t seen{0};
    int next_id{1};
    std::unique_ptr<arnday::shell::ShellBridge> bridge;
    std::shared_ptr<MemoryStore> store = std::make_shared<MemoryStore>();

    explicit Frontend(std::vector<MockConfig> cfgs, std::chrono::milliseconds confirm_timeout = 60s,
                      arnday::shell::TranscriptLimits limits = {}) {
        static std::mt19937_64 rng{std::random_device{}()};
        const auto dir = std::filesystem::temp_directory_path() / ("arnday-shell-test-" + std::to_string(rng()));
        std::filesystem::create_directories(dir);
        settings = dir / "settings.json";
        configs = std::move(cfgs);
        arnday::shell::ShellBridgeOptions o;
        o.settings_file = settings;
        o.secret_store = store;
        o.transcript_limits = limits;
        o.allowed_origin = kOrigin;
        o.confirmation_timeout = confirm_timeout;
        o.provider_factory = [this](arnday::ProviderId) {
            MockConfig c = mocks.size() < configs.size() ? configs[mocks.size()] : MockConfig{};
            auto m = std::make_shared<MockModelProvider>(c);
            mocks.push_back(m);
            return std::shared_ptr<arn::core::IModelProvider>(m);
        };
        bridge = std::make_unique<arnday::shell::ShellBridge>(
            std::move(o), [this](std::string s) { out.push_back(json::parse(s)); });
        bridge->start();
    }
    ~Frontend() {
        bridge.reset();
        std::error_code ec;
        std::filesystem::remove_all(settings.parent_path(), ec);
    }

    std::string send(std::string_view type, json payload = json::object(), std::string id = {},
                     std::string_view source = kPage) {
        if (id.empty()) id = "f-" + std::to_string(next_id++);
        const json m{{"protocol_version", 1}, {"message_id", id}, {"type", std::string(type)},
                     {"payload", std::move(payload)}};
        bridge->handle_message(m.dump(), source);
        return id;
    }

    /// Pump until a message matching `pred` appears (searching from `seen`).
    json wait(const std::function<bool(const json&)>& pred, std::chrono::milliseconds t = 3s,
              const std::string& what = "message") {
        const auto end = std::chrono::steady_clock::now() + t;
        for (;;) {
            for (; seen < out.size(); ++seen) {
                if (pred(out[seen])) return out[seen++];
            }
            if (std::chrono::steady_clock::now() > end) throw std::runtime_error("timeout waiting for " + what);
            bridge->pump();
            std::this_thread::sleep_for(2ms);
        }
    }
    json wait_type(const std::string& type, std::chrono::milliseconds t = 3s) {
        return wait([&](const json& m) { return m["type"] == type; }, t, type);
    }
    /// The n-th command.result for `id` (n = how many were already taken),
    /// searched in the whole log without moving the event cursor: results and
    /// the events a command causes may arrive in either order.
    json result_for(const std::string& id, std::chrono::milliseconds t = 3s) {
        const int want = taken_results[id]++;
        const auto end = std::chrono::steady_clock::now() + t;
        for (;;) {
            int n = 0;
            for (const auto& m : out) {
                if (m["type"] == "command.result" && m.value("in_reply_to", "") == id && n++ == want) return m;
            }
            if (std::chrono::steady_clock::now() > end) throw std::runtime_error("timeout waiting for result of " + id);
            bridge->pump();
            std::this_thread::sleep_for(2ms);
        }
    }
    std::map<std::string, int> taken_results;
    void ready() {
        const auto id = send("app.ready");
        auto init = wait_type("app.initialized");
        check(init["in_reply_to"] == id, "app.initialized replies to app.ready");
        check(result_for(id)["payload"]["ok"] == true, "app.ready ok");
        if (init["payload"]["engine"]["state"] != "ready") {
            auto st = wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "ready"; },
                           3s, "engine ready");
            (void)st;
        }
    }
    /// The reply of `type` to command `id`, searched in the whole log.
    json reply_of(const std::string& id, const std::string& type, std::chrono::milliseconds t = 3s) {
        const auto end = std::chrono::steady_clock::now() + t;
        for (;;) {
            for (const auto& m : out) {
                if (m["type"] == type && m.value("in_reply_to", "") == id) return m;
            }
            if (std::chrono::steady_clock::now() > end) throw std::runtime_error("timeout waiting for " + type + " of " + id);
            bridge->pump();
            std::this_thread::sleep_for(2ms);
        }
    }
    /// conversation.sync -> the snapshot payload.
    json sync() {
        const auto id = send("conversation.sync");
        check(result_for(id)["payload"]["ok"] == true, "conversation.sync ok");
        return reply_of(id, "conversation.snapshot")["payload"];
    }
    /// Pump (without consuming) until `pred` holds.
    void pump_until(const std::function<bool()>& pred, const std::string& what, std::chrono::milliseconds t = 3s) {
        const auto end = std::chrono::steady_clock::now() + t;
        while (!pred()) {
            if (std::chrono::steady_clock::now() > end) throw std::runtime_error("timeout: " + what);
            bridge->pump();
            std::this_thread::sleep_for(2ms);
        }
    }
    std::vector<json> of_turn(std::uint64_t turn) const {
        std::vector<json> r;
        for (const auto& m : out) {
            if (m["payload"].is_object() && m["payload"].contains("turn_id") && m["payload"]["turn_id"] == turn) r.push_back(m);
        }
        return r;
    }
};

void check_envelope(const json& m) {
    check(m["protocol_version"] == 1, "outbound protocol_version");
    check(m["seq"].is_number_unsigned() && m["message_id"] == "b-" + std::to_string(m["seq"].get<std::uint64_t>()),
          "seq present and equal to the id number");
    check(m["message_id"].is_string() && m["message_id"].get<std::string>().rfind("b-", 0) == 0, "outbound id");
    check(m["payload"].is_object(), "outbound payload object");
    bool known = false;
    for (auto t : arnday::shell::kEventTypes) known = known || m["type"] == std::string(t);
    check(known, "outbound type is a declared event: " + m["type"].get<std::string>());
}

/// Every posted message: seq grows by exactly one (also across page reloads).
void check_seq_contiguous(const Frontend& f) {
    for (std::size_t i = 1; i < f.out.size(); ++i) {
        check(f.out[i]["seq"].get<std::uint64_t>() == f.out[i - 1]["seq"].get<std::uint64_t>() + 1,
              "seq contiguous at message " + std::to_string(i));
    }
}

std::vector<std::string> kinds(const json& items) {
    std::vector<std::string> k;
    for (const auto& i : items) k.push_back(i["kind"].get<std::string>());
    return k;
}

bool contains_text(const Frontend& f, const std::string& needle) {
    for (const auto& m : f.out) {
        if (m.dump().find(needle) != std::string::npos) return true;
    }
    return false;
}

// ------------------------------------------------------------------- tests
void test_nothing_sent_before_app_ready_then_initialized() {
    Frontend f({MockConfig{}});
    for (int i = 0; i < 50; ++i) { f.bridge->pump(); std::this_thread::sleep_for(2ms); }
    check(f.out.empty(), "no events before app.ready");
    f.ready();
    const json& init = f.out.front();
    check(init["type"] == "app.initialized", "first message is app.initialized");
    check(init["payload"]["protocol_version"] == 1 && init["payload"]["limits"]["max_message_bytes"] == 65536,
          "initialized carries version and limits");
    check(init["payload"]["settings"]["selected_provider"] == "mock", "settings snapshot");
    for (const auto& p : init["payload"]["settings"]["providers"]) {
        check(p["api_key_configured"].is_boolean(), "only a boolean about keys");
    }
    for (const auto& m : f.out) check_envelope(m);
}

void test_origin_and_duplicates() {
    Frontend f({MockConfig{}});
    f.ready();
    const auto before = f.out.size();
    for (const char* bad : {"https://evil.example/index.html", "https://shell.arnday.example.evil.com/x",
                            "http://shell.arnday.example/index.html", "https://shell.arnday.example@evil.com/",
                            "file:///C:/index.html", "about:blank", ""}) {
        f.send("conversation.new", json::object(), {}, bad);
    }
    check(f.out.size() == before, "foreign origins get no reply at all");
    check(f.bridge->forbidden_origin_count() == 7, "all foreign messages counted");

    const auto id = f.send("settings.get");
    check(f.result_for(id)["payload"]["ok"] == true, "first settings.get ok");
    f.send("settings.get", json::object(), id);   // same message_id again
    auto dup = f.result_for(id);
    check(dup["payload"]["ok"] == false && dup["payload"]["error"]["code"] == "duplicate_message", "duplicate refused");
}

void test_rejections_are_answered() {
    Frontend f({MockConfig{}});
    f.ready();
    f.bridge->handle_message("{not json", kPage);
    auto r1 = f.wait_type("command.result");
    check(r1["payload"]["error"]["code"] == "malformed_json" && !r1.contains("in_reply_to"), "malformed answered");
    f.bridge->handle_message(json{{"protocol_version", 9}, {"message_id", "v9"}, {"type", "app.ready"},
                                  {"payload", json::object()}}.dump(), kPage);
    check(f.result_for("v9")["payload"]["error"]["code"] == "unsupported_version", "version answered");
    const auto id = f.send("shell.exec", {{"cmd", "calc"}});
    check(f.result_for(id)["payload"]["error"]["code"] == "unknown_type", "unknown type answered");
    check(f.bridge->rejected_count() == 3, "rejections counted");
}

void test_turn_lifecycle_and_ids() {
    MockConfig cfg;
    cfg.script = {reply("Hello from the mock."), reply("Second.")};
    Frontend f({cfg});
    f.ready();
    const auto id = f.send("assistant.submit", {{"text", "hi"}});
    auto res = f.result_for(id);
    check(res["payload"]["ok"] == true, "submit ok");
    const auto turn = res["payload"]["turn_id"].get<std::uint64_t>();
    auto started = f.wait_type("assistant.started");
    check(started["payload"]["turn_id"] == turn && started["payload"]["request_id"] == id, "started links request");
    auto done = f.wait_type("assistant.done");
    check(done["payload"]["turn_id"] == turn && done["payload"]["status"] == "completed", "done completed");
    std::string text;
    for (const auto& m : f.of_turn(turn)) {
        if (m["type"] == "assistant.message_delta") text += m["payload"]["text"].get<std::string>();
    }
    check(text == "Hello from the mock.", "deltas stream the answer");
    bool completed = false;
    for (const auto& m : f.of_turn(turn)) completed = completed || (m["type"] == "assistant.message_completed");
    check(completed, "message_completed sent");
    check(f.wait_type("conversation.updated")["payload"]["reason"] == "turn_completed", "conversation updated");
    check(f.bridge->active_turn() == 0, "no active turn after done");

    // Next turn gets a new id; every turn-scoped message carries the right one.
    const auto id2 = f.send("assistant.submit", {{"text", "again"}});
    const auto turn2 = f.result_for(id2)["payload"]["turn_id"].get<std::uint64_t>();
    check(turn2 > turn, "turn ids increase");
    f.wait_type("assistant.done");
    for (const auto& m : f.out) {
        const auto& p = m["payload"];
        if (m["type"] == "assistant.message_delta" || m["type"] == "assistant.done" || m["type"] == "assistant.started") {
            check(p["turn_id"] == turn || p["turn_id"] == turn2, "turn_id present and consistent");
        }
    }
    for (const auto& m : f.out) check_envelope(m);
}

void test_busy_and_not_ready() {
    MockConfig cfg;
    cfg.gate_each_turn = true;
    Frontend f({cfg});
    f.ready();
    const auto a = f.send("assistant.submit", {{"text", "one"}});
    check(f.result_for(a)["payload"]["ok"] == true, "first submit");
    const auto b = f.send("assistant.submit", {{"text", "two"}});
    check(f.result_for(b)["payload"]["error"]["code"] == "busy", "second submit while busy refused");
    const auto n = f.send("conversation.new");
    check(f.result_for(n)["payload"]["error"]["code"] == "busy", "new conversation while busy refused");
    const auto s = f.send("settings.update", {{"selected_model", "x"}});
    check(f.result_for(s)["payload"]["error"]["code"] == "busy", "settings change while busy refused");
    const auto c = f.send("assistant.cancel", {{"turn_id", 999}});
    check(f.result_for(c)["payload"]["error"]["code"] == "unknown_turn", "cancel of another turn refused");
    const auto c2 = f.send("assistant.cancel");
    check(f.result_for(c2)["payload"]["cancelled"] == true, "cancel accepted");
    auto done = f.wait_type("assistant.done");
    check(done["payload"]["status"] == "cancelled", "cancelled done");
    check(f.wait_type("conversation.updated")["payload"]["reason"] == "turn_rolled_back", "rolled back");
    const auto c3 = f.send("assistant.cancel");
    check(f.result_for(c3)["payload"]["cancelled"] == false, "cancel with no turn is a harmless no-op");
}

void test_confirmation_lifecycle_and_tools() {
    MockConfig cfg;
    cfg.script = {tool("call-1"), tool("call-2"), reply("Saved.")};
    Frontend f({cfg});
    f.ready();
    // Stop while the confirmation is pending: resolved canceled, done cancelled, fast.
    const auto s1 = f.send("assistant.submit", {{"text", "remember"}});
    const auto t1 = f.result_for(s1)["payload"]["turn_id"].get<std::uint64_t>();
    auto req1 = f.wait_type("confirmation.requested");
    check(req1["payload"]["turn_id"] == t1 && req1["payload"]["call_id"] == "call-1", "requested for turn/call");
    check(req1["payload"]["preview"]["note"] == "dark mode", "preview is structured JSON");
    const auto t0 = std::chrono::steady_clock::now();
    f.send("assistant.cancel");
    auto res1 = f.wait_type("confirmation.resolved");
    check(res1["payload"]["outcome"] == "canceled", "resolved canceled");
    check(f.wait_type("assistant.done")["payload"]["status"] == "cancelled", "done cancelled");
    check(std::chrono::steady_clock::now() - t0 < 500ms, "Stop during confirmation is immediate");

    // A stale answer for the finished confirmation is refused.
    const auto stale = f.send("confirmation.respond", {{"confirmation_id", req1["payload"]["confirmation_id"]},
                                                       {"turn_id", t1}, {"approved", true}});
    check(f.result_for(stale)["payload"]["error"]["code"] == "not_pending", "stale confirmation refused");

    // Approve: tool runs (started/finished), answer completes.
    const auto s2 = f.send("assistant.submit", {{"text", "remember again"}});
    const auto t2 = f.result_for(s2)["payload"]["turn_id"].get<std::uint64_t>();
    auto req2 = f.wait_type("confirmation.requested");
    const auto wrong_turn = f.send("confirmation.respond", {{"confirmation_id", req2["payload"]["confirmation_id"]},
                                                            {"turn_id", t1}, {"approved", true}});
    check(f.result_for(wrong_turn)["payload"]["error"]["code"] == "turn_mismatch", "turn mismatch refused");
    const auto ans = f.send("confirmation.respond", {{"confirmation_id", req2["payload"]["confirmation_id"]},
                                                     {"turn_id", t2}, {"approved", true}});
    check(f.result_for(ans)["payload"]["ok"] == true, "approval accepted");
    const auto twice = f.send("confirmation.respond", {{"confirmation_id", req2["payload"]["confirmation_id"]},
                                                       {"turn_id", t2}, {"approved", false}});
    check(f.result_for(twice)["payload"]["error"]["code"] == "not_pending", "second answer refused");
    check(f.wait_type("assistant.done")["payload"]["status"] == "completed", "approved turn completed");
    auto ev = f.of_turn(t2);
    int started = 0, finished = 0, resolved = 0;
    for (const auto& m : ev) {
        started += m["type"] == "tool.started";
        finished += m["type"] == "tool.finished";
        resolved += m["type"] == "confirmation.resolved";
        if (m["type"] == "tool.finished") check(m["payload"]["status"] == "completed" && m["payload"]["call_id"] == "call-2", "tool finished");
    }
    check(started == 1 && finished == 1 && resolved == 1, "one tool pair and one resolution");
}

void test_confirmation_timeout_is_resolved() {
    MockConfig cfg;
    cfg.script = {tool("call-1"), reply("No.")};
    Frontend f({cfg}, /*confirm_timeout=*/200ms);
    f.ready();
    f.send("assistant.submit", {{"text", "remember"}});
    f.wait_type("confirmation.requested");
    check(f.wait_type("confirmation.resolved")["payload"]["outcome"] == "timeout", "timeout resolution");
    check(f.wait_type("assistant.done")["payload"]["status"] == "completed", "turn continues after timeout");
}

void test_errors_are_typed() {
    MockConfig cfg;
    MockTurnStep fail;
    fail.kind = MockTurnStep::Kind::Fail;
    fail.fail_code = arn::core::ErrorCode::authentication;
    fail.fail_http_status = 401;
    fail.text = "bad key";
    cfg.script = {fail};
    Frontend f({cfg});
    f.ready();
    const auto s = f.send("assistant.submit", {{"text", "hi"}});
    const auto t = f.result_for(s)["payload"]["turn_id"].get<std::uint64_t>();
    auto err = f.wait_type("assistant.error");
    check(err["payload"]["turn_id"] == t && err["payload"]["code"] == "authentication", "typed error");
    check(err["payload"]["http_status"] == 401 && err["payload"]["retryable"] == false, "status / retryable");
    check(f.wait_type("assistant.done")["payload"]["status"] == "failed", "done failed");
}

void test_conversation_new_and_settings_carry_over() {
    MockConfig first;
    first.script = {reply("Paris.")};
    Frontend f({first, MockConfig{}, MockConfig{}});
    f.ready();
    f.send("assistant.submit", {{"text", "Capital of France?"}});
    f.wait_type("assistant.done");

    // Model change: engine replaced, conversation carried.
    const auto u = f.send("settings.update", {{"selected_model", "mock-default"}});
    check(f.result_for(u)["payload"]["ok"] == true, "settings.update ok");
    check(f.wait_type("settings.updated")["payload"]["selected_model"] == "mock-default", "settings.updated");
    auto restored = f.wait([](const json& m) { return m["type"] == "conversation.updated" && m["payload"]["reason"] == "restored"; },
                           3s, "restored");
    check(restored["payload"]["messages"] == 2, "2 messages restored");
    f.send("assistant.submit", {{"text", "And Germany?"}});
    f.wait_type("assistant.done");
    const auto seen = f.mocks[1]->last_request_messages();
    check(seen.size() == 3 && seen[0].text == "Capital of France?", "new engine's model sees the history");

    // Unknown provider refused, nothing changes.
    const auto bad = f.send("settings.update", {{"selected_provider", "notaprovider"}});
    check(f.result_for(bad)["payload"]["error"]["code"] == "unknown_provider", "unknown provider refused");

    // New conversation: fresh context.
    const auto n = f.send("conversation.new");
    check(f.result_for(n)["payload"]["ok"] == true, "conversation.new ok");
    f.wait([](const json& m) { return m["type"] == "conversation.updated" && m["payload"]["reason"] == "reset"; },
           3s, "reset event");
    f.send("assistant.submit", {{"text", "fresh"}});
    f.wait_type("assistant.done");
    check(f.mocks[1]->last_request_messages().size() == 1, "reset cleared the context");
}

void test_provider_without_key_reports_unavailable() {
    Frontend f({MockConfig{}});
    f.ready();
    const auto u = f.send("settings.update", {{"selected_provider", "gemini"}});
    check(f.result_for(u)["payload"]["ok"] == true, "switch accepted");
    auto st = f.wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "unavailable"; },
                     3s, "unavailable");
    check(st["payload"]["error"]["code"] == "authentication", "missing key typed");
    const auto s = f.send("assistant.submit", {{"text", "hi"}});
    check(f.result_for(s)["payload"]["error"]["code"] == "engine_not_ready", "no engine: submit refused");
}

void test_page_reload_restores_running_turn() {
    // M2 cancelled the running turn when the page reloaded. M3 keeps it: the
    // new page gets the turn (text so far, pending confirmation) from the
    // snapshot and can still answer the confirmation.
    MockTurnStep ask = tool("call-1");
    ask.text = "Let me note that.";
    MockConfig cfg;
    cfg.script = {ask, reply("Saved.")};
    Frontend f({cfg});
    f.ready();
    const auto sid = f.send("assistant.submit", {{"text", "remember dark mode"}});
    const auto turn = f.result_for(sid)["payload"]["turn_id"].get<std::uint64_t>();

    f.bridge->frontend_detached();                      // reload starts before the events arrive
    const auto before = f.out.size();
    f.pump_until([&] { return f.bridge->transcript().phase() == "waiting_confirmation"; }, "confirmation while detached");
    check(f.out.size() == before, "nothing is posted to a page that is going away");
    check(f.bridge->active_turn() == turn, "the turn keeps running across the reload");

    const auto r = f.send("app.ready");                   // the new page
    check(f.out.size() > before, "the new page is answered");
    const auto init = f.reply_of(r, "app.initialized")["payload"];
    check(init["active_turn_id"] == turn, "app.initialized names the running turn");
    const auto snap = f.reply_of(r, "conversation.snapshot")["payload"];
    check(snap["reason"] == "ready", "snapshot after app.ready");
    check(snap["active_turn"]["turn_id"] == turn && snap["active_turn"]["phase"] == "waiting_confirmation",
          "active turn and its phase restored");
    const auto& items = snap["items"];
    check(kinds(items) == std::vector<std::string>{"user", "assistant", "confirmation"}, "items of the running turn");
    check(items[0]["text"] == "remember dark mode" && items[0]["status"] == "active", "user item");
    check(items[1]["text"] == "Let me note that." && items[1]["status"] == "streaming", "partial answer restored");
    check(items[2]["status"] == "pending" && items[2]["call_id"] == "call-1" && items[2]["preview"]["note"] == "dark mode",
          "pending confirmation restored");
    check(snap["active_turn"]["confirmation_id"] == items[2]["confirmation_id"], "active turn names the card");

    // The restored card can be answered from the new page.
    const auto a = f.send("confirmation.respond", {{"confirmation_id", items[2]["confirmation_id"]},
                                                   {"turn_id", turn}, {"approved", true}});
    check(f.result_for(a)["payload"]["ok"] == true, "restored confirmation answered");
    const auto twice = f.send("confirmation.respond", {{"confirmation_id", items[2]["confirmation_id"]},
                                                       {"turn_id", turn}, {"approved", true}});
    check(f.result_for(twice)["payload"]["error"]["code"] == "not_pending", "double click refused");
    check(f.wait_type("assistant.done")["payload"]["status"] == "completed", "turn completes after the reload");

    const auto after = f.sync();
    check(after["active_turn"].is_null(), "idle after done");
    check(kinds(after["items"]) == std::vector<std::string>{"user", "assistant", "confirmation", "tool", "assistant"},
          "full turn in the transcript");
    check(after["items"][0]["status"] == "completed" && after["items"][0]["in_context"] == true, "user completed, in context");
    check(after["items"][2]["status"] == "approved", "card approved");
    check(after["items"][3]["status"] == "completed", "tool completed");
    check(after["items"][4]["text"] == "Saved." && after["items"][4]["status"] == "completed", "final answer");
    check(after["revision"].get<std::uint64_t>() > snap["revision"].get<std::uint64_t>(), "revision grows");
    check(f.bridge->detach_count() == 1, "one detach counted");
    check_seq_contiguous(f);
    for (const auto& m : f.out) check_envelope(m);
}

void test_snapshot_ready_sync_and_reset() {
    MockConfig cfg;
    cfg.script = {reply("Hi there.")};
    Frontend f({cfg});
    const auto r = f.send("app.ready");
    const auto first = f.reply_of(r, "conversation.snapshot")["payload"];
    check(f.out[0]["type"] == "app.initialized" && f.out[0]["seq"] == 1, "seq starts at 1");
    check(first["items"].empty() && first["active_turn"].is_null() && first["truncated"] == false, "empty snapshot");
    const std::string conversation = first["conversation_id"].get<std::string>();
    check(!conversation.empty() && first["engine"].is_object(), "conversation id and engine status");
    f.pump_until([&] { return f.bridge->engine_ready(); }, "engine ready");

    const auto sid = f.send("assistant.submit", {{"text", "hello"}});
    const auto turn = f.result_for(sid)["payload"]["turn_id"].get<std::uint64_t>();
    f.wait([&](const json& m) { return m["type"] == "assistant.done"; }, 3s, "done");
    const auto snap = f.sync();
    check(snap["reason"] == "sync" && snap["conversation_id"] == conversation, "same conversation");
    check(kinds(snap["items"]) == std::vector<std::string>{"user", "assistant"}, "user + assistant");
    const auto& u = snap["items"][0];
    const auto& a = snap["items"][1];
    check(u["turn_id"] == turn && u["text"] == "hello" && u["in_context"] == true, "user item");
    check(a["text"] == "Hi there." && a["status"] == "completed", "assistant item");
    check(u["created_at"].get<std::int64_t>() > 1'600'000'000'000 && a["finished_at"] >= a["created_at"],
          "real timestamps");
    check(u["id"] != a["id"], "unique item ids");
    check(snap["context_turns"] == 1, "one turn in the model's context");
    const auto upd = f.wait([](const json& m) { return m["type"] == "conversation.updated"; }, 3s, "updated");
    check(upd["payload"]["context_turn_ids"] == json::array({turn}), "context_turn_ids on conversation.updated");

    const auto n = f.send("conversation.new");
    check(f.result_for(n)["payload"]["conversation_id"] != conversation, "new conversation id");
    const auto reset = f.reply_of(n, "conversation.snapshot")["payload"];
    check(reset["reason"] == "reset" && reset["items"].empty() && reset["context_turns"] == 0, "reset snapshot");
    check(reset["conversation_id"] != conversation, "snapshot has the new id");
    check_seq_contiguous(f);
}

void test_snapshot_cancel_and_failure() {
    {
        MockConfig gated;
        gated.gate_each_turn = true;
        Frontend f({gated});
        f.ready();
        const auto sid = f.send("assistant.submit", {{"text", "slow"}});
        const auto turn = f.result_for(sid)["payload"]["turn_id"].get<std::uint64_t>();
        const auto during = f.sync();
        check(during["active_turn"]["turn_id"] == turn && during["active_turn"]["phase"] == "thinking", "thinking");
        f.send("assistant.cancel", {{"turn_id", turn}});
        check(f.sync()["active_turn"]["phase"] == "cancelling", "cancelling until done");
        check(f.wait_type("assistant.done")["payload"]["status"] == "cancelled", "cancelled");
        const auto after = f.sync();
        check(after["active_turn"].is_null(), "idle");
        check(after["items"].size() == 1 && after["items"][0]["status"] == "cancelled"
              && after["items"][0]["in_context"] == false, "cancelled turn is shown but not in context");
        check(after["context_turns"] == 0, "nothing in the model's context");
    }
    {
        MockTurnStep fail;
        fail.kind = MockTurnStep::Kind::Fail;
        fail.fail_code = arn::core::ErrorCode::rate_limited;
        fail.text = "slow down";
        MockConfig cfg;
        cfg.script = {fail};
        Frontend f({cfg});
        f.ready();
        f.send("assistant.submit", {{"text", "hi"}});
        check(f.wait_type("assistant.done")["payload"]["status"] == "failed", "failed");
        const auto snap = f.sync();
        check(kinds(snap["items"]) == std::vector<std::string>{"user", "error"}, "user + error");
        check(snap["items"][0]["status"] == "failed" && snap["items"][0]["in_context"] == false, "failed user item");
        check(snap["items"][1]["code"] == "rate_limited" && snap["items"][1]["message"] == "slow down", "typed error item");
    }
}

void test_snapshot_after_provider_change() {
    MockConfig first;
    first.script = {reply("Paris.")};
    Frontend f({first, MockConfig{}});
    f.ready();
    f.send("assistant.submit", {{"text", "Capital of France?"}});
    f.wait_type("assistant.done");
    const auto u = f.send("settings.update", {{"selected_model", "mock-default"}});
    check(f.result_for(u)["payload"]["ok"] == true, "model change");
    f.wait([](const json& m) { return m["type"] == "conversation.updated" && m["payload"]["reason"] == "restored"; },
           3s, "restored");
    const auto snap = f.sync();
    check(kinds(snap["items"]) == std::vector<std::string>{"user", "assistant", "notice"}, "history kept + notice");
    check(snap["items"][2]["notice"] == "restored", "restored notice");
    check(snap["items"][0]["in_context"] == true, "carried turn still in context");
    check(snap["engine"]["state"] == "ready", "engine in snapshot");

    // Switch to a provider without a key: the transcript stays, the engine is unavailable.
    f.send("settings.update", {{"selected_provider", "gemini"}});
    f.wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "unavailable"; },
           3s, "unavailable");
    const auto s2 = f.sync();
    check(s2["items"].size() == 3 && s2["engine"]["state"] == "unavailable", "transcript survives provider change");
}

void test_transcript_bounded() {
    MockConfig cfg;
    for (int i = 0; i < 6; ++i) cfg.script.push_back(reply("answer " + std::to_string(i)));
    arnday::shell::TranscriptLimits limits;
    limits.max_items = 5;
    Frontend f({cfg}, 60s, limits);
    f.ready();
    for (int i = 0; i < 6; ++i) {
        f.send("assistant.submit", {{"text", "q" + std::to_string(i)}});
        f.wait_type("assistant.done");
    }
    const auto snap = f.sync();
    check(snap["truncated"] == true && snap["items"].size() <= 5, "bounded transcript");
    check(snap["items"].back()["text"] == "answer 5", "newest kept");
    check(snap["items"].front()["kind"] == "user", "whole turns dropped (starts with a user item)");
}

void test_api_keys_are_write_only() {
    Frontend f({MockConfig{}});
    f.ready();
    const std::string key = "sk-test-0123456789-ABCDEFGHIJ";
    const auto id = f.send("secrets.set_api_key", {{"provider", "gemini"}, {"api_key", key}});
    const auto r = f.result_for(id)["payload"];
    check(r["ok"] == true && r["api_key_configured"] == true && r["provider"] == "gemini", "key saved");
    check(f.store->values.at(arnday::secret_id_for(arnday::ProviderId::gemini)) == key, "exact key in the OS store");
    const auto upd = f.reply_of(id, "settings.updated")["payload"];
    bool gemini_configured = false;
    for (const auto& p : upd["providers"]) {
        check(p["api_key_configured"].is_boolean() && !p.contains("api_key"), "booleans only");
        if (p["id"] == "gemini") gemini_configured = p["api_key_configured"] == true;
    }
    check(gemini_configured, "gemini now configured");
    check(upd["selected_provider"] == "mock", "selection untouched");

    const auto m = f.send("secrets.set_api_key", {{"provider", "mock"}, {"api_key", key}});
    check(f.result_for(m)["payload"]["error"]["code"] == "key_not_required", "mock needs no key");
    const auto u = f.send("secrets.set_api_key", {{"provider", "notaprovider"}, {"api_key", key}});
    check(f.result_for(u)["payload"]["error"]["code"] == "unknown_provider", "unknown provider");
    const int writes = f.store->writes;
    const auto bad = f.send("secrets.set_api_key", {{"provider", "gemini"}, {"api_key", "two words"}});
    check(f.result_for(bad)["payload"]["error"]["code"] == "invalid_api_key", "invalid key refused");
    check(f.store->writes == writes, "an invalid key never reaches the store");

    // Nothing the page received, and nothing in settings.json, contains the key.
    check(!contains_text(f, key) && !contains_text(f, "sk-test"), "the key is never sent back");
    std::ifstream in(f.settings);
    const std::string settings_text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    check(!settings_text.empty() && settings_text.find(key) == std::string::npos, "the key is not in settings.json");

    const auto c = f.send("secrets.clear_api_key", {{"provider", "gemini"}});
    const auto cr = f.result_for(c)["payload"];
    check(cr["ok"] == true && cr["api_key_configured"] == false && f.store->values.empty(), "key removed");
    const auto c2 = f.send("secrets.clear_api_key", {{"provider", "gemini"}});
    check(f.result_for(c2)["payload"]["ok"] == true, "removing an absent key is fine");
}

void test_api_key_store_failures() {
    Frontend f({MockConfig{}});
    f.ready();
    const std::string key = "sk-fail-ABCDEFGHIJKLMNOP";
    f.store->mode = MemoryStore::Mode::Unsupported;
    const auto a = f.send("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", key}});
    check(f.result_for(a)["payload"]["error"]["code"] == "secret_store_unsupported", "unsupported is not faked as saved");
    f.store->mode = MemoryStore::Mode::Error;
    const auto b = f.send("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", key}});
    const auto br = f.result_for(b)["payload"];
    check(br["error"]["code"] == "secret_store_failed", "backend failure reported");
    check(!contains_text(f, key), "the store's error text (which contains the key) is never forwarded");
    const auto c = f.send("secrets.clear_api_key", {{"provider", "openrouter"}});
    check(f.result_for(c)["payload"]["error"]["code"] == "secret_store_failed", "clear failure reported");
    f.store->mode = MemoryStore::Mode::Ok;
    const auto s = f.send("settings.get");
    (void)f.result_for(s);
    for (const auto& p : f.reply_of(s, "settings.updated")["payload"]["providers"]) {
        if (p["id"] == "openrouter") check(p["api_key_configured"] == false, "still not configured");
    }
}

void test_api_key_enables_selected_provider() {
    MockConfig answer;
    answer.script = {reply("Now with a key.")};
    MockConfig gated;
    gated.gate_each_turn = true;
    Frontend f({MockConfig{}, answer, gated});   // engine 1: mock, 2: gemini (key), 3: model change
    f.ready();
    f.send("settings.update", {{"selected_provider", "gemini"}});
    f.wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "unavailable"; },
           3s, "unavailable without key");
    const auto k = f.send("secrets.set_api_key", {{"provider", "gemini"}, {"api_key", "AIza-test-key-123456"}});
    check(f.result_for(k)["payload"]["ok"] == true, "key saved");
    f.wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "ready"; },
           3s, "engine ready with the key");
    const auto snap = f.sync();
    check(!snap["items"].empty() && snap["items"].back()["notice"] == "engine_changed", "notice: who answers now");
    bool live_notice = false;
    for (const auto& m : f.out) live_notice = live_notice || (m["type"] == "conversation.notice"
                                                              && m["payload"]["notice"] == "engine_changed");
    check(live_notice, "the same notice is sent live (conversation.notice)");
    const auto s = f.send("assistant.submit", {{"text", "hi"}});
    check(f.result_for(s)["payload"]["ok"] == true, "prompt accepted after saving the key");
    check(f.wait_type("assistant.done")["payload"]["status"] == "completed", "answered");

    // Replace the key of the selected provider while a turn runs: refused (busy).
    f.send("settings.update", {{"selected_model", "mock-default"}});   // engine #2 (gated)
    f.wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "ready"; }, 3s, "ready");
    const auto s2 = f.send("assistant.submit", {{"text", "slow"}});
    check(f.result_for(s2)["payload"]["ok"] == true, "gated turn");
    const auto busy = f.send("secrets.set_api_key", {{"provider", "gemini"}, {"api_key", "AIza-other-key-999"}});
    check(f.result_for(busy)["payload"]["error"]["code"] == "busy", "busy while the provider answers");
    const auto other = f.send("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", "sk-or-xyz-123456"}});
    check(f.result_for(other)["payload"]["ok"] == true, "another provider's key can be saved meanwhile");
    f.send("assistant.cancel");
    f.wait_type("assistant.done");
    const auto clr = f.send("secrets.clear_api_key", {{"provider", "gemini"}});
    check(f.result_for(clr)["payload"]["ok"] == true, "cleared");
    f.wait([](const json& m) { return m["type"] == "engine.status" && m["payload"]["state"] == "unavailable"; },
           3s, "unavailable after clearing the selected provider's key");
}

void test_shutdown_is_clean_and_final() {
    MockConfig cfg;
    cfg.script = {tool("call-1"), reply("x")};
    Frontend f({cfg});
    f.ready();
    f.send("assistant.submit", {{"text", "pending at close"}});
    f.wait_type("confirmation.requested");
    const auto t0 = std::chrono::steady_clock::now();
    f.bridge->shutdown();
    check(std::chrono::steady_clock::now() - t0 < 1s, "shutdown with a pending confirmation is fast");
    check(f.bridge->is_shut_down() && !f.bridge->engine_exists(), "engine stopped and released");
    const auto before = f.out.size();
    f.send("assistant.submit", {{"text", "after close"}});
    f.bridge->pump();
    check(f.out.size() == before, "nothing accepted or sent after shutdown");
    f.bridge->shutdown(); // idempotent
}

} // namespace

int main() {
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        {"nothing before app.ready; app.initialized", test_nothing_sent_before_app_ready_then_initialized},
        {"origin checks and duplicate ids", test_origin_and_duplicates},
        {"rejections are answered", test_rejections_are_answered},
        {"turn lifecycle and turn ids", test_turn_lifecycle_and_ids},
        {"busy / not ready / cancel", test_busy_and_not_ready},
        {"confirmation lifecycle and tool events", test_confirmation_lifecycle_and_tools},
        {"confirmation timeout resolved", test_confirmation_timeout_is_resolved},
        {"typed errors", test_errors_are_typed},
        {"conversation.new and settings carry-over", test_conversation_new_and_settings_carry_over},
        {"provider without key", test_provider_without_key_reports_unavailable},
        {"page reload keeps the running turn (M3)", test_page_reload_restores_running_turn},
        {"snapshot: ready, sync, reset (M3)", test_snapshot_ready_sync_and_reset},
        {"snapshot: cancel and failure (M3)", test_snapshot_cancel_and_failure},
        {"snapshot after provider change (M3)", test_snapshot_after_provider_change},
        {"transcript is bounded (M3)", test_transcript_bounded},
        {"API keys are write-only (M3)", test_api_keys_are_write_only},
        {"API key store failures (M3)", test_api_key_store_failures},
        {"API key enables the selected provider (M3)", test_api_key_enables_selected_provider},
        {"shutdown clean and final", test_shutdown_is_clean_and_final},
    };
    int failed = 0;
    for (const auto& t : tests) {
        try {
            t.fn();
            std::cout << "[ ok ] " << t.name << '\n';
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << t.name << ": " << ex.what() << '\n';
        }
    }
    std::cout << (failed ? "Shell bridge tests FAILED" : "Shell bridge tests passed") << " (" << g_checks << " checks)\n";
    return failed ? 1 : 0;
}
