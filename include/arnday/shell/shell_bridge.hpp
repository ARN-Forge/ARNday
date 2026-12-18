// SPDX-License-Identifier: MIT
//
// shell_bridge.hpp — ShellBridge v1: connects the TypeScript frontend to the
// existing ARNday backend (AssistantEngine). Platform-neutral: no WebView2,
// no Win32, no Qt — the native shell (IWebShell) only moves JSON strings.
//
// Threading: every public method is called on ONE thread (the shell's UI
// thread). The engine's worker thread never touches the bridge; it only
// pushes EngineEvents into the engine's EventBus, whose listener calls the
// `wake` callback (e.g. PostMessage) so the UI thread calls pump().
//
// Responsibilities:
//   * security: origin check on every inbound message, protocol validation
//     (protocol.hpp), duplicate message-id refusal, per-command state checks
//     (one turn at a time, confirmation must be the pending one of the active
//     turn, ...). The frontend never gets credentials, file paths or native
//     calls. API keys (M3) are WRITE-ONLY: secrets.set_api_key hands the key
//     straight to the OS secret store and the page only ever learns
//     api_key_configured: true/false;
//   * commands -> AssistantEngine (submit / cancel / confirmation / reset) and
//     settings (provider / model) with engine replacement that carries the
//     conversation over (same rules as the Qt EngineBridge after M1);
//   * EngineEvents -> protocol events, every turn-scoped one with its turn_id;
//   * the display transcript (M3, transcript.hpp) served as conversation.snapshot
//     after app.ready, conversation.new and on request (conversation.sync), so a
//     reloaded or crashed page gets the whole conversation and the running turn
//     back. Every posted message carries a contiguous `seq`.
//
// Page reloads (M3): the host calls frontend_detached() when the page starts
// navigating; nothing is posted until the new page's app.ready. A running turn
// is NOT cancelled any more (M2 did): the new page restores it from the snapshot.
//
// One engine per process. The Qt GUI is a separate process with its own
// engine; they share only settings.json (atomic writes) and the OS secret store.

#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

#include "arnday/assistant_engine.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/secret_store.hpp"
#include "arnday/settings.hpp"
#include "arnday/shell/protocol.hpp"
#include "arnday/shell/transcript.hpp"

namespace arnday::shell {

struct ShellBridgeOptions {
    /// settings.json shared with the Qt GUI.
    std::filesystem::path settings_file;
    /// OS secret store; nullptr -> make_platform_secret_store().
    std::shared_ptr<ISecretStore> secret_store;
    /// Optional provider override (tests / e2e). Default: Mock for "mock",
    /// ARN Core's built-in providers otherwise.
    std::function<std::shared_ptr<arn::core::IModelProvider>(ProviderId)> provider_factory;
    /// The only origin allowed to send commands, e.g. "https://shell.arnday.example".
    std::string allowed_origin;
    /// Accept "selftest.report" (the e2e test host only).
    bool allow_test_messages{false};
    std::chrono::milliseconds confirmation_timeout{std::chrono::seconds(60)};
    /// Bounds of the display transcript (M3).
    TranscriptLimits transcript_limits{};
};

class ShellBridge {
public:
    using SendFn = std::function<void(std::string json)>;
    using WakeFn = std::function<void()>;

    ShellBridge(ShellBridgeOptions options, SendFn send, WakeFn wake = {});
    ~ShellBridge();

    ShellBridge(const ShellBridge&) = delete;
    ShellBridge& operator=(const ShellBridge&) = delete;

    /// Load settings and start the engine for the configured provider.
    void start();

    /// One inbound message from the web view. `source_uri` is the URI of the
    /// document that sent it (WebView2: WebMessageReceivedEventArgs::Source).
    void handle_message(std::string_view json_utf8, std::string_view source_uri);

    /// Drain engine events and forward them to the frontend.
    void pump();

    /// Stop the engine (joins its worker) and refuse further messages. Idempotent.
    void shutdown();

    /// The page is navigating away (reload, renderer crash recovery): stop
    /// posting until the next app.ready. The backend state is kept.
    void frontend_detached();

    // ---- state / diagnostics (tests, e2e host) ----------------------------
    [[nodiscard]] std::uint64_t active_turn() const noexcept { return active_turn_; }
    [[nodiscard]] bool engine_ready() const noexcept { return engine_ready_; }
    [[nodiscard]] bool engine_exists() const noexcept { return engine_ != nullptr; }
    [[nodiscard]] bool is_shut_down() const noexcept { return shut_down_; }
    [[nodiscard]] std::size_t rejected_count() const noexcept { return rejected_; }
    [[nodiscard]] std::size_t forbidden_origin_count() const noexcept { return forbidden_origin_; }
    [[nodiscard]] const std::optional<SelftestReport>& selftest_report() const noexcept { return selftest_; }
    [[nodiscard]] std::size_t carried_messages() const noexcept {
        return carried_ ? carried_->messages.size() : 0;
    }
    [[nodiscard]] const Transcript& transcript() const noexcept { return transcript_; }
    [[nodiscard]] std::uint64_t last_seq() const noexcept { return next_out_id_ - 1; }
    [[nodiscard]] bool frontend_attached() const noexcept { return frontend_ready_; }
    [[nodiscard]] std::size_t detach_count() const noexcept { return detached_; }

private:
    // commands
    void on_app_ready(const Command& c);
    void on_submit(const Command& c, const AssistantSubmit& s);
    void on_cancel(const Command& c, const AssistantCancel& a);
    void on_confirmation(const Command& c, const ConfirmationRespond& r);
    void on_conversation_new(const Command& c);
    void on_settings_get(const Command& c);
    void on_settings_update(const Command& c, const SettingsUpdate& u);
    void on_conversation_sync(const Command& c);
    void on_set_api_key(const Command& c, SecretsSetApiKey& s);
    void on_clear_api_key(const Command& c, const SecretsClearApiKey& s);

    // engine
    void rebuild_engine();
    void deactivate_engine();
    void handle_engine_event(const EngineEvent& e);
    void finish_turn(std::uint64_t turn, const char* status, std::int64_t context_turns = -1);

    // output
    void send(std::string_view type, nlohmann::json payload,
              std::optional<std::string_view> in_reply_to = std::nullopt);
    void ok(const Command& c, nlohmann::json result = nlohmann::json::object());
    void fail(const Command& c, std::string_view code, std::string_view message);
    void reject_unparsed(const Rejection& r);
    [[nodiscard]] nlohmann::json settings_payload() const;
    [[nodiscard]] nlohmann::json engine_status_payload() const;
    [[nodiscard]] nlohmann::json snapshot_payload(std::string_view reason) const;
    [[nodiscard]] nlohmann::json context_turn_ids() const;
    void send_snapshot(std::string_view reason, std::optional<std::string_view> in_reply_to);
    /// Transcript notice + the live conversation.notice event (same content).
    void add_notice(std::string_view kind, std::string_view text);
    [[nodiscard]] bool origin_allowed(std::string_view source_uri) const;
    [[nodiscard]] bool remember_message_id(const std::string& id);

    ShellBridgeOptions opt_;
    SendFn send_;
    WakeFn wake_;

    Settings settings_;
    std::unique_ptr<AssistantEngine> engine_;
    bool engine_ready_{false};
    std::string engine_state_{"starting"};   // starting | ready | unavailable | error
    nlohmann::json engine_error_;            // {code, message} when not ready
    std::string provider_name_;
    std::string model_;
    std::vector<std::string> models_;
    std::optional<arn::core::Conversation> carried_;

    std::uint64_t active_turn_{0};
    std::string pending_confirmation_;       // token of the card the frontend shows
    std::uint64_t pending_confirmation_turn_{0};

    std::deque<std::string> recent_ids_;
    std::unordered_set<std::string> recent_id_set_;
    std::uint64_t next_out_id_{1};
    std::size_t rejected_{0};
    std::size_t forbidden_origin_{0};
    bool frontend_ready_{false};             // app.ready received: events may be sent
    bool shut_down_{false};
    std::optional<SelftestReport> selftest_;

    Transcript transcript_;
    bool announce_engine_{false};            // settings/key change: say which model answers now
    std::size_t detached_{0};
};

} // namespace arnday::shell
