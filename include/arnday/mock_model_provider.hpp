// SPDX-License-Identifier: MIT
//
// mock_model_provider.hpp — Deterministic offline test double for
// `arn::core::IModelProvider`. Not a production backend; not user-selectable.
//
// Usage rules:
//   * Linked only into test executables and the development REPL main.
//   * Never registered as a production provider.
//   * Never exposed in future UI provider dropdowns.
//   * Drop the include from any non-test/REPL translation unit.
//
// The class is intentionally a separate header so it cannot accidentally be
// pulled into the main `arnday_core` library via a transitive include.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <arn/core/agent/agent_session.hpp>
#include <arn/core/provider/model_provider.hpp>

namespace arnday {
namespace testing {

/// Description of a single canned step the MockModelProvider will execute
/// during its next `start_turn` / `continue_turn` call sequence. Steps are
/// consumed FIFO; the mock advances to the next step after each model call
/// or tool round, until exhaustion at which point it falls back to the
/// `default_response_text` string.
struct MockTurnStep {
    enum class Kind {
        /// Emit this exact text via on_text in one chunk, then return
        /// ModelTurn{ok=true, text=..., tool_calls=[]}.
        ReplyText,
        /// Emit text and request a tool call. The provider will populate
        /// `tool_id` and pass `arguments` to the registry.
        CallTool,
        /// Run any number of `Continue` steps, then do `ReplyText`.
        Continue,
    };
    Kind kind{Kind::ReplyText};
    std::string text;             // emitted text
    std::string tool_name;        // when kind == CallTool
    std::string tool_id;          // when kind == CallTool
    nlohmann::json tool_arguments; // when kind == CallTool
};

/// Configurable knobs for the mock. Optional: sensible defaults are used.
struct MockConfig {
    std::string provider_name{"Mock"};
    std::vector<std::string> model_list{"mock-default"};
    std::string preferred{"mock-default"};

    /// Canned turn sequence. If empty, the mock replies with
    /// `default_response_text`.
    std::vector<MockTurnStep> script;

    /// Used when the script is exhausted or empty.
    std::string default_response_text{
        "Mock response. Configure the script to drive deterministic scenarios."
    };

    /// If non-zero, the mock pauses this long at the start of each turn to
    /// simulate network latency. Tests use this in combination with the
    /// `turn_started` notification to exercise cancellation deterministically.
    std::chrono::milliseconds simulate_latency{std::chrono::milliseconds{0}};

    /// Set to make the mock block indefinitely at the start of each turn
    /// until `release_next_turn()` is called. Use this in cancellation tests
    /// so the test does not depend on wall-clock timing.
    bool gate_each_turn{false};
};

/// Mock IModelProvider. All public methods are safe to call from any thread
/// matching the contract in arn_core: methods are called by
/// AgentSession::prompt on the worker thread, so test code does not need to
/// synchronize beyond what the AgentSession itself requires. Cancellation
/// APIs (`cancel_active_request`) are documented thread-safe; we honor that.
class MockModelProvider final : public arn::core::IModelProvider {
public:
    explicit MockModelProvider(MockConfig cfg = {});

    // ---- IModelProvider ----------------------------------------------
    [[nodiscard]] arn::core::ProviderType type() const noexcept override {
        return arn::core::ProviderType::custom;
    }
    [[nodiscard]] std::string_view name() const noexcept override {
        return cfg_.provider_name;
    }
    [[nodiscard]] std::string preferred_model(
        const std::vector<std::string>& models) const override;

    [[nodiscard]] arn::core::ApiResult list_models(
        const std::string& api_key,
        const std::atomic_bool* cancel_requested = nullptr) override;

    [[nodiscard]] arn::core::ModelTurn start_turn(
        const std::string& api_key, const std::string& model,
        const std::string& system_instruction, const std::string& user_prompt,
        const arn::core::ToolRegistry& tools,
        const arn::core::StreamCallbacks& callbacks = {},
        const std::atomic_bool* cancel_requested = nullptr) override;

    [[nodiscard]] arn::core::ModelTurn continue_turn(
        const std::string& api_key, const std::string& model,
        const std::string& system_instruction,
        const std::vector<arn::core::ToolResponse>& tool_responses,
        const arn::core::ToolRegistry& tools,
        const arn::core::StreamCallbacks& callbacks = {},
        const std::atomic_bool* cancel_requested = nullptr) override;

    void trim_history(std::size_t max_entries) override { (void)max_entries; }
    void cancel_active_request() override;
    void reset_session() override;
    [[nodiscard]] std::size_t session_entries() const noexcept override {
        return turn_count_.load();
    }

    // ---- Mock-only helpers (test API) -------------------------------
    /// If gate_each_turn is set, this releases the next turn.
    void release_next_turn();

    /// Notify when a turn begins (after gate/waits). Used by cancellation
    /// tests to coordinate a precise release of cancel_active_request().
    using TurnStartedCallback = std::function<void()>;
    void set_turn_started_callback(TurnStartedCallback cb) {
        std::lock_guard lk(mtx_);
        turn_started_cb_ = std::move(cb);
    }

private:
    void wait_for_release_or_cancel(const std::atomic_bool* cancel_requested);
    arn::core::ModelTurn execute_step(const arn::core::StreamCallbacks& cb,
                                      const std::atomic_bool* cancel);
    static std::size_t choose_tool_id();

    MockConfig cfg_;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    bool released_{true};
    bool cancel_requested_internal_{false};
    std::size_t cursor_{0};
    std::atomic<bool> cancelled_{false};
    std::atomic<std::size_t> turn_count_{0};
    TurnStartedCallback turn_started_cb_;
};

} // namespace testing
} // namespace arnday
