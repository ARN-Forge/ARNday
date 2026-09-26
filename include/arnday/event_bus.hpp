// SPDX-License-Identifier: MIT
//
// event_bus.hpp — minimal cross-thread event delivery.
//
// One consumer. Multi-producer-safe. FIFO. No busy-loops.
// Close-on-shutdown so a blocked consumer wakes up with std::nullopt.
//
// Rationale:
//   * std::condition_variable + std::mutex + std::deque is exactly enough
//     for our single-consumer / multi-producer model and avoids any new
//     dependency.
//   * The consumer is the "main / future Qt" thread. Producers are the
//     engine worker and the shutdown watchdog.
//   * try_pop_for(timeout) returns std::nullopt on timeout AND on close.
//     Consumers treat both as "drain the queue then check engine state."
//
// This header is the contract; no implementation is needed because all
// methods are small and inline-friendly. We keep the .cpp file too so
// symbol definitions are centralized and so it can grow without churn.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>

#include "arnday/engine_event.hpp"

namespace arnday {

class EventBus {
public:
    EventBus() = default;
    EventBus(const EventBus&) = delete;
    EventBus& operator=(const EventBus&) = delete;

    /// Push an event from any thread. O(1) amortized. Notifies one waiter.
    void push(EngineEvent ev);

    /// Block up to @p timeout for the next event. Returns std::nullopt on
    /// timeout OR after close() has been called and the queue is drained.
    [[nodiscard]] std::optional<EngineEvent> try_pop_for(std::chrono::milliseconds timeout);

    /// Convenience: try_pop_for(std::chrono::milliseconds{0}).
    [[nodiscard]] std::optional<EngineEvent> try_pop();

    /// Wake all waiters and cause future try_pop_for calls to return nullopt
    /// once the queue is drained. Idempotent.
    void close();

    /// True after close() was called. The queue may still contain events;
    /// drain them with try_pop_for.
    [[nodiscard]] bool closed() const noexcept;

    /// Current queue depth. Mostly for tests / diagnostics.
    [[nodiscard]] std::size_t size() const;

private:
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<EngineEvent> q_;
    bool closed_{false};
};

} // namespace arnday
