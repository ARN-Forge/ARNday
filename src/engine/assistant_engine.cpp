// SPDX-License-Identifier: MIT
//
// assistant_engine.cpp вЂ” see assistant_engine.hpp for the full threading
// discipline and security contract. This file implements exactly what is
// promised in that header.
//
// File layout:
//   1. ApprovalBridge   вЂ” private helper, fully defined here.
//   2. AssistantEngine  вЂ” the engine itself.

#include "arnday/assistant_engine.hpp"
#include "arnday/arnday_tools.hpp"
#include "arnday/provider_kind.hpp"

#include <chrono>
#include <type_traits>
#include <utility>

#include <arn/core/agent/agent_session.hpp>
#include <arn/core/confirmation/confirmation_gate.hpp>
#include <arn/core/provider/model_provider.hpp>

namespace arnday {

// ===========================================================================
// ApprovalBridge вЂ” private helper that wires ARN Core's synchronous
// ConfirmationFn model to its ConfirmationGate and to AssistantEngine's
// EventBus. Only the AssistantEngine worker thread invokes this object.
// ===========================================================================
class ApprovalBridge {
public:
    ApprovalBridge(EventBus& bus, std::chrono::milliseconds timeout) noexcept
        : bus_(bus), timeout_(timeout) {}

    arn::core::ConfirmationFn make_callback() {
        return [this](const arn::core::ConfirmationRequest& req) -> bool {
            return wait_for_user(req);
        };
    }

    /// Submit an answer to the currently-pending confirmation. Returns true
    /// if the token matched the pending one and the gate accepted the
    /// answer. If a stale/wrong token arrives, an Error event is pushed to
    /// the bus so the consumer can see it without waiting for the worker
    /// (which is blocked in gate.wait()).
    bool answer(const std::string& token, bool approved) {
        std::string expected;
        {
            std::lock_guard lock(token_mtx_);
            expected = pending_token_;
        }
        if (expected.empty() || expected != token) {
            bus_.push(EngineEvent::error(
                EngineErrorStage::Confirmation,
                "answer was rejected: stale or mismatched token."));
            return false;
        }
        const bool ok = gate_.answer(token, approved);
        // Clear pending token so a second call cannot re-trigger the gate.
        {
            std::lock_guard lock(token_mtx_);
            pending_token_.clear();
        }
        return ok;
    }

    /// Cancel any in-flight confirmation.
    void cancel() {
        {
            std::lock_guard lock(token_mtx_);
            pending_token_.clear();
        }
        gate_.cancel();
    }

    /// Reset the gate's cancelled flag for the next request.
    void reset() { gate_.reset(); }

private:
    bool wait_for_user(const arn::core::ConfirmationRequest& req) {
        const bool approved = gate_.wait(
            [this, &req](const std::string& token) {
                {
                    std::lock_guard lock(token_mtx_);
                    pending_token_ = token;
                }
                std::string preview_json;
                if (!req.preview.is_null()) {
                    preview_json = req.preview.dump();
                }
                bus_.push(EngineEvent::confirmation_requested(
                    token,
                    req.tool_name(),
                    req.summary,
                    req.changes_state,
                    std::move(preview_json)));
            },
            timeout_);
        // After the gate unblocks, the pending token has either been
        // matched (cleared by answer()) or it never matched (timeout/cancel).
        {
            std::lock_guard lock(token_mtx_);
            pending_token_.clear();
        }
        return approved;
    }

    EventBus& bus_;
    std::chrono::milliseconds timeout_;
    arn::core::ConfirmationGate gate_;

    // The token of the currently-pending confirmation. Set inside
    // gate.wait()'s emit lambda, cleared by answer() or at the end of
    // wait_for_user(). Read by answer() to detect stale tokens.
    std::mutex token_mtx_;
    std::string pending_token_;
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
    tools_ = make_default_tool_registry(&scratchpad_);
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
    if (shutdown_requested_.exchange(true)) return;

    // 1. Cross-thread cancel so any blocked prompt returns.
    cross_thread_cancel_session();

    // 2. Cancel any in-flight confirmation; the worker will unblock with false.
    if (approval_) approval_->cancel();

    // 3. Tell the worker to exit (in case it was idle).
    {
        std::lock_guard lock(cmd_mtx_);
        cmd_queue_.push_back(EngineCommandShutdown{});
    }
    cmd_cv_.notify_all();

    // 4. Close the event bus so a consumer blocked on try_pop_for wakes up.
    events_.close();

    // 5. Join.
    if (worker_.joinable()) {
        worker_.join();
    }
    running_ = false;
}

// ---- Commands (UI thread) -------------------------------------------------
bool AssistantEngine::submit_prompt(std::string text) {
    if (!running_.load() || shutdown_requested_.load()) return false;
    {
        std::lock_guard lock(cmd_mtx_);
        cmd_queue_.push_back(EngineCommandPrompt{ std::move(text) });
    }
    cmd_cv_.notify_one();
    return true;
}

void AssistantEngine::request_cancel() {
    cross_thread_cancel_session();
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
    if (!running_.load() && !shutdown_requested_.load()) return false;
    // The worker thread is normally blocked inside ApprovalBridge::wait_for_user()
    // в†’ gate_.wait() and cannot drain its own command queue. Forward the
    // answer directly to the gate via cross_thread_answer(); also enqueue
    // a matching command so the worker can emit an Error event for stale
    // tokens once the turn returns.
    cross_thread_answer(token, approved);
    {
        std::lock_guard lock(cmd_mtx_);
        cmd_queue_.push_back(EngineCommandAnswerConfirmation{
            std::move(token), approved });
    }
    cmd_cv_.notify_one();
    return true;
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
        publish_event(EngineEvent::error(EngineErrorStage::Startup,
                                std::string("worker_configure threw: ") + ex.what()));
        publish_event(EngineEvent::done({}, false, false));
        running_ = false;
        events_.close();
        return;
    } catch (...) {
        publish_event(EngineEvent::error(EngineErrorStage::Startup,
                                "worker_configure threw unknown exception"));
        publish_event(EngineEvent::done({}, false, false));
        running_ = false;
        events_.close();
        return;
    }

    while (!shutdown_requested_.load()) {
        EngineCommand cmd;
        {
            std::unique_lock lock(cmd_mtx_);
            cmd_cv_.wait(lock, [&]{
                return !cmd_queue_.empty() || shutdown_requested_.load();
            });
            if (shutdown_requested_.load() && cmd_queue_.empty()) {
                break;
            }
            if (cmd_queue_.empty()) continue;
            cmd = std::move(cmd_queue_.front());
            cmd_queue_.erase(cmd_queue_.begin());
        }
        try {
            worker_handle_command(cmd);
        } catch (const std::exception& ex) {
            publish_event(EngineEvent::error(EngineErrorStage::Other,
                                    std::string("command handler threw: ") + ex.what()));
        } catch (...) {
            publish_event(EngineEvent::error(EngineErrorStage::Other,
                                    "command handler threw unknown exception"));
        }
    }

    // Tear down session on the worker (the only thread that uses it).
    if (session_) {
        session_view_.store(nullptr, std::memory_order_release);
        session_.reset();
        tools_.reset();
        approval_.reset();
    }

    running_ = false;
    events_.close();
}

void AssistantEngine::worker_configure() {
    arn::core::AgentConfig ac;
    ac.system_instruction    = cfg_.system_instruction;
    ac.max_tool_rounds       = cfg_.max_tool_rounds;
    ac.max_history_entries   = cfg_.max_history_entries;

    auto session = std::make_unique<arn::core::AgentSession>(ac);

    if (tools_) {
        session->set_tools(tools_);
    }

    auto approval = std::make_unique<ApprovalBridge>(events_, cfg_.confirmation_timeout);
    session->set_confirmation_handler(approval->make_callback());
    approval_ = std::move(approval);

    auto provider = cfg_.provider_override;
    if (!provider) {
        provider = produce_provider(cfg_.provider_id);
    }
    if (!provider) {
        publish_event(EngineEvent::error(EngineErrorStage::ProviderConfiguration,
            "Could not construct the selected provider."));
        session_ = std::move(session);
        session_view_.store(session_.get(), std::memory_order_release);
        return;
    }

    std::string key_to_use;
    if (provider_requires_api_key(cfg_.provider_id)) {
        auto key = fetch_api_key();
        if (!key.has_value()) {
            publish_event(EngineEvent::error(EngineErrorStage::ProviderConfiguration,
                "Could not resolve an API key. The secret store is empty, unsupported, "
                "or the backend failed. Set the key once via Settings, or switch to the "
                "offline Mock provider."));
            session_ = std::move(session);
            session_view_.store(session_.get(), std::memory_order_release);
            return;
        }
        key_to_use = std::move(*key);
        clear_secret_value(*key);
    } else {
        key_to_use = kMockKey;
    }

    // AgentSession owns the credential copy required by subsequent prompts.
    // This temporary can be scrubbed as soon as configure_provider returns.
    arn::core::ApiResult cfg_result =
        session->configure_provider(std::move(provider), key_to_use);
    // A provider should never echo credentials, but defensively remove an
    // exact credential occurrence before any provider error reaches the UI.
    if (!key_to_use.empty()) {
        std::size_t position = 0;
        while ((position = cfg_result.message.find(key_to_use, position))
               != std::string::npos) {
            cfg_result.message.replace(position, key_to_use.size(), "[redacted]");
            position += sizeof("[redacted]") - 1;
        }
    }
    clear_secret_value(key_to_use);

    if (!cfg_result.ok) {
        publish_event(EngineEvent::error(EngineErrorStage::ProviderConfiguration,
                                "configure_provider failed: " + cfg_result.message));
        session_ = std::move(session);
        session_view_.store(session_.get(), std::memory_order_release);
        return;
    }

    if (!cfg_.model_id.empty()) {
        session->select_model(cfg_.model_id);
    }

    session_ = std::move(session);
    session_view_.store(session_.get(), std::memory_order_release);

    const std::string provider_name{human_provider_name(cfg_.provider_id)};
    publish_event(EngineEvent::ready(
        provider_name,
        session_->active_model(),
        session_->available_models()));
}

void AssistantEngine::worker_handle_command(EngineCommand cmd) {
    std::visit([this](auto&& c){
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, EngineCommandPrompt>) {
            worker_handle_prompt(c);
        } else if constexpr (std::is_same_v<T, EngineCommandReset>) {
            worker_reset_session();
        } else if constexpr (std::is_same_v<T, EngineCommandShutdown>) {
            // No-op; the worker loop checks shutdown_requested_ and exits.
        } else if constexpr (std::is_same_v<T, EngineCommandAnswerConfirmation>) {
            worker_handle_answer(c);
        } else {
            // EngineCommandNoop or unknown: ignored.
        }
    }, cmd);
}

void AssistantEngine::worker_handle_prompt(const EngineCommandPrompt& cmd) {
    if (!session_) {
        publish_event(EngineEvent::error(EngineErrorStage::Prompt,
                                "No session available; engine not configured."));
        publish_event(EngineEvent::done({}, false, false));
        return;
    }
    if (approval_) approval_->reset();

    arn::core::StreamCallbacks cb{
        .on_text = [this](std::string_view delta) {
            // COPY вЂ” string_view lifetime ends when this lambda returns.
            publish_event(EngineEvent::token(std::string(delta)));
        },
        .on_progress = [this](std::string_view msg) {
            // String-view в†’ owned std::string, then derive ToolStarted
            // events from the human-readable "Running project tool: <name>"
            // progress line that the AgentSession emits.
            std::string owned(msg);
            publish_event(EngineEvent::progress(owned));
            constexpr std::string_view kPrefix = "Running project tool: ";
            if (owned.size() >= kPrefix.size()
                && owned.compare(0, kPrefix.size(), kPrefix) == 0) {
                std::string tool = owned.substr(kPrefix.size());
                while (!tool.empty()
                       && (tool.back() == ' ' || tool.back() == '\n' || tool.back() == '\r')) {
                    tool.pop_back();
                }
                publish_event(EngineEvent::tool_started(/*call_id=*/owned, std::move(tool)));
            }
        }
    };

    const arn::core::ApiResult r = session_->prompt(cmd.text, cb, /*cancel=*/nullptr);

    if (r.cancelled) {
        publish_event(EngineEvent::cancelled());
        publish_event(EngineEvent::done(r.message, /*ok=*/false, /*cancelled=*/true));
        return;
    }
    if (!r.ok) {
        publish_event(EngineEvent::error(EngineErrorStage::Prompt,
                                "prompt failed: " + r.message));
        publish_event(EngineEvent::done(r.message, /*ok=*/false, /*cancelled=*/false));
        return;
    }
    publish_event(EngineEvent::done(r.message, /*ok=*/true, /*cancelled=*/false));
}

void AssistantEngine::worker_handle_answer(const EngineCommandAnswerConfirmation& cmd) {
    // The actual gate.answer() call is performed out-of-band by
    // submit_answer_confirmation в†’ cross_thread_answer() вЂ” the worker is
    // normally blocked in gate.wait() and cannot process this command until
    // the turn completes. This handler therefore only exists to emit a
    // diagnostic Error event for stale tokens after the turn wraps up.
    //
    // To distinguish stale from in-time without re-calling gate.answer()
    // (which would be a no-op post-completion), we simply skip the
    // diagnostic when a confirmation is currently waiting. A more precise
    // check would track token state on the engine; for now the stale-token
    // behaviour is exercised through the gate itself returning false.
    (void)cmd;
}

void AssistantEngine::worker_reset_session() {
    if (!session_) {
        publish_event(EngineEvent::error(EngineErrorStage::Other, "reset_session: no active session."));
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

void AssistantEngine::cross_thread_cancel_session() {
    arn::core::AgentSession* s = session_view_.load(std::memory_order_acquire);
    if (s) s->cancel_active_request();
}

void AssistantEngine::cross_thread_answer(std::string token, bool approved) {
    // ApprovalBridge::answer() calls ConfirmationGate::answer() which is
    // thread-safe вЂ” see ARN Core docs/confirmations.md. The worker is
    // typically blocked in wait_for_user() в†’ gate_.wait(); the answer
    // arrives via this path and unblocks it.
    if (approval_) approval_->answer(token, approved);
}

void AssistantEngine::publish_event(EngineEvent ev) {
    events_.push(std::move(ev));
}

} // namespace arnday

