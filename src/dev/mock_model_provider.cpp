// SPDX-License-Identifier: MIT
//
// mock_model_provider.cpp — deterministic stateless test double (see header).
// NOT a production provider; never linked into arnday_core / arnday_engine.

#include "arnday/mock_model_provider.hpp"

#include <thread>
#include <utility>

namespace arnday {
namespace testing {

std::size_t MockModelProvider::next_tool_id() {
    static std::atomic<std::size_t> counter{0};
    return ++counter;
}

MockModelProvider::MockModelProvider(MockConfig cfg)
    : cfg_(std::move(cfg)),
      // With gate_each_turn the very first request must block too, until the
      // test calls release_next_turn().
      released_(!cfg_.gate_each_turn) {}

MockModelProvider::~MockModelProvider() = default;

std::string MockModelProvider::preferred_model(const std::vector<std::string>& models) const {
    if (!cfg_.preferred.empty()) return cfg_.preferred;
    return models.empty() ? "mock-default" : models.front();
}

arn::core::ApiResult MockModelProvider::list_models(const std::string&, const std::atomic_bool*) {
    arn::core::ApiResult r;
    r.ok = true;
    r.message = "mock list";
    r.models = cfg_.model_list;
    return r;
}

void MockModelProvider::cancel_active_request() {
    {
        std::lock_guard lock(mtx_);
        cancelled_ = true;
    }
    cv_.notify_all();
}

void MockModelProvider::release_next_turn() {
    {
        std::lock_guard lock(mtx_);
        released_ = true;
    }
    cv_.notify_all();
}

std::vector<arn::core::ChatMessage> MockModelProvider::last_request_messages() const {
    std::lock_guard lock(mtx_);
    return last_messages_;
}

bool MockModelProvider::wait_for_release_or_cancel(const std::atomic_bool* cancel) {
    auto stopped = [&] { return cancelled_ || (cancel && cancel->load()); };
    std::unique_lock lock(mtx_);
    if (cfg_.simulate_latency.count() > 0) {
        // Cancellation wakes this through cancel_active_request(); the flag is
        // re-checked every 5 ms for callers that only set the atomic.
        const auto deadline = std::chrono::steady_clock::now() + cfg_.simulate_latency;
        while (!stopped() && std::chrono::steady_clock::now() < deadline) {
            cv_.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now()
                                                    + std::chrono::milliseconds(5)));
        }
    }
    if (cfg_.gate_each_turn) {
        while (!released_ && !stopped()) {
            cv_.wait_for(lock, std::chrono::milliseconds(5));
        }
        if (released_ && !stopped()) released_ = false; // consume one release
    }
    return !stopped();
}

arn::core::Result<arn::core::ChatResponse> MockModelProvider::complete(
    const arn::core::ChatRequest& request,
    const arn::core::GenerationSettings&,
    const arn::core::StreamCallbacks& cb,
    const std::atomic_bool* cancel) {
    request_count_.fetch_add(1, std::memory_order_relaxed);
    TurnStartedCallback started;
    {
        std::lock_guard lock(mtx_);
        // A new request starts uncancelled; a stop for *this* request arrives
        // through `cancel` / cancel_active_request() while it runs.
        cancelled_ = false;
        last_messages_.assign(request.messages.begin(), request.messages.end());
        started = turn_started_cb_;
    }
    if (started) started();

    if (!wait_for_release_or_cancel(cancel)) {
        return arn::core::fail(arn::core::ErrorCode::canceled, "Mock request cancelled.");
    }

    std::optional<MockTurnStep> step;
    {
        std::lock_guard lock(mtx_);
        if (cursor_ < cfg_.script.size()) step = cfg_.script[cursor_];
        ++cursor_;
    }

    arn::core::ChatResponse response;
    response.finish_reason = arn::core::FinishReason::stop;
    if (!step) {
        if (cb.on_text && !cfg_.default_response_text.empty()) cb.on_text(cfg_.default_response_text);
        response.message = arn::core::ChatMessage::assistant_message(cfg_.default_response_text);
        return response;
    }

    switch (step->kind) {
    case MockTurnStep::Kind::Fail: {
        arn::core::Error err = arn::core::make_error(step->fail_code,
            step->text.empty() ? "Mock failure." : step->text);
        err.http_status = step->fail_http_status;
        err.provider = cfg_.provider_name;
        return arn::core::fail(std::move(err));
    }
    case MockTurnStep::Kind::CallTool: {
        arn::core::ToolCall call;
        call.id = step->tool_id.empty() ? "mock-call-" + std::to_string(next_tool_id()) : step->tool_id;
        call.name = step->tool_name;
        call.arguments = step->tool_arguments.is_null() ? nlohmann::json::object() : step->tool_arguments;
        if (cb.on_text && !step->text.empty()) cb.on_text(step->text);
        response.message = arn::core::ChatMessage::assistant_message(step->text, {std::move(call)});
        response.finish_reason = arn::core::FinishReason::tool_calls;
        return response;
    }
    case MockTurnStep::Kind::ReplyText:
    case MockTurnStep::Kind::Continue:
        break;
    }
    if (cb.on_text && !step->text.empty()) cb.on_text(step->text);
    response.message = arn::core::ChatMessage::assistant_message(step->text);
    return response;
}

} // namespace testing
} // namespace arnday
