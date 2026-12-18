// SPDX-License-Identifier: MIT
//
// assistant_engine.hpp — ARNday headless assistant runtime.
//
// Single concrete class. Owns one `arn::core::AgentSession` on a private
// worker thread. The UI / REPL / Qt layer never touches AgentSession
// directly; it interacts only with this engine's public methods and the
// EventBus it consumes.
//
// Threading discipline (DO NOT change without re-reading the test suite):
//
//   * Normal operations (start, prompt, reset, shutdown) go through a
//     single-threaded command queue drained on the worker thread. The worker
//     thread is the sole owner of AgentSession.
//
//   * Turns use ARN Core 2.0's AgentSession::send() with a per-turn
//     std::stop_source (M1/B7). Results are typed (arn::core::Error); the
//     engine forwards the ErrorCode name, retryability and HTTP status in the
//     Error event instead of a flattened string.
//
//   * Cancellation is cross-thread: request_cancel() requests a stop on the
//     active turn's stop_source and marks every turn submitted so far as
//     cancelled (a turn still waiting in the queue is answered with
//     Cancelled + Done without reaching the model). The same stop token is
//     what ARN Core hands to the confirmation handler
//     (ConfirmationRequest::stop_token), so a Stop while a confirmation is
//     pending ends the wait at once (M1/B2).
//
//   * Confirmations run on ARN Core's ConfirmationGate. Lifecycle (M1/B3):
//     ConfirmationRequested(token) -> exactly one ConfirmationResolved(token,
//     outcome) with outcome approved | rejected | timeout | canceled, always
//     before the turn's Done. submit_answer_confirmation() answers the gate
//     directly (the worker is blocked in the gate) and returns whether the
//     answer was accepted; a stale or unknown token is simply refused and
//     never produces an Error event.
//
//   * Tool lifecycle (M1/B4) comes from ObservedTool wrappers around ARNday's
//     own tools: ToolStarted / ToolFinished with the model's call id and a
//     status, never derived from progress text.
//
//   * Streaming data (tokens / progress / tool lifecycle) is produced by ARN
//     Core callbacks that may expose std::string_view whose lifetime ends when
//     the callback returns. The engine copies into owned std::string BEFORE
//     publishing to the EventBus.
//
//   * Conversation continuity (M1/B1): the conversation lives in the
//     AgentSession. When the owner replaces the engine (provider / model /
//     key change), it calls shutdown() and then take_conversation(), and
//     passes the result to the next engine as EngineConfig::initial_conversation.
//     The worker exports it after the last completed turn (ARN Core rolls a
//     cancelled or failed turn back, so it is never half-written).
//
//   * API keys: NEVER stored as a member of this class. The engine pulls a
//     key from the injected ISecretStore only for the single
//     configure_provider() call and scrubs the local buffer immediately after.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "arnday/engine_event.hpp"
#include "arnday/event_bus.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/secret_store.hpp"

#include <arn/core/agent/agent_session.hpp>
#include <arn/core/persistence/conversation_store.hpp>
#include <arn/core/provider/model_provider.hpp>
#include <arn/core/tool/tool_registry.hpp>

namespace arnday {

// ---------------------------------------------------------------------------
// Configuration for an engine instance.
// ---------------------------------------------------------------------------
struct EngineConfig {
    /// Logical ARNday provider. Defaults to mock so first launch / tests /
    /// CI work fully offline.
    ProviderId provider_id{ProviderId::mock};

    /// ARN Core ProviderType that we actually instantiate.
    arn::core::ProviderType core_provider_type{arn::core::ProviderType::custom};

    /// Stable ARNday secret identifier. Empty means "do not read any secret".
    std::string secret_id;

    /// Optional explicit model id. Empty means the provider's preferred model.
    std::string model_id;

    /// System instruction passed to the AgentSession.
    std::string system_instruction{
        "You are a concise, helpful personal AI assistant named ARNday. "
        "Use tools when appropriate and ask before doing anything destructive."
    };

    /// Agent limits forwarded to ARN Core's AgentConfig.
    int max_tool_rounds{8};
    std::size_t max_history_entries{40};

    /// Confirmation timeout. A Stop always ends the wait immediately.
    std::chrono::milliseconds confirmation_timeout{std::chrono::seconds(60)};

    /// Injected. Default `make_platform_secret_store()` is used when nullptr.
    std::shared_ptr<ISecretStore> secret_store;

    /// Test/REPL: if non-null, the engine uses this provider directly.
    std::shared_ptr<arn::core::IModelProvider> provider_override;

    /// Conversation to continue (M1/B1): typically the result of the previous
    /// engine's take_conversation(). Imported after the provider is configured;
    /// on failure an Error (stage Conversation) is published and the session
    /// starts empty — the history is never partially applied.
    std::optional<arn::core::Conversation> initial_conversation;
};

// ---------------------------------------------------------------------------
// Commands — pushed by the UI thread, executed serially on the worker.
// ---------------------------------------------------------------------------
struct EngineCommandPrompt {
    std::uint64_t turn_id{0};
    std::string text;
};
struct EngineCommandReset {};
struct EngineCommandShutdown {};

using EngineCommand = std::variant<
    EngineCommandPrompt,
    EngineCommandReset,
    EngineCommandShutdown
>;

// ---------------------------------------------------------------------------
// AssistantEngine
// ---------------------------------------------------------------------------
class AssistantEngine {
public:
    explicit AssistantEngine(EngineConfig cfg);
    ~AssistantEngine();

    AssistantEngine(const AssistantEngine&) = delete;
    AssistantEngine& operator=(const AssistantEngine&) = delete;

    // ----- Lifecycle ---------------------------------------------------

    /// Spin the worker thread; configure the provider; emit Ready.
    [[nodiscard]] bool start();

    /// Stop the worker thread gracefully. Idempotent. Safe from any thread.
    void shutdown();

    [[nodiscard]] bool running() const noexcept { return running_.load(); }

    // ----- Commands from the UI / REPL ---------------------------------

    /// Queue a user prompt. Returns the turn id (> 0) every event of this
    /// turn carries, or 0 if the engine is not running.
    std::uint64_t submit_prompt(std::string text);

    /// Cancel the active turn and every turn submitted before this call.
    /// Thread-safe, never blocks; a pending confirmation ends immediately.
    void request_cancel();

    /// Queue a session reset (clears the conversation).
    bool submit_reset();

    /// Answer the pending confirmation. Returns true only if `token` is the
    /// confirmation currently waiting and the answer was accepted. Stale,
    /// unknown or already-resolved tokens return false and change nothing.
    bool submit_answer_confirmation(std::string token, bool approved);

    // ----- Conversation continuity (M1/B1) ------------------------------

    /// After shutdown(): the conversation as of the last completed turn, or
    /// nullopt if the provider was never configured, the conversation could
    /// not be exported, or shutdown() has not completed. Returns it once.
    [[nodiscard]] std::optional<arn::core::Conversation> take_conversation();

    // ----- Event observation ------------------------------------------

    [[nodiscard]] EventBus* events() noexcept { return &events_; }

    /// Drains all currently pending events into `out`; returns the count.
    std::size_t drain_events(std::vector<EngineEvent>& out);

    [[nodiscard]] const EngineConfig& config() const noexcept { return cfg_; }

private:
    void worker_main();
    void worker_configure();
    void worker_handle_command(EngineCommand cmd);
    void worker_handle_prompt(const EngineCommandPrompt& cmd);
    void worker_reset_session();
    void worker_export_conversation();

    std::optional<std::string> fetch_api_key() const;

    /// Worker thread / ARN Core callbacks: stamp the current turn id and push.
    void publish_event(EngineEvent ev);

    EngineConfig cfg_;

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> shutdown_requested_{false};
    std::atomic<bool> joined_{false};

    std::mutex cmd_mtx_;
    std::condition_variable cmd_cv_;
    std::vector<EngineCommand> cmd_queue_;

    // Turn bookkeeping. last_turn_id_ is the last id handed out;
    // cancel_through_ cancels every turn with id <= it. active_stop_ points at
    // the running turn's stop_source (guarded by stop_mtx_).
    std::atomic<std::uint64_t> last_turn_id_{0};
    std::atomic<std::uint64_t> cancel_through_{0};
    std::atomic<std::uint64_t> current_turn_{0};
    std::mutex stop_mtx_;
    std::stop_source* active_stop_{nullptr};

    // Owned exclusively by the worker thread.
    std::unique_ptr<arn::core::AgentSession> session_;
    std::shared_ptr<arn::core::ToolRegistry> tools_;
    std::vector<std::string> scratchpad_;
    bool provider_configured_{false};

    // Written by the worker before it exits, read after join (take_conversation).
    std::optional<arn::core::Conversation> final_conversation_;

    std::unique_ptr<class ApprovalBridge> approval_; // defined in the .cpp

    EventBus events_;

    static constexpr const char* kMockKey = "mock-key-not-a-real-credential";
    static constexpr const char* kConversationId = "arnday-current";
};

class ApprovalBridge;

} // namespace arnday
