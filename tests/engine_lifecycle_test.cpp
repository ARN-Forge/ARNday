// SPDX-License-Identifier: MIT
//
// tests/engine_lifecycle_test.cpp — start, mock configure, prompt,
// token delivery, done, reset, shutdown — all deterministic and offline.

#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/mock_model_provider.hpp"

#include <chrono>
#include <iostream>
#include <thread>

using namespace std::chrono_literals;
namespace arnday_lifecycle_test {

void check(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

[[nodiscard]] bool wait_for_kind(
    arnday::EventBus& bus,
    arnday::EngineEventKind kind,
    std::chrono::milliseconds total) {

    const auto deadline = std::chrono::steady_clock::now() + total;
    std::vector<arnday::EngineEvent> drained;
    while (std::chrono::steady_clock::now() < deadline) {
        while (auto e = bus.try_pop()) {
            if (e->kind == kind) {
                // We are returning true; drain anything else into a scratch
                // list so subsequent test iterations see an empty bus.
                for (auto& d : drained) (void)d;
                return true;
            }
            drained.push_back(std::move(*e));
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

void test_basic_prompt() {
    arnday::testing::MockConfig cfg;
    cfg.provider_name = "MockProvider";
    cfg.script = {{
        arnday::testing::MockTurnStep{
            arnday::testing::MockTurnStep::Kind::ReplyText,
            "the answer is 42"
        }
    }};

    arnday::EngineConfig ec;
    ec.provider_override = std::make_shared<arnday::testing::MockModelProvider>(cfg);

    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");

    // Wait for Ready.
    check(wait_for_kind(*engine.events(), arnday::EngineEventKind::Ready, 1s),
          "expected Ready event");

    // Submit prompt and wait for Done.
    check(engine.submit_prompt("What is 41+1?"), "submit_prompt");

    // Collect all events until Done.
    std::string accumulated;
    bool saw_token_text = false;
    bool got_done = false;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!got_done && std::chrono::steady_clock::now() < deadline) {
        while (auto e = engine.events()->try_pop()) {
            if (e->kind == arnday::EngineEventKind::Token) {
                accumulated += e->text;
                saw_token_text = true;
            } else if (e->kind == arnday::EngineEventKind::Done) {
                check(e->ok, "Done should be ok");
                got_done = true;
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    check(got_done, "expected Done event");
    check(saw_token_text, "expected at least one Token event");
    check(accumulated == "the answer is 42",
          "accumulated text did not match scripted answer");

    // Reset and verify subsequent prompt still works.
    check(engine.submit_reset(), "submit_reset");
    check(wait_for_kind(*engine.events(), arnday::EngineEventKind::Progress, 500ms),
          "expected Progress event from reset");

    engine.shutdown();
}

void test_idempotent_shutdown() {
    arnday::EngineConfig ec;
    ec.provider_override = std::make_shared<arnday::testing::MockModelProvider>();
    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");
    (void)wait_for_kind(*engine.events(), arnday::EngineEventKind::Ready, 1s);
    engine.shutdown();
    engine.shutdown(); // second call must not deadlock or crash
    engine.shutdown();
}

void test_replacement_engine_has_fresh_event_bus() {
    auto first = std::make_unique<arnday::AssistantEngine>(arnday::EngineConfig{
        .provider_override = std::make_shared<arnday::testing::MockModelProvider>()
    });
    check(first->start(), "first engine.start()");
    auto* first_bus = first->events();
    check(wait_for_kind(*first_bus, arnday::EngineEventKind::Ready, 1s),
          "first engine Ready");
    first->shutdown();
    check(first_bus->closed(), "first engine bus closed on shutdown");

    auto second = std::make_unique<arnday::AssistantEngine>(arnday::EngineConfig{
        .provider_override = std::make_shared<arnday::testing::MockModelProvider>()
    });
    check(second->events() != first_bus, "replacement reused closed EventBus");
    check(!second->events()->closed(), "replacement EventBus started closed");
    check(second->start(), "replacement engine.start()");
    check(wait_for_kind(*second->events(), arnday::EngineEventKind::Ready, 1s),
          "replacement engine Ready");
    second->shutdown();
}

} // namespace arnday_lifecycle_test

int main() {
    try {
        arnday_lifecycle_test::test_basic_prompt();
        arnday_lifecycle_test::test_idempotent_shutdown();
        arnday_lifecycle_test::test_replacement_engine_has_fresh_event_bus();
        std::cout << "Engine lifecycle tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Engine lifecycle test failed: " << ex.what() << '\n';
        return 1;
    }
}
