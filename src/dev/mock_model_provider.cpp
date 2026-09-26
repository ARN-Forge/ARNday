// SPDX-License-Identifier: MIT
//
// mock_model_provider.cpp — deterministic test double. NOT a production
// provider; never linked into arnday_core.

#include "arnday/mock_model_provider.hpp"

#include <atomic>
#include <thread>
#include <utility>

namespace arnday {
namespace testing {

std::size_t MockModelProvider::choose_tool_id() {
    static std::atomic<std::size_t> counter{0};
    return ++counter;
}

MockModelProvider::MockModelProvider(MockConfig cfg)
    : cfg_(std::move(cfg)),
      // If the user wants to gate every turn, start with released_=false so
      // the very first turn blocks at wait_for_release_or_cancel() — matching
      // the state that reset_session() also establishes. Without this, the
      // default `released_=true` lets the first turn slip through before the
      // test has any chance to coordinate with the worker thread.
      released_(!cfg_.gate_each_turn) {}

std::string MockModelProvider::preferred_model(
    const std::vector<std::string>& models) const {
    if (!cfg_.preferred.empty()) return cfg_.preferred;
    return models.empty() ? "mock-default" : models.front();
}

arn::core::ApiResult MockModelProvider::list_models(
    const std::string&, const std::atomic_bool*) {
    return {true, "mock list", cfg_.model_list};
}

void MockModelProvider::wait_for_release_or_cancel(const std::atomic_bool* cancel) {
    if (cfg_.simulate_latency.count() > 0) {
        auto deadline = std::chrono::steady_clock::now() + cfg_.simulate_latency;
        while (std::chrono::steady_clock::now() < deadline) {
            if (cancel && cancel->load()) return;
            if (cancelled_.load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    if (cfg_.gate_each_turn) {
        std::unique_lock lock(mtx_);
        cv_.wait(lock, [&]{
            return released_ || cancelled_.load() || (cancel && cancel->load());
        });
        released_ = false;
    }
}

void MockModelProvider::cancel_active_request() {
    cancelled_.store(true, std::memory_order_release);
    {
        std::lock_guard lock(mtx_);
        released_ = true;
    }
    cv_.notify_all();
}

void MockModelProvider::release_next_turn() {
    {
        std::lock_guard lock(mtx_);
        released_ = true;
        cancelled_.store(false, std::memory_order_release);
    }
    cv_.notify_all();
}

void MockModelProvider::reset_session() {
    std::lock_guard lock(mtx_);
    cursor_ = 0;
    cancelled_.store(false, std::memory_order_release);
    released_ = !cfg_.gate_each_turn;
    turn_count_.store(0, std::memory_order_release);
}

arn::core::ModelTurn MockModelProvider::execute_step(
    const arn::core::StreamCallbacks& cb,
    const std::atomic_bool* cancel) {

    if (turn_started_cb_) turn_started_cb_();

    wait_for_release_or_cancel(cancel);

    if (cancel && cancel->load()) {
        // ModelTurn declared order: ok, text, tool_calls, error_message, cancelled
        return arn::core::ModelTurn{ .ok = false, .text = {},
                                     .tool_calls = {},
                                     .error_message = "cancelled during wait",
                                     .cancelled = true };
    }
    if (cancelled_.load()) {
        return arn::core::ModelTurn{ .ok = false, .text = {},
                                     .tool_calls = {},
                                     .error_message = "cancelled via mock cancel_active_request()",
                                     .cancelled = true };
    }

    std::size_t idx;
    {
        std::lock_guard lock(mtx_);
        idx = cursor_++;
    }

    if (idx >= cfg_.script.size()) {
        // Default fallback: emit default_response_text as a single chunk.
        if (cb.on_text && !cfg_.default_response_text.empty()) {
            cb.on_text(cfg_.default_response_text);
        }
        return arn::core::ModelTurn{ .ok = true, .text = cfg_.default_response_text,
                                     .tool_calls = {}, .error_message = {},
                                     .cancelled = false };
    }

    const auto& step = cfg_.script[idx];
    switch (step.kind) {
    case MockTurnStep::Kind::ReplyText: {
        if (cb.on_text && !step.text.empty()) cb.on_text(step.text);
        return arn::core::ModelTurn{ .ok = true, .text = step.text,
                                     .tool_calls = {}, .error_message = {},
                                     .cancelled = false };
    }
    case MockTurnStep::Kind::CallTool: {
        arn::core::ToolCall tc;
        tc.id = step.tool_id.empty()
            ? ("mock-call-" + std::to_string(choose_tool_id()))
            : step.tool_id;
        tc.name = step.tool_name;
        tc.arguments = step.tool_arguments.is_null()
            ? nlohmann::json::object()
            : step.tool_arguments;
        if (cb.on_text && !step.text.empty()) cb.on_text(step.text);
        return arn::core::ModelTurn{ .ok = true, .text = step.text,
                                     .tool_calls = { std::move(tc) },
                                     .error_message = {}, .cancelled = false };
    }
    case MockTurnStep::Kind::Continue: {
        if (cb.on_text && !step.text.empty()) cb.on_text(step.text);
        return arn::core::ModelTurn{ .ok = true, .text = step.text,
                                     .tool_calls = {}, .error_message = {},
                                     .cancelled = false };
    }
    }
    return arn::core::ModelTurn{ .ok = false, .text = {}, .tool_calls = {},
                                 .error_message = "unreachable",
                                 .cancelled = false };
}

arn::core::ModelTurn MockModelProvider::start_turn(
    const std::string&, const std::string&,
    const std::string&, const std::string&,
    const arn::core::ToolRegistry&,
    const arn::core::StreamCallbacks& cb,
    const std::atomic_bool* cancel) {

    turn_count_.fetch_add(1, std::memory_order_relaxed);
    return execute_step(cb, cancel);
}

arn::core::ModelTurn MockModelProvider::continue_turn(
    const std::string&, const std::string&,
    const std::string&,
    const std::vector<arn::core::ToolResponse>&,
    const arn::core::ToolRegistry&,
    const arn::core::StreamCallbacks& cb,
    const std::atomic_bool* cancel) {

    turn_count_.fetch_add(1, std::memory_order_relaxed);
    return execute_step(cb, cancel);
}

} // namespace testing
} // namespace arnday
