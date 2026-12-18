// SPDX-License-Identifier: MIT
//
// tests/engine_confirmation_test.cpp — drives the MemoryNoteTool via the
// mock to exercise approve, deny, and stale-token rejection.

#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/mock_model_provider.hpp"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>

using namespace std::chrono_literals;
namespace arnday_confirm_test {

void check(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

[[nodiscard]] bool wait_until(
    std::chrono::milliseconds total,
    std::function<bool()> pred) {
    const auto deadline = std::chrono::steady_clock::now() + total;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

// Helper: drain the bus for `window` and return the last event whose kind
// matches `kind`, or nullptr if none arrived within the window.
std::optional<arnday::EngineEvent> pop_kind(
    arnday::EventBus& bus,
    arnday::EngineEventKind kind,
    std::chrono::milliseconds window) {
    std::optional<arnday::EngineEvent> found;
    const auto deadline = std::chrono::steady_clock::now() + window;
    while (std::chrono::steady_clock::now() < deadline) {
        while (auto e = bus.try_pop()) {
            if (e->kind == kind) found = std::move(*e);
        }
        if (found) return found;
        std::this_thread::sleep_for(5ms);
    }
    return std::nullopt;
}

[[nodiscard]] arnday::EngineEvent wait_for_ready(
    arnday::AssistantEngine& engine,
    std::chrono::milliseconds window) {
    auto e = pop_kind(*engine.events(), arnday::EngineEventKind::Ready, window);
    if (!e) throw std::runtime_error("no Ready event in time");
    return *e;
}

void test_approve_path() {
    arnday::testing::MockConfig cfg;
    cfg.script = {
        // First model turn requests the tool.
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::CallTool,
            /*text=*/"I'll save that for you.",
            /*tool_name=*/"memory_note",
            /*tool_id=*/"call-1",
            /*tool_arguments=*/nlohmann::json{{"note", "dark mode preferred"}}
        },
        // Second model turn after the tool result.
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::ReplyText,
            "Saved your preference."
        }
    };
    auto mock = std::make_shared<arnday::testing::MockModelProvider>(cfg);

    arnday::EngineConfig ec;
    ec.provider_override = mock;
    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");
    (void)wait_for_ready(engine, 1s);

    check(engine.submit_prompt("save that I prefer dark mode"), "submit");

    // Expect a ConfirmationRequested event.
    auto confirm_evt = pop_kind(
        *engine.events(), arnday::EngineEventKind::ConfirmationRequested, 2s);
    check(confirm_evt.has_value(), "expected ConfirmationRequested");
    check(confirm_evt->tool_name == "memory_note",
          "ConfirmationRequested tool_name mismatch");
    check(confirm_evt->changes_state, "changes_state should be true for memory_note");
    check(!confirm_evt->confirmation_token.empty(), "token must be non-empty");

    const std::string good_token = confirm_evt->confirmation_token;
    check(engine.submit_answer_confirmation(good_token, /*approved=*/true),
          "submit_answer_confirmation");

    // Expect a Done event.
    auto done = pop_kind(*engine.events(), arnday::EngineEventKind::Done, 3s);
    check(done.has_value(), "expected Done after approve");
    check(done->ok, "Done.ok must be true after approve");

    engine.shutdown();
}

void test_deny_path() {
    arnday::testing::MockConfig cfg;
    cfg.script = {
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::CallTool,
            "Attempting to save.",
            "memory_note",
            "call-2",
            nlohmann::json{{"note", "this should be denied"}}
        },
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::ReplyText,
            "OK, I won't save it."
        }
    };
    auto mock = std::make_shared<arnday::testing::MockModelProvider>(cfg);

    arnday::EngineConfig ec;
    ec.provider_override = mock;
    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");
    (void)wait_for_ready(engine, 1s);

    check(engine.submit_prompt("save that I prefer light mode"), "submit");

    auto confirm_evt = pop_kind(
        *engine.events(), arnday::EngineEventKind::ConfirmationRequested, 2s);
    check(confirm_evt.has_value(), "expected ConfirmationRequested");
    check(engine.submit_answer_confirmation(confirm_evt->confirmation_token, false),
          "submit deny");

    auto done = pop_kind(*engine.events(), arnday::EngineEventKind::Done, 3s);
    check(done.has_value(), "expected Done after deny");
    check(done->ok, "Done.ok remains true after tool denial (turn completed cleanly)");
    engine.shutdown();
}

void test_stale_token_is_rejected() {
    arnday::testing::MockConfig cfg;
    cfg.script = {
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::CallTool,
            "Saving now.",
            "memory_note",
            "call-3",
            nlohmann::json{{"note", "stale-token test"}}
        },
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::ReplyText,
            "Done."
        }
    };
    auto mock = std::make_shared<arnday::testing::MockModelProvider>(cfg);

    arnday::EngineConfig ec;
    ec.provider_override = mock;
    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");
    (void)wait_for_ready(engine, 1s);

    check(engine.submit_prompt("remember this"), "submit");

    auto confirm_evt = pop_kind(
        *engine.events(), arnday::EngineEventKind::ConfirmationRequested, 2s);
    check(confirm_evt.has_value(), "expected ConfirmationRequested");

    // M1/B3+B6: a wrong token is refused synchronously and changes nothing.
    // (Before M1 it was "accepted" and later produced an Error event, which
    // the UI treated as the end of the turn while the turn was still running.)
    check(!engine.submit_answer_confirmation("not-the-right-token", true),
          "a wrong token must be refused");

    // Now submit the real token, approved.
    check(engine.submit_answer_confirmation(confirm_evt->confirmation_token, true),
          "submit real token");
    // A second answer for the same (now resolved) token is refused too.
    check(!engine.submit_answer_confirmation(confirm_evt->confirmation_token, false),
          "a second answer for the same token must be refused");

    // The turn completes successfully and no Error event appears.
    bool saw_error = false;
    bool saw_done_ok = false;
    std::string outcome;
    check(wait_until(3s, [&]{
        while (auto e = engine.events()->try_pop()) {
            if (e->kind == arnday::EngineEventKind::Error) saw_error = true;
            if (e->kind == arnday::EngineEventKind::ConfirmationResolved) outcome = e->confirmation_outcome;
            if (e->kind == arnday::EngineEventKind::Done) saw_done_ok = e->ok;
        }
        return saw_done_ok;
    }), "expected a successful Done after the correct token is submitted");
    check(!saw_error, "a stale token must not produce an Error event");
    check(outcome == "approved", "the confirmation must resolve as approved");
    engine.shutdown();
}

} // namespace arnday_confirm_test

int main() {
    try {
        arnday_confirm_test::test_approve_path();
        arnday_confirm_test::test_deny_path();
        arnday_confirm_test::test_stale_token_is_rejected();
        std::cout << "Engine confirmation tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Engine confirmation test failed: " << ex.what() << '\n';
        return 1;
    }
}
