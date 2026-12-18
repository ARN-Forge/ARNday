// SPDX-License-Identifier: MIT
//
// mock_model_provider.hpp — Deterministic offline test double built on ARN
// Core 2.0's stateless provider API (`arn::core::ChatModelProvider`). Not a
// production backend; not user-selectable.
//
// M1/B5: the previous mock implemented the older *stateful* IModelProvider
// API (start_turn / continue_turn), which made AgentSession refuse
// export_conversation / import_conversation with invalid_configuration — so
// the default "Mock / Development" provider could not carry or persist a
// conversation. As a ChatModelProvider, AgentSession owns the history and
// sends complete requests, exactly as with the real providers.
//
// Usage rules:
//   * Linked only into test executables, the development REPL and the GUI's
//     offline "Mock / Development" mode (arnday_dev library).
//   * Never registered as a production provider.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <arn/core/error.hpp>
#include <arn/core/provider/chat_model_provider.hpp>

namespace arnday {
namespace testing {

/// One canned model answer. Steps are consumed FIFO, one per model request
/// (a turn with a tool call makes two requests: the call, then the answer).
/// When the script is exhausted the mock answers `default_response_text`.
struct MockTurnStep {
    enum class Kind {
        /// Stream `text`, finish the answer.
        ReplyText,
        /// Stream `text` (may be empty) and request one tool call.
        CallTool,
        /// Same as ReplyText (kept for older scripts).
        Continue,
        /// Fail the request with a classified ARN Core error (`fail_code`,
        /// `text` as the message) after streaming nothing.
        Fail,
    };
    Kind kind{Kind::ReplyText};
    std::string text;              // streamed text, or the error message for Fail
    std::string tool_name;         // CallTool
    std::string tool_id;           // CallTool (generated when empty)
    nlohmann::json tool_arguments; // CallTool
    arn::core::ErrorCode fail_code{arn::core::ErrorCode::provider_error}; // Fail
    std::optional<int> fail_http_status;                                  // Fail
};

/// Configurable knobs for the mock. Optional: sensible defaults are used.
struct MockConfig {
    std::string provider_name{"Mock"};
    std::vector<std::string> model_list{"mock-default"};
    std::string preferred{"mock-default"};
    std::vector<MockTurnStep> script;
    std::string default_response_text{
        "Mock response. Configure the script to drive deterministic scenarios."
    };
    /// Pause at the start of each request (simulated latency); cancellable.
    std::chrono::milliseconds simulate_latency{std::chrono::milliseconds{0}};
    /// Block every request until release_next_turn() (or cancellation), so
    /// tests can coordinate with the worker thread without wall-clock timing.
    bool gate_each_turn{false};
};

class MockModelProvider final : public arn::core::ChatModelProvider {
public:
    explicit MockModelProvider(MockConfig cfg = {});
    ~MockModelProvider() override;

    // ---- IModelProvider ----------------------------------------------
    [[nodiscard]] arn::core::ProviderType type() const noexcept override {
        return arn::core::ProviderType::custom;
    }
    [[nodiscard]] std::string_view name() const noexcept override { return cfg_.provider_name; }
    [[nodiscard]] std::string preferred_model(const std::vector<std::string>& models) const override;
    [[nodiscard]] arn::core::ApiResult list_models(
        const std::string& api_key,
        const std::atomic_bool* cancel_requested = nullptr) override;
    /// The mock needs no credential (AgentSession accepts an empty key).
    [[nodiscard]] bool requires_api_key() const noexcept override { return false; }
    /// Thread-safe: wakes a request blocked in the gate or the latency wait.
    void cancel_active_request() override;

    // ---- Mock-only helpers (test API) -------------------------------
    /// If gate_each_turn is set, releases the next blocked request.
    void release_next_turn();

    /// Called at the start of every model request (before the gate), so a
    /// test knows the worker is inside the request.
    using TurnStartedCallback = std::function<void()>;
    void set_turn_started_callback(TurnStartedCallback cb) {
        std::lock_guard lk(mtx_);
        turn_started_cb_ = std::move(cb);
    }

    /// Number of model requests served so far.
    [[nodiscard]] std::size_t request_count() const noexcept { return request_count_.load(); }

    /// Copy of the conversation sent with the most recent request (what the
    /// "model" actually saw). Lets tests verify that context was carried over.
    [[nodiscard]] std::vector<arn::core::ChatMessage> last_request_messages() const;

protected:
    [[nodiscard]] arn::core::Result<arn::core::ChatResponse> complete(
        const arn::core::ChatRequest& request,
        const arn::core::GenerationSettings& generation,
        const arn::core::StreamCallbacks& callbacks,
        const std::atomic_bool* cancel) override;

private:
    /// Returns false when cancelled while waiting.
    bool wait_for_release_or_cancel(const std::atomic_bool* cancel);
    static std::size_t next_tool_id();

    MockConfig cfg_;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    bool released_{true};
    bool cancelled_{false};
    std::size_t cursor_{0};
    std::atomic<std::size_t> request_count_{0};
    TurnStartedCallback turn_started_cb_;
    std::vector<arn::core::ChatMessage> last_messages_;
};

} // namespace testing
} // namespace arnday
