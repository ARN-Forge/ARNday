// SPDX-License-Identifier: MIT
//
// tests/event_bus_test.cpp — FIFO ordering, owned payloads, blocking
// shutdown wakeup.
//
// Pure std::thread + std::atomic_bool coordination; no ARN Core required.

#include "arnday/event_bus.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace arnday_event_bus_test {

void check(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

void test_fifo_and_ownership() {
    arnday::EventBus bus;
    constexpr int N = 100;
    std::atomic<int> produced{0};

    std::thread producer([&]{
        for (int i = 0; i < N; ++i) {
            // Verify the payload owns its string: a literal that goes out of
            // scope when the lambda returns. If the bus kept a string_view,
            // the consumer would observe undefined behavior.
            std::string body = "msg-" + std::to_string(i);
            bus.push(arnday::EngineEvent::token(std::move(body)));
            produced.fetch_add(1);
        }
    });

    std::vector<std::string> received;
    while ((int)received.size() < N) {
        if (auto e = bus.try_pop_for(50ms)) {
            check(e->kind == arnday::EngineEventKind::Token,
                  "unexpected event kind");
            received.push_back(std::move(e->text));
        }
    }
    producer.join();
    check((int)received.size() == N, "all events delivered");
    for (int i = 0; i < N; ++i) {
        check(received[i] == "msg-" + std::to_string(i),
              "FIFO ordering broken at i=" + std::to_string(i));
    }
}

void test_close_wakes_blocked_consumer() {
    arnday::EventBus bus;
    std::atomic<bool> consumer_returned{false};

    std::thread consumer([&]{
        auto e = bus.try_pop_for(10s);  // block until close or event
        (void)e;
        consumer_returned = true;
    });

    std::this_thread::sleep_for(50ms);
    check(!consumer_returned.load(), "consumer should still be blocked");
    bus.close();
    consumer.join();
    check(consumer_returned.load(), "close() must wake a blocked consumer");
    check(bus.closed(), "bus reports closed after close()");
}

void test_post_close_push_is_dropped() {
    arnday::EventBus bus;
    bus.close();
    bus.push(arnday::EngineEvent::progress("ignored"));
    check(bus.size() == 0, "post-close push is dropped silently");
}

} // namespace arnday_event_bus_test

int main() {
    try {
        arnday_event_bus_test::test_fifo_and_ownership();
        arnday_event_bus_test::test_close_wakes_blocked_consumer();
        arnday_event_bus_test::test_post_close_push_is_dropped();
        std::cout << "EventBus tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "EventBus test failed: " << ex.what() << '\n';
        return 1;
    }
}
