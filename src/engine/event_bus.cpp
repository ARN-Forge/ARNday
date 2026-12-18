// SPDX-License-Identifier: MIT
//
// event_bus.cpp — see header for design. Kept as a separate .cpp so the
// std::mutex/condvar/deque state lives in a single translation unit; the
// header stays short and readable.

#include "arnday/event_bus.hpp"

namespace arnday {

void EventBus::push(EngineEvent ev) {
    std::function<void()> listener;
    {
        std::lock_guard lock(m_);
        if (closed_) {
            // Late events during shutdown. Dropping is the only safe
            // policy: the consumer has already stopped reading.
            return;
        }
        q_.push_back(std::move(ev));
        listener = listener_;
    }
    cv_.notify_one();
    if (listener) listener();
}

void EventBus::set_listener(std::function<void()> listener) {
    std::lock_guard lock(m_);
    listener_ = std::move(listener);
}

std::optional<EngineEvent> EventBus::try_pop_for(std::chrono::milliseconds timeout) {
    std::unique_lock lock(m_);
    cv_.wait_for(lock, timeout, [&]{ return !q_.empty() || closed_; });
    if (q_.empty()) return std::nullopt;
    EngineEvent ev = std::move(q_.front());
    q_.pop_front();
    return ev;
}

std::optional<EngineEvent> EventBus::try_pop() {
    return try_pop_for(std::chrono::milliseconds{0});
}

void EventBus::close() {
    {
        std::lock_guard lock(m_);
        if (closed_) return;
        closed_ = true;
    }
    cv_.notify_all();
}

bool EventBus::closed() const noexcept {
    std::lock_guard lock(m_);
    return closed_;
}

std::size_t EventBus::size() const {
    std::lock_guard lock(m_);
    return q_.size();
}

} // namespace arnday
