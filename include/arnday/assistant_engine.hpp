// SPDX-License-Identifier: MIT
//
// assistant_engine.hpp — ARNday headless assistant runtime.
//
// Single concrete class. Owns one `arn::core::AgentSession` on a private
// worker thread. The UI / REPL / future Qt layer never touches AgentSession
// directly; it interacts only with this engine's public methods and the
// EventBus it consumes.
//
// Threading discipline (DO NOT change without re-reading the test suite):
//
//   * Normal operations (start, prompt, reset, shutdown, answer_confirmation)
//     go through a single-threaded command queue that is drained on the
//     worker thread. The worker thread is the sole owner of AgentSession.
//
//   * Cancellation is intentionally cross-thread. AgentSession's
//     `cancel_active_request()` is documented thread-safe (see ARN Core
//     docs/streaming-and-cancellation.md) and is the ONLY way to interrupt
//     a blocked `prompt()`. The command queue cannot interrupt a blocked
//     prompt (the worker is single-threaded and busy inside prompt()). The
//     engine therefore exposes a thread-safe `request_cancel()` that
//     bypasses the queue. Tests must exercise this path.
//
//   * Streaming data (tokens / progress / tool lifecycle) is produced by
//     ARN Core callbacks that may expose std::string_view whose lifetime
//     ends when the callback returns. The engine copies into owned
//     std::string BEFORE publishing to the EventBus, satisfying invariant
//     "no event payload contains borrowed ARN Core string_view data".
//
//   * Confirmation flow runs on ARN Core's `arn::core::ConfirmationGate`.
//     The engine's `ConfirmationFn` calls gate.wait() with a lambda that
//     (a) publishes a ConfirmationRequested event including a freshly
//     generated token, and (b) blocks the worker thread. The UI thread
//     later calls `answer_confirmation(token, approve)` which calls
//     gate.answer(token, approved). Wrong tokens are rejected by the gate.
//
//   * API keys: NEVER stored as a member of this class. The engine pulls a
//     key from the injected ISecretStore only for the single
//     `set_provider()` / `configure_provider()` call and scrubs the local
//     buffer immediately after. Tests inject a MockModelProvider and skip
//     secret-store lookup entirely; the engine's secret-store method is
//     unreachable in that path.

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "arnday/engine_event.hpp"
#include "arnday/event_bus.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/secret_store.hpp"

#include <arn/core/agent/agent_session.hpp>
#include <arn/core/provider/model_provider.hpp>
#include <arn/core/tool/tool_registry.hpp>

namespace arnday {

// ---------------------------------------------------------------------------
// Configuration for an engine instance.
// ---------------------------------------------------------------------------
//
// Defaults are sensible; callers may override. The engine does not consult
// any global environment variables. `provider_override` is intended for
// tests and the development REPL — supplying a non-null provider causes
// the engine to bypass secret-store lookup, which is the right behavior
// when running offline.
//
// Production code paths: leave provider_override empty and provide a
// provider_type + secret_id. The engine will:
//   1. Create the built-in provider via arn::core::create_provider(type).
//   2. Look up the API key from secret_store at secret_id.
//   3. Wire it into configure_provider().
//   4. Scrub the local key buffer.
//   5. Select the model (explicit model_id or preferred_model()).
// ---------------------------------------------------------------------------
struct EngineConfig {
    /// Logical ARNday provider. Defaults to mock so first launch / tests /
    /// CI work fully offline. The Qt GUI re-creates this with the
    /// persisted selected_provider at startup.
    ProviderId provider_id{ProviderId::mock};

    /// ARN Core ProviderType that we actually instantiate.
    /// Defaults to custom (which corresponds to ProviderId::mock via
    /// `to_core_provider_type`). Tests may override via provider_override.
    arn::core::ProviderType core_provider_type{arn::core::ProviderType::custom};

    /// Stable ARNday secret identifier. Defaults to the standard one for
    /// the chosen provider_id. Empty means "do not read any secret".
    /// Always empty when provider_id == ProviderId::mock.
    std::string secret_id;

    /// Optional explicit model id. Empty means use the provider's
    /// preferred_model() after configure_provider().
    std::string model_id;

    /// System instruction passed to AgentSession::set_system_instruction.
    std::string system_instruction{
        "You are a concise, helpful personal AI assistant named ARNday. "
        "Use tools when appropriate and ask before doing anything destructive."
    };

    /// Agent limits forwarded to ARN Core's AgentConfig.
    int max_tool_rounds{8};
    std::size_t max_history_entries{40};

    /// Confirmation timeout (ms). Default 60s — short enough that the
    /// REPL and Qt UI stay responsive; long enough that humans notice.
    std::chrono::milliseconds confirmation_timeout{std::chrono::seconds(60)};

    /// Injected. The engine never owns this; the caller must keep it alive
    /// at least until shutdown() returns. Default-constructed
    /// `make_platform_secret_store()` is used when nullptr.
    std::shared_ptr<ISecretStore> secret_store;

    /// Test/REPL ONLY: if non-null, the engine uses this provider directly.
    /// A mock override uses a deterministic fake key and never consults the
    /// secret store. A production override still obtains its credential from
    /// secret_store; this makes the production credential path testable
    /// offline without changing the application-facing ownership model.
    std::shared_ptr<arn::core::IModelProvider> provider_override;
};

// ---------------------------------------------------------------------------
// Commands — pushed by the UI thread, executed serially on the worker.
// ---------------------------------------------------------------------------
struct EngineCommandPrompt {
    std::string text;
};
struct EngineCommandReset {};
struct EngineCommandShutdown {};
struct EngineCommandAnswerConfirmation {
    std::string token;
    bool approved{false};
};
struct EngineCommandNoop {}; // internal keep-alive for the queue

using EngineCommand = std::variant<
    EngineCommandPrompt,
    EngineCommandReset,
    EngineCommandShutdown,
    EngineCommandAnswerConfirmation,
    EngineCommandNoop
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

    /// Spin the worker thread; configure the (real or mock) provider; emit
    /// Ready. Returns false synchronously if the worker thread could not be
    /// started. Configuration errors are reported asynchronously as
    /// EngineEvent::Error events on the bus.
    [[nodiscard]] bool start();

    /// Stop the worker thread gracefully. Idempotent. Safe to call from any
    /// thread.
    void shutdown();

    [[nodiscard]] bool running() const noexcept { return running_.load(); }

    // ----- Commands from the UI / REPL ---------------------------------

    /// Queue a user prompt. Returns false if not running.
    bool submit_prompt(std::string text);

    /// Out-of-band cancel of the active turn. Thread-safe.
    /// Implemented via AgentSession::cancel_active_request(), which is
    /// documented thread-safe by ARN Core. See docs above for rationale.
    void request_cancel();

    /// Queue a session reset. Clears conversation history on the provider.
    bool submit_reset();

    /// Queue an answer to a previously-emitted ConfirmationRequested.
    /// Tokens are matched exactly; mismatches are ignored. The engine also
    /// forwards the answer OUT-OF-BAND to the gate (mirroring the
    /// cancellation path) because the worker thread is normally blocked in
    /// `gate.wait()` and cannot drain its own command queue until the gate
    /// unblocks. We must therefore answer the gate directly.
    bool submit_answer_confirmation(std::string token, bool approved);

    // ----- Event observation ------------------------------------------

    /// Returns a non-owning pointer to the engine's event bus. The bus lives
    /// for the engine's lifetime and is closed on shutdown.
    [[nodiscard]] EventBus* events() noexcept { return &events_; }

    /// Convenience for short-lived synchronous consumers (tests, REPL).
    /// Drains all currently pending events into the output vector and
    /// returns the number drained.
    std::size_t drain_events(std::vector<EngineEvent>& out);

    // ----- Introspection (rare; mostly for tests) ----------------------

    [[nodiscard]] const EngineConfig& config() const noexcept { return cfg_; }

private:
    // Worker thread entry point.
    void worker_main();

    // Worker-side helpers (each runs on the worker thread).
    void worker_configure();
    void worker_handle_command(EngineCommand cmd);
    void worker_handle_prompt(const EngineCommandPrompt& cmd);
    void worker_handle_answer(const EngineCommandAnswerConfirmation& cmd);
    void worker_reset_session();

    // Reads an API key from cfg_.secret_id via cfg_.secret_store, returns
    // empty optional if the id is empty or the backend returned NotFound/
    // Unsupported. Returns the key as an owned std::string.
    std::optional<std::string> fetch_api_key() const;

    // Thread-safe cancel path. Reads the current AgentSession pointer via
    // an atomic and calls cancel_active_request() if non-null.
    void cross_thread_cancel_session();

    // Thread-safe answer path. The worker thread is normally blocked inside
    // ConfirmationGate::wait() and cannot drain its own command queue until
    // the gate unblocks. Therefore submit_answer_confirmation forwards the
    // answer directly to the gate via this method, then also enqueues a
    // matching command so the worker can emit any error events (e.g. stale
    // token) on the bus after the turn completes.
    void cross_thread_answer(std::string token, bool approved);

    // Event-bus push helper. Worker thread only.
    // Note: not named `emit` because Qt's qobjectdefs.h defines `emit` as a
    // preprocessor macro in some Qt builds, which would break compilation
    // when this header is included in a Qt translation unit.
    void publish_event(EngineEvent ev);

    EngineConfig cfg_;

    // Worker thread + lifecycle. running_ is the public flag.
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> shutdown_requested_{false};

    // Pending commands. Mutex/condvar guarded.
    std::mutex cmd_mtx_;
    std::condition_variable cmd_cv_;
    std::vector<EngineCommand> cmd_queue_;

    // The live AgentSession, owned exclusively by the worker thread.
    // session_view_ is the atomic raw pointer used by cross-thread cancel
    // (see docs in this header). The worker sets session_view_ after
    // construction and clears it before destruction.
    std::unique_ptr<arn::core::AgentSession> session_;
    std::atomic<arn::core::AgentSession*> session_view_{nullptr};

    // Tool registry captured by AgentSession::set_tools. The session keeps
    // a shared_ptr const; we hold the only mutable shared_ptr here.
    std::shared_ptr<arn::core::ToolRegistry> tools_;

    // Demonstration note scratchpad owned by the engine (NOT long-term
    // memory). MemoryNoteTool writes into this buffer so the confirmation
    // flow has observable side-effects for tests.
    std::vector<std::string> scratchpad_;

    // Confirmation gate. The worker publishes ConfirmationRequested from
    // inside the gate.wait() lambda and blocks; the UI later calls
    // gate.answer() through submit_answer_confirmation().
    std::unique_ptr<class ApprovalBridge> approval_; // defined in .cpp

    // Events emitted to the consumer thread.
    EventBus events_;

    // For tests/REPL: deterministic fake key used when cfg_.provider_override is set.
    // Never logged. Never propagated into EngineEvent.
    static constexpr const char* kMockKey = "mock-key-not-a-real-credential";
};

// ApprovalBridge is declared in the .cpp file. The engine holds a unique
// pointer to it. We declare an out-of-line method that the engine calls to
// submit an answer to a pending confirmation request.
class ApprovalBridge;

} // namespace arnday
