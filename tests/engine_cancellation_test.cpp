// SPDX-License-Identifier: MIT
//
// tests/engine_cancellation_test.cpp — verifies that
// AssistantEngine::request_cancel() actually interrupts an active prompt by
// calling AgentSession::cancel_active_request() out-of-band.

#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/mock_model_provider.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>

using namespace std::chrono_literals;
namespace arnday_cancel_test {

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

void test_cancel_interrupts_blocked_turn() {
    arnday::testing::MockConfig cfg;
    cfg.gate_each_turn = true;
    cfg.default_response_text = "should never deliver this";

    auto mock = std::make_shared<arnday::testing::MockModelProvider>(cfg);

    arnday::EngineConfig ec;
    ec.provider_override = mock;

    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");

    // Wait for the engine to be Ready (configuration complete).
    std::atomic<bool> ready{false};
    std::thread reader([&]{
        while (!ready.load()) {
            if (auto e = engine.events()->try_pop()) {
                if (e->kind == arnday::EngineEventKind::Ready) ready.store(true);
            } else {
                std::this_thread::sleep_for(5ms);
            }
        }
    });
    check(wait_until(2s, [&]{ return ready.load(); }), "engine did not become Ready");
    reader.join();

    // Submit a prompt that will block inside the mock until release_next_turn()
    // or cancel_active_request().
    // Wait for the mock to register that the turn has started.
    // IMPORTANT: install the callback BEFORE submit_prompt; otherwise the
    // worker thread may already be past execute_step's turn_started_cb_
    // invocation when we set it, and the cv-wait never wakes the test.
    std::atomic<bool> turn_started{false};
    mock->set_turn_started_callback([&]{
        turn_started.store(true);
    });
    check(engine.submit_prompt("trigger a long turn"), "submit_prompt");
    check(wait_until(2s, [&]{ return turn_started.load(); }),
          "expected turn_started callback after submitting prompt");

    // Out-of-band cancel.
    engine.request_cancel();

    // Expect either Cancelled + Done(cancelled=true) OR an Error event.
    bool got_cancelled_event = false;
    bool got_done = false;
    check(wait_until(3s, [&]{
        while (auto e = engine.events()->try_pop()) {
            if (e->kind == arnday::EngineEventKind::Cancelled) got_cancelled_event = true;
            if (e->kind == arnday::EngineEventKind::Done) {
                got_done = true;
                check(e->was_cancelled, "Done.was_cancelled must be true after cancel");
            }
        }
        return got_done;
    }), "expected Done after cancel within 3s");
    check(got_cancelled_event || got_done,
          "expected a Cancelled or Done event after cancel");

    engine.shutdown();
}

void test_shutdown_during_active_turn_returns() {
    arnday::testing::MockConfig cfg;
    cfg.gate_each_turn = true;
    auto mock = std::make_shared<arnday::testing::MockModelProvider>(cfg);

    arnday::EngineConfig ec;
    ec.provider_override = mock;

    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");

    // Drain any startup events (Ready) so the next wait_until is not
    // satisfied by leftover events.
    {
        std::atomic<bool> ready_seen{false};
        std::thread reader([&]{
            while (!ready_seen.load()) {
                if (auto e = engine.events()->try_pop()) {
                    if (e->kind == arnday::EngineEventKind::Ready) ready_seen.store(true);
                } else {
                    std::this_thread::sleep_for(5ms);
                }
            }
        });
        check(wait_until(2s, [&]{ return ready_seen.load(); }),
              "shutdown-test: engine did not become Ready");
        reader.join();
    }

    // Install the turn-started callback BEFORE submitting the prompt so we
    // can't miss it (the callback fires from inside execute_step, which
    // runs only once the worker dequeues the prompt command).
    std::atomic<bool> started{false};
    mock->set_turn_started_callback([&]{ started.store(true); });
    check(engine.submit_prompt("hold"), "submit");
    check(wait_until(3s, [&]{ return started.load(); }), "turn_started");

    // Don't release — go straight to shutdown. Must not hang.
    const auto begin = std::chrono::steady_clock::now();
    engine.shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    check(elapsed < 2s,
          std::string("shutdown took too long: ")
          + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count())
          + "ms");
}

} // namespace arnday_cancel_test

int main() {
    try {
        arnday_cancel_test::test_cancel_interrupts_blocked_turn();
        arnday_cancel_test::test_shutdown_during_active_turn_returns();
        std::cout << "Engine cancellation tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Engine cancellation test failed: " << ex.what() << '\n';
        return 1;
    }
}
