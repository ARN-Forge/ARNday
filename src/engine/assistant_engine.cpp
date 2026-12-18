// SPDX-License-Identifier: MIT
//
// assistant_engine.cpp — see assistant_engine.hpp for the threading
// discipline, the confirmation / tool lifecycles and the security contract.
//
// File layout:
//   1. Error mapping   — arn::core::Error -> typed Error event (M1/B7).
//   2. ApprovalBridge  — ConfirmationGate wiring with a strict lifecycle (M1/B2, B3).
//   3. AssistantEngine — the engine itself.

#include "arnday/assistant_engine.hpp"
#include "arnday/arnday_tools.hpp"
#include "arnday/provider_kind.hpp"

#include <chrono>
#include <functional>
#include <type_traits>
#include <utility>

#include <arn/core/agent/agent_session.hpp>
#include <arn/core/confirmation/confirmation_gate.hpp>
#include <arn/core/error.hpp>
#include <arn/core/provider/model_provider.hpp>
#include <arn/core/tool/tool_permissions.hpp>

namespace arnday {

namespace {

/// Typed Error event from an ARN Core error (M1/B7). The message is ARN
/// Core's credential-free text; the code is the stable ErrorCode name.
EngineEvent typed_error(EngineErrorStage stage, const arn::core::Error& err) {
    EngineEvent e = EngineEvent::error(stage, err.message);
    e.error_code = std::string(arn::core::to_string(err.code));
    e.retryable = err.retryable;
    e.http_status = err.http_status.value_or(0);
    e.error_provider = err.provider;
    return e;
}

/// Typed Error event for failures detected by ARNday itself, classified with
/// ARN Core's vocabulary so the UI handles both the same way.
EngineEvent local_error(EngineErrorStage stage, arn::core::ErrorCode code, std::string message) {
    return typed_error(stage, arn::core::make_error(code, std::move(message)));
}

/// Remove an exact credential occurrence from a message (defence in depth).
void redact(std::string& text, const std::string& secret) {
    if (secret.empty()) return;
    std::size_t position = 0;
    while ((position = text.find(secret, position)) != std::string::npos) {
        text.replace(position, secret.size(), "[redacted]");
        position += sizeof("[redacted]") - 1;
    }
}

/// User turns currently held in the session history (M3, Ready/Done
/// context_turns). history() is ARN Core's thread-safe copy.
std::int64_t count_user_turns(const arn::core::AgentSession& session) {
    std::int64_t n = 0;
    for (const auto& m : session.history()) {
        if (m.role == arn::core::Role::user) ++n;
    }
    return n;
}

} // namespace

// ===========================================================================
// ApprovalBridge — wires ARN Core's synchronous ConfirmationFn to its
// ConfirmationGate and to the engine's events. wait_for_user() runs on the
// worker thread (inside execute_tool_call); answer() and cancel() may be
// called from any thread.
//
// Lifecycle of one confirmation (M1/B3):
//   ConfirmationRequested(token)  ->  exactly one ConfirmationResolved(token, outcome)
//   outcome: approved | rejected   (answer() accepted for this token)
//            canceled              (turn stop requested, or engine shutdown)
//            timeout               (nothing of the above before the timeout)
// The gate's tokens are unique per request (nonce + sequence), so an answer
// for an earlier confirmation can never approve a later one.
// ===========================================================================
class ApprovalBridge {
public:
    using Publish = std::function<void(EngineEvent)>;

    ApprovalBridge(Publish publish, std::chrono::milliseconds timeout)
        : publish_(std::move(publish)), timeout_(timeout) {}

    arn::core::ConfirmationFn make_callback() {
        return [this](const arn::core::ConfirmationRequest& req) -> bool {
            return wait_for_user(req);
        };
    }

    /// True only if `token` is the confirmation currently waiting and the gate
    /// accepted the answer. Never publishes anything.
    bool answer(const std::string& token, bool approved) {
        {
            std::lock_guard lock(mtx_);
            if (token.empty() || token != pending_ || answered_) return false;
            // Record the answer before the gate wakes the worker, so the
            // worker can tell "rejected" from "timeout" without a race.
            answered_ = true;
            answer_approved_ = approved;
        }
        if (gate_.answer(token, approved)) return true;
        std::lock_guard lock(mtx_);
        if (pending_ == token) answered_ = false; // gate refused (timed out / cancelled meanwhile)
        return false;
    }

    /// Engine shutdown: end any wait now and refuse further confirmations.
    void cancel() {
        shutting_down_.store(true);
        gate_.cancel();
    }

    /// Start of a turn: a previous turn's cancellation must not leak.
    void reset() {
        if (!shutting_down_.load()) gate_.reset();
    }

private:
    bool wait_for_user(const arn::core::ConfirmationRequest& req) {
        std::string token_seen;
        const bool approved = gate_.wait(
            [&](const std::string& token) {
                {
                    std::lock_guard lock(mtx_);
                    pending_ = token;
                    answered_ = false;
                    answer_approved_ = false;
                }
                token_seen = token;
                // Executor-side requests carry no preview: show the exact
                // arguments the approval will cover.
                std::string preview_json = !req.preview.is_null() ? req.preview.dump()
                                                                  : req.arguments.dump();
                EngineEvent ev = EngineEvent::confirmation_requested(
                    token, req.tool_name(), req.summary, req.changes_state, std::move(preview_json));
                ev.tool_call_id = req.call_id;
                publish_(std::move(ev));
            },
            timeout_, req.stop_token);

        std::string outcome;
        {
            std::lock_guard lock(mtx_);
            if (approved) {
                outcome = "approved";
            } else if (answered_ && !answer_approved_ && pending_ == token_seen) {
                outcome = "rejected";
            } else if (req.stop_token.stop_requested() || shutting_down_.load()) {
                outcome = "canceled";
            } else {
                outcome = "timeout";
            }
            pending_.clear();
            answered_ = false;
        }
        // The gate refuses immediately (no emit) when it was already
        // cancelled or stopped: then there is no card to resolve.
        if (!token_seen.empty()) {
            publish_(EngineEvent::confirmation_resolved(token_seen, req.tool_name(), outcome));
        }
        return approved;
    }

    Publish publish_;
    std::chrono::milliseconds timeout_;
    arn::core::ConfirmationGate gate_;
    std::atomic<bool> shutting_down_{false};

    std::mutex mtx_;
    std::string pending_;
    bool answered_{false};
    bool answer_approved_{false};
};

// ===========================================================================
// AssistantEngine
// ===========================================================================
AssistantEngine::AssistantEngine(EngineConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.secret_id.empty() && provider_requires_api_key(cfg_.provider_id)) {
        cfg_.secret_id = secret_id_for(cfg_.provider_id);
    }
    if (!cfg_.secret_store && provider_requires_api_key(cfg_.provider_id)) {
        cfg_.secret_store = make_platform_secret_store();
    }
    // Created here (not on the worker) and kept until destruction, so
    // submit_answer_confirmation() / shutdown() on other threads never race
    // with its creation or destruction.
    approval_ = std::make_unique<ApprovalBridge>(
        [this](EngineEvent ev) { publish_event(std::move(ev)); }, cfg_.confirmation_timeout);
    // Typed tool lifecycle (M1/B4): every tool is wrapped in an ObservedTool.
    tools_ = make_default_tool_registry(&scratchpad_, [this](const ToolEvent& te) {
        if (te.phase == ToolEvent::Phase::started) {
            publish_event(EngineEvent::tool_started(te.call_id, te.name));
        } else {
            publish_event(EngineEvent::tool_finished(te.call_id, te.name,
                                                     te.status == "completed", te.error, te.status));
        }
    });
}

AssistantEngine::~AssistantEngine() {
    shutdown();
}

// ---- Lifecycle ------------------------------------------------------------
bool AssistantEngine::start() {
    if (running_.exchange(true)) {
        return false; // already started
    }
    try {
        worker_ = std::thread([this]{ worker_main(); });
        return true;
    } catch (...) {
        running_ = false;
        return false;
    }
}

void AssistantEngine::shutdown() {
    if (shutdown_requested_.exchange(true)) return; // idempotent

    // 1. Stop the active turn (and queued ones) and end any confirmation wait.
    request_cancel();
    approval_->cancel();

    // 2. Tell the worker to exit (in case it was idle).
    {
        std::lock_guard lock(cmd_mtx_);
        cmd_queue_.push_back(EngineCommandShutdown{});
    }
    cmd_cv_.notify_all();

    // 3. Join, then close the bus: the worker's final events (Cancelled/Done of
    //    an interrupted turn) are still delivered to a consumer that drains.
    if (worker_.joinable()) {
        worker_.join();
    }
    joined_.store(true);
    events_.close();
    running_ = false;
}

std::optional<arn::core::Conversation> AssistantEngine::take_conversation() {
    if (!joined_.load()) return std::nullopt;
    std::optional<arn::core::Conversation> out = std::move(final_conversation_);
    final_conversation_.reset();
    return out;
}

// ---- Commands (UI thread) -------------------------------------------------
std::uint64_t AssistantEngine::submit_prompt(std::string text) {
    if (!running_.load() || shutdown_requested_.load()) return 0;
    std::uint64_t id = 0;
    {
        std::lock_guard lock(cmd_mtx_);
        id = last_turn_id_.fetch_add(1) + 1;
        cmd_queue_.push_back(EngineCommandPrompt{ id, std::move(text) });
    }
    cmd_cv_.notify_one();
    return id;
}

void AssistantEngine::request_cancel() {
    // Every turn submitted so far is cancelled, including queued ones.
    std::uint64_t through = 0;
    {
        std::lock_guard lock(cmd_mtx_);
        through = last_turn_id_.load();
    }
    std::uint64_t prev = cancel_through_.load();
    while (prev < through && !cancel_through_.compare_exchange_weak(prev, through)) {}
    std::lock_guard lock(stop_mtx_);
    if (active_stop_) active_stop_->request_stop();
}

bool AssistantEngine::submit_reset() {
    if (!running_.load() || shutdown_requested_.load()) return false;
    {
        std::lock_guard lock(cmd_mtx_);
        cmd_queue_.push_back(EngineCommandReset{});
    }
    cmd_cv_.notify_one();
    return true;
}

bool AssistantEngine::submit_answer_confirmation(std::string token, bool approved) {
    // The worker is blocked inside the gate: answer it directly (thread-safe).
    if (shutdown_requested_.load()) return false;
    return approval_->answer(token, approved);
}

std::size_t AssistantEngine::drain_events(std::vector<EngineEvent>& out) {
    std::size_t n = 0;
    while (auto e = events_.try_pop()) {
        out.push_back(std::move(*e));
        ++n;
    }
    return n;
}

// ---- Worker thread --------------------------------------------------------
void AssistantEngine::worker_main() {
    try {
        worker_configure();
    } catch (const std::exception& ex) {
        publish_event(local_error(EngineErrorStage::Startup, arn::core::ErrorCode::internal,
                                  std::string("worker_configure threw: ") + ex.what()));
        publish_event(EngineEvent::done({}, false, false));
        running_ = false;
        return;
    } catch (...) {
        publish_event(local_error(EngineErrorStage::Startup, arn::core::ErrorCode::internal,
                                  "worker_configure threw an unknown exception"));
        publish_event(EngineEvent::done({}, false, false));
        running_ = false;
        return;
    }

    for (;;) {
        EngineCommand cmd;
        {
            std::unique_lock lock(cmd_mtx_);
            cmd_cv_.wait(lock, [&]{
                return !cmd_queue_.empty() || shutdown_requested_.load();
            });
            if (cmd_queue_.empty()) break;              // shutdown, nothing left
            cmd = std::move(cmd_queue_.front());
            cmd_queue_.erase(cmd_queue_.begin());
        }
        if (std::holds_alternative<EngineCommandShutdown>(cmd)) break;
        try {
            worker_handle_command(std::move(cmd));
        } catch (const std::exception& ex) {
            publish_event(local_error(EngineErrorStage::Other, arn::core::ErrorCode::internal,
                                      std::string("command handler threw: ") + ex.what()));
        } catch (...) {
            publish_event(local_error(EngineErrorStage::Other, arn::core::ErrorCode::internal,
                                      "command handler threw an unknown exception"));
        }
    }

    // Prompts still queued at shutdown are answered, never silently dropped.
    std::vector<EngineCommand> rest;
    {
        std::lock_guard lock(cmd_mtx_);
        rest.swap(cmd_queue_);
    }
    for (auto& c : rest) {
        if (auto* p = std::get_if<EngineCommandPrompt>(&c)) {
            current_turn_.store(p->turn_id);
            publish_event(EngineEvent::cancelled());
            publish_event(EngineEvent::done({}, false, true));
        }
    }
    current_turn_.store(0);

    worker_export_conversation();
    session_.reset();
    running_ = false;
}

void AssistantEngine::worker_export_conversation() {
    if (!session_ || !provider_configured_) return;
    auto exported = session_->export_conversation(kConversationId);
    if (exported) {
        final_conversation_ = std::move(*exported);
    }
}

void AssistantEngine::worker_configure() {
    arn::core::AgentConfig ac;
    ac.system_instruction  = cfg_.system_instruction;
    ac.max_tool_rounds     = cfg_.max_tool_rounds;
    ac.max_history_entries = cfg_.max_history_entries;
    // ARN Core 2.0 (Stage 5): ARNday's tools declare their permissions, so the
    // conservative default policy applies — reads run, state changes ask the
    // user before the call starts, undeclared tools are refused.
    ac.tool_policy = arn::core::ToolPolicy{};

    auto session = std::make_unique<arn::core::AgentSession>(ac);
    if (tools_) session->set_tools(tools_);
    session->set_confirmation_handler(approval_->make_callback());
    session_ = std::move(session);

    auto provider = cfg_.provider_override;
    if (!provider) provider = produce_provider(cfg_.provider_id);
    if (!provider) {
        publish_event(local_error(EngineErrorStage::ProviderConfiguration,
            arn::core::ErrorCode::invalid_configuration,
            "Could not construct the selected provider."));
        return;
    }

    std::string key_to_use;
    if (provider_requires_api_key(cfg_.provider_id)) {
        auto key = fetch_api_key();
        if (!key.has_value()) {
            publish_event(local_error(EngineErrorStage::ProviderConfiguration,
                arn::core::ErrorCode::authentication,
                "Could not resolve an API key. The secret store is empty, unsupported, "
                "or the backend failed. Set the key once via Settings, or switch to the "
                "offline Mock provider."));
            return;
        }
        key_to_use = std::move(*key);
        clear_secret_value(*key);
    } else {
        key_to_use = kMockKey;
    }

    // AgentSession owns the credential copy required by subsequent prompts.
    arn::core::ApiResult cfg_result = session_->configure_provider(std::move(provider), key_to_use);
    redact(cfg_result.message, key_to_use);
    if (cfg_result.error) redact(cfg_result.error->message, key_to_use);
    clear_secret_value(key_to_use);

    if (!cfg_result.ok) {
        arn::core::Error err = cfg_result.error.value_or(
            arn::core::make_error(arn::core::ErrorCode::provider_error, cfg_result.message));
        err.message = "configure_provider failed: " + err.message;
        publish_event(typed_error(EngineErrorStage::ProviderConfiguration, err));
        return;
    }
    if (!cfg_.model_id.empty()) {
        session_->select_model(cfg_.model_id);
    }
    provider_configured_ = true;

    // Continue a carried-over conversation (M1/B1). All-or-nothing in ARN Core:
    // on failure the session is unchanged (empty) and the UI is told so.
    std::size_t restored = 0;
    if (cfg_.initial_conversation) {
        auto imported = session_->import_conversation(std::move(*cfg_.initial_conversation));
        cfg_.initial_conversation.reset();
        if (imported) {
            restored = session_->history().size();
        } else {
            arn::core::Error err = imported.error();
            err.message = "The previous conversation could not be restored: " + err.message;
            publish_event(typed_error(EngineErrorStage::Conversation, err));
        }
    }

    const std::string provider_name{human_provider_name(cfg_.provider_id)};
    EngineEvent ready = EngineEvent::ready(provider_name, session_->active_model(),
                                           session_->available_models());
    ready.restored_messages = restored;
    ready.context_turns = count_user_turns(*session_);
    publish_event(std::move(ready));
}

void AssistantEngine::worker_handle_command(EngineCommand cmd) {
    std::visit([this](auto&& c){
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, EngineCommandPrompt>) {
            worker_handle_prompt(c);
        } else if constexpr (std::is_same_v<T, EngineCommandReset>) {
            worker_reset_session();
        }
    }, cmd);
}

void AssistantEngine::worker_handle_prompt(const EngineCommandPrompt& cmd) {
    current_turn_.store(cmd.turn_id);
    struct TurnScope {
        std::atomic<std::uint64_t>& turn;
        ~TurnScope() { turn.store(0); }
    } scope{current_turn_};

    // Cancelled before it started (Stop pressed while queued).
    if (cmd.turn_id <= cancel_through_.load()) {
        publish_event(EngineEvent::cancelled());
        publish_event(EngineEvent::done({}, false, true));
        return;
    }
    if (!session_ || !provider_configured_) {
        publish_event(local_error(EngineErrorStage::Prompt, arn::core::ErrorCode::invalid_configuration,
                                  "No session available; the provider is not configured."));
        publish_event(EngineEvent::done({}, false, false));
        return;
    }
    approval_->reset();

    std::stop_source stop;
    {
        std::lock_guard lock(stop_mtx_);
        active_stop_ = &stop;
    }
    // A request_cancel() that raced with the check above.
    if (cmd.turn_id <= cancel_through_.load()) stop.request_stop();

    arn::core::StreamCallbacks cb{
        // COPY — the string_view lifetime ends when the callback returns.
        .on_text = [this](std::string_view delta) {
            publish_event(EngineEvent::token(std::string(delta)));
        },
        .on_progress = [this](std::string_view msg) {
            publish_event(EngineEvent::progress(std::string(msg)));
        },
    };

    arn::core::Result<std::string> result = session_->send(cmd.text, cb, stop.get_token());

    {
        std::lock_guard lock(stop_mtx_);
        active_stop_ = nullptr;
    }

    // M3: every post-send Done reports how many user turns the history holds
    // (after ARN Core's trimming / rollback), so a UI can mark old turns as
    // no longer in the model's context.
    const auto with_context = [this](EngineEvent ev) {
        ev.context_turns = count_user_turns(*session_);
        return ev;
    };
    if (result) {
        publish_event(with_context(EngineEvent::done(std::move(*result), /*ok=*/true, /*cancelled=*/false)));
        return;
    }
    const arn::core::Error& err = result.error();
    if (err.code == arn::core::ErrorCode::canceled) {
        publish_event(EngineEvent::cancelled());
        publish_event(with_context(EngineEvent::done({}, /*ok=*/false, /*cancelled=*/true)));
        return;
    }
    publish_event(typed_error(EngineErrorStage::Prompt, err));
    publish_event(with_context(EngineEvent::done(err.message, /*ok=*/false, /*cancelled=*/false)));
}

void AssistantEngine::worker_reset_session() {
    if (!session_) {
        publish_event(local_error(EngineErrorStage::Other, arn::core::ErrorCode::invalid_configuration,
                                  "reset_session: no active session."));
        return;
    }
    session_->reset_session();
    publish_event(EngineEvent::progress("Session reset."));
}

std::optional<std::string> AssistantEngine::fetch_api_key() const {
    if (!cfg_.secret_store) return std::nullopt;
    if (cfg_.secret_id.empty()) return std::nullopt;
    try {
        return cfg_.secret_store->load_secret(cfg_.secret_id);
    } catch (...) {
        return std::nullopt;
    }
}

void AssistantEngine::publish_event(EngineEvent ev) {
    if (ev.turn_id == 0) ev.turn_id = current_turn_.load();
    events_.push(std::move(ev));
}

} // namespace arnday
