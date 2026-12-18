// SPDX-License-Identifier: MIT
//
// shell_bridge.cpp — see shell_bridge.hpp for the contract.
//
// Command -> result contract: every accepted-for-parsing command receives
// exactly one "command.result" (in_reply_to = its message_id) with
//   {"ok": true,  ...result}                       or
//   {"ok": false, "error": {"code", "message"}}.
// Events that a command causes follow separately (assistant.started,
// settings.updated, conversation.updated, ...). Messages from a foreign
// origin are dropped without any reply.
//
// Command rejection codes (in addition to protocol.cpp's validation codes):
//   duplicate_message, engine_not_ready, busy, unknown_turn, not_pending,
//   turn_mismatch, unknown_provider, settings_save_failed,
//   key_not_required, secret_store_unsupported, secret_store_failed (M3)

#include "arnday/shell/shell_bridge.hpp"

#include "arnday/provider_kind.hpp"
#include "arnday/version.hpp"

#include <arn/core/version.hpp>

#include <utility>
#include <vector>

namespace arnday::shell {

namespace {

using json = nlohmann::json;

constexpr std::size_t kRecentIdLimit = 1024;

json error_object(std::string_view code, std::string_view message) {
    return json{{"code", std::string(code)}, {"message", std::string(message)}};
}

/// preview_json is serialized JSON produced by ARN Core; pass it on as a JSON
/// value (or as a string if it is somehow not valid JSON).
json preview_value(const std::string& preview_json) {
    if (preview_json.empty()) return nullptr;
    json v = json::parse(preview_json, nullptr, false);
    return v.is_discarded() ? json(preview_json) : v;
}

} // namespace

ShellBridge::ShellBridge(ShellBridgeOptions options, SendFn send, WakeFn wake)
    : opt_(std::move(options)), send_(std::move(send)), wake_(std::move(wake)),
      transcript_(opt_.transcript_limits) {}

ShellBridge::~ShellBridge() {
    shutdown();
}

// ---------------------------------------------------------------- lifecycle
void ShellBridge::start() {
    std::string err;
    settings_ = Settings::load(opt_.settings_file, &err);
    // Same normalisation as the Qt bridge: unknown provider names fall back to mock.
    settings_.selected_provider = std::string(provider_id_to_string(
        provider_id_from_string(settings_.selected_provider)));
    if (!opt_.secret_store) opt_.secret_store = make_platform_secret_store();
    rebuild_engine();
}

void ShellBridge::shutdown() {
    if (shut_down_) return;
    shut_down_ = true;          // from now on nothing is sent and nothing accepted
    deactivate_engine();
}

void ShellBridge::frontend_detached() {
    if (frontend_ready_) ++detached_;
    frontend_ready_ = false;    // the old document is going away; wait for the new app.ready
}

// ---------------------------------------------------------------- inbound
bool ShellBridge::origin_allowed(std::string_view source_uri) const {
    // Exact scheme+host, followed by '/' or end: "https://shell.arnday.example.evil.com"
    // and "https://shell.arnday.example@evil" must not pass.
    const std::string& o = opt_.allowed_origin;
    if (o.empty() || source_uri.size() < o.size()) return false;
    if (source_uri.substr(0, o.size()) != o) return false;
    return source_uri.size() == o.size() || source_uri[o.size()] == '/';
}

bool ShellBridge::remember_message_id(const std::string& id) {
    if (recent_id_set_.contains(id)) return false;
    recent_ids_.push_back(id);
    recent_id_set_.insert(id);
    if (recent_ids_.size() > kRecentIdLimit) {
        recent_id_set_.erase(recent_ids_.front());
        recent_ids_.pop_front();
    }
    return true;
}

void ShellBridge::handle_message(std::string_view json_utf8, std::string_view source_uri) {
    if (shut_down_) return;                 // window closing: ignore everything
    if (!origin_allowed(source_uri)) {      // foreign frame / navigation: no reply at all
        ++forbidden_origin_;
        return;
    }
    ParseOptions po;
    po.allow_test_messages = opt_.allow_test_messages;
    auto parsed = parse_command(json_utf8, po);
    if (!parsed) {
        ++rejected_;
        reject_unparsed(parsed.error());
        return;
    }
    Command& c = *parsed;
    if (!remember_message_id(c.message_id)) {
        ++rejected_;
        // Never execute a command twice (retransmission, replay). The duplicate
        // changes nothing; it is only answered (if the frontend is listening).
        fail(c, "duplicate_message", "this message_id was already processed");
        return;
    }
    std::visit([&](auto& p) {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, AppReady>) on_app_ready(c);
        else if constexpr (std::is_same_v<T, AssistantSubmit>) on_submit(c, p);
        else if constexpr (std::is_same_v<T, AssistantCancel>) on_cancel(c, p);
        else if constexpr (std::is_same_v<T, ConfirmationRespond>) on_confirmation(c, p);
        else if constexpr (std::is_same_v<T, ConversationNew>) on_conversation_new(c);
        else if constexpr (std::is_same_v<T, SettingsGet>) on_settings_get(c);
        else if constexpr (std::is_same_v<T, SettingsUpdate>) on_settings_update(c, p);
        else if constexpr (std::is_same_v<T, ConversationSync>) on_conversation_sync(c);
        else if constexpr (std::is_same_v<T, SecretsSetApiKey>) on_set_api_key(c, p);
        else if constexpr (std::is_same_v<T, SecretsClearApiKey>) on_clear_api_key(c, p);
        else if constexpr (std::is_same_v<T, SelftestReport>) {
            selftest_ = p;
            ok(c);
        }
    }, c.payload);
}

// ---------------------------------------------------------------- commands
void ShellBridge::on_app_ready(const Command& c) {
    // A (new) page is listening. M3: a running turn is NOT cancelled on a
    // reload any more; the snapshot below gives the new page the conversation
    // and the turn in progress (pending confirmation included).
    frontend_ready_ = true;
    send("app.initialized", json{
        {"protocol_version", kProtocolVersion},
        {"app", {{"name", "ARNday"}, {"version", std::string(arnday::version())}}},
        {"core_version", std::string(arn::core::version())},
        {"engine", engine_status_payload()},
        {"settings", settings_payload()},
        {"limits", {{"max_message_bytes", kMaxInboundBytes}, {"max_prompt_bytes", kMaxPromptBytes}}},
        {"active_turn_id", active_turn_ ? json(active_turn_) : json(nullptr)},
        {"conversation_id", transcript_.conversation_id()},
    }, c.message_id);
    send_snapshot("ready", c.message_id);
    ok(c);
}

void ShellBridge::on_conversation_sync(const Command& c) {
    send_snapshot("sync", c.message_id);
    ok(c, {{"revision", transcript_.revision()}});
}

void ShellBridge::on_submit(const Command& c, const AssistantSubmit& s) {
    if (!engine_ || !engine_ready_) return fail(c, "engine_not_ready", "the assistant is not ready");
    if (active_turn_ != 0) return fail(c, "busy", "a response is already in progress");
    const std::uint64_t turn = engine_->submit_prompt(s.text);
    if (turn == 0) return fail(c, "engine_not_ready", "the assistant is not accepting prompts");
    active_turn_ = turn;
    transcript_.begin_turn(turn, s.text);
    ok(c, {{"turn_id", turn}});
    send("assistant.started", {{"turn_id", turn}, {"request_id", c.message_id}}, c.message_id);
}

void ShellBridge::on_cancel(const Command& c, const AssistantCancel& a) {
    if (active_turn_ == 0) return ok(c, {{"cancelled", false}}); // idempotent
    if (a.turn_id && *a.turn_id != active_turn_) return fail(c, "unknown_turn", "that turn is not active");
    if (engine_) engine_->request_cancel();
    transcript_.cancel_requested(active_turn_);
    ok(c, {{"cancelled", true}, {"turn_id", active_turn_}});
}

void ShellBridge::on_confirmation(const Command& c, const ConfirmationRespond& r) {
    if (pending_confirmation_.empty() || r.confirmation_id != pending_confirmation_) {
        return fail(c, "not_pending", "this confirmation is not pending");
    }
    if (r.turn_id != pending_confirmation_turn_ || r.turn_id != active_turn_) {
        return fail(c, "turn_mismatch", "the confirmation belongs to another turn");
    }
    const bool accepted = engine_ && engine_->submit_answer_confirmation(r.confirmation_id, r.approved);
    // Answered or not, the frontend's card for it is finished.
    pending_confirmation_.clear();
    pending_confirmation_turn_ = 0;
    if (!accepted) return fail(c, "not_pending", "the confirmation already ended (timeout or cancel)");
    ok(c, {{"turn_id", r.turn_id}, {"approved", r.approved}});
}

void ShellBridge::on_conversation_new(const Command& c) {
    if (active_turn_ != 0) return fail(c, "busy", "stop the current response first");
    if (engine_) engine_->submit_reset();   // FIFO: applied before any later prompt
    carried_.reset();                       // never resurrect the old conversation
    transcript_.reset();
    ok(c, {{"conversation_id", transcript_.conversation_id()}});
    send("conversation.updated", {{"reason", "reset"}, {"conversation_id", transcript_.conversation_id()},
                                  {"context_turn_ids", json::array()}}, c.message_id);
    send_snapshot("reset", c.message_id);
}

void ShellBridge::on_settings_get(const Command& c) {
    send("settings.updated", settings_payload(), c.message_id);
    ok(c);
}

void ShellBridge::on_settings_update(const Command& c, const SettingsUpdate& u) {
    if (active_turn_ != 0) return fail(c, "busy", "stop the current response first");
    Settings next = settings_;
    if (u.selected_provider) {
        bool known = false;
        for (ProviderId p : selectable_providers()) known = known || provider_id_to_string(p) == *u.selected_provider;
        if (!known) return fail(c, "unknown_provider", "unknown provider id");
        if (*u.selected_provider != next.selected_provider) {
            next.selected_provider = *u.selected_provider;
            next.selected_model.clear();    // a model id belongs to its provider
        }
    }
    if (u.selected_model) next.selected_model = *u.selected_model;

    std::string err;
    if (!opt_.settings_file.empty() && !save(next, opt_.settings_file, &err)) {
        return fail(c, "settings_save_failed", err);   // nothing applied
    }
    settings_ = std::move(next);
    announce_engine_ = true;
    rebuild_engine();   // carries the conversation over
    send("settings.updated", settings_payload(), c.message_id);
    ok(c);
}

namespace {
/// A selectable provider id, or nullopt.
std::optional<ProviderId> selectable(std::string_view id) {
    for (ProviderId p : selectable_providers()) {
        if (provider_id_to_string(p) == id) return p;
    }
    return std::nullopt;
}
} // namespace

void ShellBridge::on_set_api_key(const Command& c, SecretsSetApiKey& s) {
    // The key lives only in s.api_key (SecretText) and is wiped on every path.
    struct Wipe {
        SecretText& t;
        ~Wipe() { t.wipe(); }
    } wipe{s.api_key};
    const auto pid = selectable(s.provider);
    if (!pid) return fail(c, "unknown_provider", "unknown provider id");
    if (!provider_requires_api_key(*pid)) return fail(c, "key_not_required", "this provider does not use an API key");
    const bool affects_engine = settings_.selected_provider == s.provider;
    if (affects_engine && active_turn_ != 0) return fail(c, "busy", "stop the current response first");
    if (!opt_.secret_store) {
        return fail(c, "secret_store_unsupported", "no secure secret store is available; the key was not saved");
    }
    const std::string id = secret_id_for(*pid);
    const SecretStoreStatus st = opt_.secret_store->store_secret(id, s.api_key.view());
    s.api_key.wipe();
    if (st == SecretStoreStatus::Unsupported) {
        return fail(c, "secret_store_unsupported",
                    "this system has no secure secret store; the key was not saved");
    }
    // Never forward last_error() or anything else that could echo input.
    if (st != SecretStoreStatus::Ok || !opt_.secret_store->has_secret(id)) {
        return fail(c, "secret_store_failed", "the system secret store could not save the key");
    }
    // Same bookkeeping as the Qt bridge (an id, never the key).
    settings_.active_secret_id = id;
    std::string err;
    const bool saved = opt_.settings_file.empty() || save(settings_, opt_.settings_file, &err);
    ok(c, {{"provider", s.provider}, {"api_key_configured", true}, {"settings_saved", saved}});
    send("settings.updated", settings_payload(), c.message_id);
    if (affects_engine) {
        announce_engine_ = true;
        rebuild_engine();   // the selected provider can start now; the conversation is carried
    }
}

void ShellBridge::on_clear_api_key(const Command& c, const SecretsClearApiKey& s) {
    const auto pid = selectable(s.provider);
    if (!pid) return fail(c, "unknown_provider", "unknown provider id");
    if (!provider_requires_api_key(*pid)) return fail(c, "key_not_required", "this provider does not use an API key");
    const bool affects_engine = settings_.selected_provider == s.provider;
    if (affects_engine && active_turn_ != 0) return fail(c, "busy", "stop the current response first");
    if (!opt_.secret_store) {
        return fail(c, "secret_store_unsupported", "no secure secret store is available");
    }
    const std::string id = secret_id_for(*pid);
    const SecretStoreStatus st = opt_.secret_store->delete_secret(id);
    if (st == SecretStoreStatus::Unsupported) {
        return fail(c, "secret_store_unsupported", "this system has no secure secret store");
    }
    if ((st != SecretStoreStatus::Ok && st != SecretStoreStatus::NotFound) || opt_.secret_store->has_secret(id)) {
        return fail(c, "secret_store_failed", "the system secret store could not remove the key");
    }
    bool saved = true;
    if (settings_.active_secret_id == id) {
        settings_.active_secret_id.clear();
        std::string err;
        saved = opt_.settings_file.empty() || save(settings_, opt_.settings_file, &err);
    }
    ok(c, {{"provider", s.provider}, {"api_key_configured", false}, {"settings_saved", saved}});
    send("settings.updated", settings_payload(), c.message_id);
    if (affects_engine) rebuild_engine();   // now unavailable; the conversation is carried
}

// ---------------------------------------------------------------- engine
void ShellBridge::rebuild_engine() {
    deactivate_engine();
    if (shut_down_) return;

    const ProviderId pid = provider_id_from_string(settings_.selected_provider);
    EngineConfig cfg;
    cfg.provider_id = pid;
    cfg.core_provider_type = to_core_provider_type(pid);
    cfg.secret_id = secret_id_for(pid);
    cfg.model_id = settings_.selected_model;
    cfg.confirmation_timeout = opt_.confirmation_timeout;
    cfg.initial_conversation = carried_;   // copy; kept until restored

    engine_state_ = "starting";
    engine_error_ = nullptr;
    if (pid == ProviderId::mock) {
        cfg.provider_override = opt_.provider_factory ? opt_.provider_factory(pid) : produce_mock_provider();
    } else {
        if (!opt_.secret_store) {
            engine_state_ = "unavailable";
            engine_error_ = error_object("invalid_configuration",
                                         "No secure secret store is available on this platform.");
            send("engine.status", engine_status_payload());
            return;
        }
        if (!opt_.secret_store->has_secret(cfg.secret_id)) {
            engine_state_ = "unavailable";
            engine_error_ = error_object("authentication",
                "No API key is stored for provider '" + std::string(provider_id_to_string(pid))
                + "'. Add it in ARNday's settings.");
            send("engine.status", engine_status_payload());
            return;
        }
        cfg.secret_store = opt_.secret_store;
        if (opt_.provider_factory) cfg.provider_override = opt_.provider_factory(pid);
    }

    engine_ = std::make_unique<AssistantEngine>(std::move(cfg));
    if (wake_) engine_->events()->set_listener(wake_);
    if (!engine_->start()) {
        engine_.reset();
        engine_state_ = "error";
        engine_error_ = error_object("internal", "the assistant engine could not start");
    }
    send("engine.status", engine_status_payload());
}

void ShellBridge::deactivate_engine() {
    if (engine_) {
        engine_->shutdown();                  // cancels a running turn, joins the worker
        engine_->events()->set_listener({});  // the worker is gone: no more pushes
        std::vector<EngineEvent> tail;
        engine_->drain_events(tail);          // e.g. Cancelled/Done of the interrupted turn
        for (const auto& e : tail) handle_engine_event(e);
        if (auto conversation = engine_->take_conversation()) carried_ = std::move(conversation);
        engine_.reset();
    }
    if (active_turn_ != 0) finish_turn(active_turn_, "cancelled");
    engine_ready_ = false;
    pending_confirmation_.clear();
    pending_confirmation_turn_ = 0;
}

void ShellBridge::pump() {
    if (!engine_ || shut_down_) return;
    std::vector<EngineEvent> batch;
    engine_->drain_events(batch);
    for (const auto& e : batch) handle_engine_event(e);
}

void ShellBridge::finish_turn(std::uint64_t turn, const char* status, std::int64_t context_turns) {
    if (turn == active_turn_) active_turn_ = 0;
    if (turn == pending_confirmation_turn_) {
        pending_confirmation_.clear();
        pending_confirmation_turn_ = 0;
    }
    transcript_.finish_turn(turn, status);
    if (context_turns >= 0) transcript_.set_context_turns(context_turns);
    send("assistant.done", {{"turn_id", turn}, {"status", status}});
    send("conversation.updated", {{"reason", std::string_view(status) == "completed"
                                                  ? "turn_completed" : "turn_rolled_back"},
                                  {"turn_id", turn}, {"context_turn_ids", context_turn_ids()}});
}

void ShellBridge::handle_engine_event(const EngineEvent& e) {
    const std::uint64_t turn = e.turn_id;
    switch (e.kind) {
    case EngineEventKind::Ready: {
        engine_ready_ = true;
        engine_state_ = "ready";
        engine_error_ = nullptr;
        provider_name_ = e.provider_name;
        model_ = e.active_model;
        models_ = e.available_models;
        if (carried_ && (e.restored_messages > 0 || carried_->messages.empty())) carried_.reset();
        if (e.context_turns >= 0) transcript_.set_context_turns(e.context_turns);
        const std::string who = provider_name_ + (model_.empty() ? std::string() : " \xC2\xB7 " + model_);
        if (e.restored_messages > 0) {
            add_notice("restored", "Conversation continued with " + who + " ("
                               + std::to_string(e.restored_messages) + " messages kept in context).");
        } else if (announce_engine_) {
            add_notice("engine_changed", "Now answering: " + who + ".");
        }
        announce_engine_ = false;
        send("engine.status", engine_status_payload());
        if (e.restored_messages > 0) {
            send("conversation.updated", {{"reason", "restored"}, {"messages", e.restored_messages},
                                          {"context_turn_ids", context_turn_ids()}});
        }
        break;
    }
    case EngineEventKind::Token:
        transcript_.append_text(turn, e.text);
        send("assistant.message_delta", {{"turn_id", turn}, {"text", e.text}});
        break;
    case EngineEventKind::Progress:
        send("assistant.progress", {{"turn_id", turn ? json(turn) : json(nullptr)}, {"text", e.text}});
        break;
    case EngineEventKind::ToolStarted:
        transcript_.tool_started(turn, e.tool_call_id, e.tool_name);
        send("tool.started", {{"turn_id", turn}, {"call_id", e.tool_call_id}, {"name", e.tool_name}});
        break;
    case EngineEventKind::ToolFinished: {
        json p{{"turn_id", turn}, {"call_id", e.tool_call_id}, {"name", e.tool_name}, {"status", e.tool_status}};
        if (e.tool_status != "completed" && !e.text.empty()) p["error"] = e.text;
        transcript_.tool_finished(turn, e.tool_call_id, e.tool_name, e.tool_status,
                                  e.tool_status != "completed" ? std::string_view(e.text) : std::string_view{});
        send("tool.finished", std::move(p));
        break;
    }
    case EngineEventKind::ConfirmationRequested:
        pending_confirmation_ = e.confirmation_token;
        pending_confirmation_turn_ = turn;
        transcript_.confirmation_requested(turn, e.confirmation_token, e.tool_call_id, e.tool_name, e.text,
                                           e.changes_state, preview_value(e.preview_json));
        send("confirmation.requested", {
            {"turn_id", turn}, {"confirmation_id", e.confirmation_token}, {"call_id", e.tool_call_id},
            {"tool_name", e.tool_name}, {"summary", e.text}, {"changes_state", e.changes_state},
            {"preview", preview_value(e.preview_json)},
        });
        break;
    case EngineEventKind::ConfirmationResolved:
        if (e.confirmation_token == pending_confirmation_) {
            pending_confirmation_.clear();
            pending_confirmation_turn_ = 0;
        }
        transcript_.confirmation_resolved(turn, e.confirmation_token, e.confirmation_outcome);
        send("confirmation.resolved", {{"turn_id", turn}, {"confirmation_id", e.confirmation_token},
                                       {"tool_name", e.tool_name}, {"outcome", e.confirmation_outcome}});
        break;
    case EngineEventKind::Cancelled:
        break; // folded into assistant.done {status: "cancelled"}
    case EngineEventKind::Error: {
        json err{{"code", e.error_code.empty() ? "internal" : e.error_code}, {"message", e.text},
                 {"retryable", e.retryable}, {"stage", to_string(e.error_stage)}};
        if (e.http_status) err["http_status"] = e.http_status;
        if (!e.error_provider.empty()) err["provider"] = e.error_provider;
        if (turn != 0) {
            transcript_.turn_error(turn, err["code"].get<std::string>(), e.text, e.retryable);
            err["turn_id"] = turn;
            send("assistant.error", std::move(err));
        } else if (e.error_stage == EngineErrorStage::Conversation) {
            carried_.reset();
            transcript_.drop_context();
            add_notice("restore_failed", e.text);
            send("conversation.updated", {{"reason", "restore_failed"}, {"error", std::move(err)},
                                          {"context_turn_ids", json::array()}});
        } else {
            engine_state_ = "error";
            engine_error_ = error_object(err["code"].get<std::string>(), e.text);
            send("engine.status", engine_status_payload());
        }
        break;
    }
    case EngineEventKind::Done:
        if (turn == 0) break; // startup failure path, not a turn
        if (e.ok && !e.was_cancelled) {
            transcript_.complete_text(turn, e.text);
            send("assistant.message_completed", {{"turn_id", turn}, {"text", e.text}});
        }
        finish_turn(turn, e.ok && !e.was_cancelled ? "completed" : e.was_cancelled ? "cancelled" : "failed",
                    e.context_turns);
        break;
    }
}

// ---------------------------------------------------------------- output
void ShellBridge::send(std::string_view type, json payload, std::optional<std::string_view> in_reply_to) {
    if (!frontend_ready_ || shut_down_ || !send_) return;
    // seq == the numeric part of the message id: contiguous over what is posted.
    const std::uint64_t seq = next_out_id_++;
    send_(make_event(type, std::move(payload), "b-" + std::to_string(seq), in_reply_to, seq));
}

void ShellBridge::add_notice(std::string_view kind, std::string_view text) {
    transcript_.notice(kind, text);
    send("conversation.notice", {{"notice", std::string(kind)}, {"text", std::string(text)}});
}

void ShellBridge::send_snapshot(std::string_view reason, std::optional<std::string_view> in_reply_to) {
    if (!frontend_ready_ || shut_down_) return;   // never build it for nobody
    send("conversation.snapshot", snapshot_payload(reason), in_reply_to);
}

json ShellBridge::context_turn_ids() const {
    // The user items the transcript marks as in context (bounded by ARN Core's
    // max_history_entries, so this list stays short).
    return transcript_.in_context_turn_ids();
}

json ShellBridge::snapshot_payload(std::string_view reason) const {
    return {{"reason", std::string(reason)},
            {"conversation_id", transcript_.conversation_id()},
            {"revision", transcript_.revision()},
            {"items", transcript_.items_json()},
            {"truncated", transcript_.truncated()},
            {"active_turn", transcript_.active_turn_json()},
            {"context_turns", transcript_.context_turns() ? json(*transcript_.context_turns()) : json(nullptr)},
            {"engine", engine_status_payload()}};
}

void ShellBridge::ok(const Command& c, json result) {
    result["ok"] = true;
    send("command.result", std::move(result), c.message_id);
}

void ShellBridge::fail(const Command& c, std::string_view code, std::string_view message) {
    send("command.result", {{"ok", false}, {"error", error_object(code, message)}}, c.message_id);
}

void ShellBridge::reject_unparsed(const Rejection& r) {
    json payload{{"ok", false}, {"error", error_object(r.code, r.message)}};
    if (!r.type.empty()) payload["type"] = r.type;
    if (!r.message_id.empty()) send("command.result", std::move(payload), r.message_id);
    else send("command.result", std::move(payload));
}

json ShellBridge::settings_payload() const {
    json providers = json::array();
    for (ProviderId p : selectable_providers()) {
        const bool needs_key = provider_requires_api_key(p);
        bool configured = !needs_key;
        if (needs_key && opt_.secret_store) configured = opt_.secret_store->has_secret(secret_id_for(p));
        providers.push_back({{"id", std::string(provider_id_to_string(p))},
                             {"label", std::string(human_provider_name(p))},
                             {"requires_api_key", needs_key},
                             {"api_key_configured", configured}});   // a boolean, never the key
    }
    return {{"selected_provider", settings_.selected_provider},
            {"selected_model", settings_.selected_model},
            {"providers", std::move(providers)},
            {"theme", std::string(to_string(settings_.ui.theme))}};
}

json ShellBridge::engine_status_payload() const {
    json p{{"state", engine_state_}, {"ready", engine_ready_}};
    if (engine_ready_) {
        p["provider"] = provider_name_;
        p["model"] = model_;
        p["models"] = models_;
    }
    if (!engine_error_.is_null()) p["error"] = engine_error_;
    return p;
}

} // namespace arnday::shell
