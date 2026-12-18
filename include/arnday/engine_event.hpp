// SPDX-License-Identifier: MIT
//
// engine_event.hpp — typed event model emitted by AssistantEngine.
//
// Design rules:
//   * Every payload field is OWNED (std::string, std::vector). No std::string_view
//     or borrowed references. Workers may push while the UI thread consumes.
//   * One event type, multiple kinds. We don't model this as std::variant
//     because the consumer side is a typical switch-on-kind, and a flat
//     struct with always-present fields is easier to reason about and to
//     serialize for future Qt signals.
//   * No event carries an API key, a Settings object, or any ARN Core
//     internals (no IModelProvider*, no AgentSession*). The engine is the
//     boundary; Qt must not have to learn arn::core to consume these.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace arnday {

enum class EngineEventKind : std::uint8_t {
    /// Provider successfully configured; carries available_models + active_model.
    Ready,
    /// Incremental streaming token from the model. The text is a copy.
    Token,
    /// Non-token status / progress message (e.g. retry, tool started).
    Progress,
    /// A tool invocation has started executing. Carries tool_name + call_id.
    ToolStarted,
    /// A tool invocation has finished. Carries ok + optional error_message.
    ToolFinished,
    /// A confirmation has been requested. Carries token + tool_name + summary +
    /// changes_state + preview_json (owned std::string containing serialized JSON
    /// or empty). The engine will block the worker until EngineCommand::Approve
    /// or EngineCommand::Deny is received with the matching token (or it
    /// times out / the engine shuts down).
    ConfirmationRequested,
    /// The active turn was cancelled (by out-of-band cancel or by the user).
    Cancelled,
    /// An unrecoverable error happened at the given stage.
    Error,
    /// A turn finished (applies to the most recent prompt()). Carries final_message
    /// and ok flag. cancelled flag mirrors ApiResult::cancelled.
    /// Every accepted prompt ends with exactly one Done (same turn_id).
    Done,
    /// A ConfirmationRequested is over. Carries confirmation_token and
    /// confirmation_outcome: "approved" | "rejected" | "timeout" | "canceled".
    /// Emitted exactly once per ConfirmationRequested, always before the
    /// turn's Done, so the UI can retire the confirmation card (M1/B3).
    ConfirmationResolved,
};

/// Where in the engine pipeline an Error event originated. Used to make
/// diagnostic messages actionable without leaking secrets.
enum class EngineErrorStage : std::uint8_t {
    Startup,
    ProviderConfiguration,
    Prompt,
    Tool,
    Confirmation,
    Shutdown,
    Other,
    /// Restoring a carried-over conversation into a new session failed (M1/B1, B5).
    Conversation,
};

const char* to_string(EngineEventKind k) noexcept;
const char* to_string(EngineErrorStage s) noexcept;

struct EngineEvent {
    EngineEventKind kind{EngineEventKind::Progress};

    /// The prompt this event belongs to (the id returned by
    /// AssistantEngine::submit_prompt). 0 for events outside any turn
    /// (Ready, startup/configuration errors, reset progress).
    std::uint64_t turn_id{0};

    // Generic owned-string field used by several kinds:
    //   Token.delta, Progress.message, Error.message, Done.final_message,
    //   ConfirmationRequested.summary
    std::string text;

    // ToolStarted/ToolFinished payload. tool_call_id is the model's call id
    // (never a progress text). ToolFinished.tool_status is "completed",
    // "failed" or "canceled"; every ToolStarted has exactly one ToolFinished.
    std::string tool_name;
    std::string tool_call_id;
    std::string tool_status;

    // ConfirmationRequested / ConfirmationResolved payload
    std::string confirmation_token;
    bool changes_state{false};
    std::string preview_json; // owned; serialised JSON or empty
    std::string confirmation_outcome; // ConfirmationResolved only

    // Ready payload
    std::string provider_name;
    std::string active_model;
    std::vector<std::string> available_models;
    /// Number of conversation messages restored into the new session
    /// (EngineConfig::initial_conversation). 0 when nothing was carried over.
    std::size_t restored_messages{0};

    /// Ready / Done: how many user turns the session history holds right now
    /// (ARN Core rolls cancelled/failed turns back and trims whole oldest
    /// turns beyond max_history_entries at the START of each request, so the
    /// next request may drop one more). Lets a UI mark which displayed turns
    /// are still held as the model's context (M3). -1 = unknown.
    std::int64_t context_turns{-1};

    // Error payload. error_code is ARN Core's stable ErrorCode name
    // ("authentication", "network", "rate_limited", ...) or empty for
    // ARNday-local failures. Decide on the code, never on `text` (M1/B7).
    EngineErrorStage error_stage{EngineErrorStage::Other};
    std::string error_code;
    bool retryable{false};
    int http_status{0};          // 0 = no HTTP response involved
    std::string error_provider;  // provider name when the error came from one

    // Done payload
    bool ok{true};
    bool was_cancelled{false};

    // -------------------------------------------------------------------
    // Convenience factory helpers (all return by value, all own their data).
    // -------------------------------------------------------------------
    [[nodiscard]] static EngineEvent ready(std::string provider_name_,
                                          std::string active_model_,
                                          std::vector<std::string> available_models_);

    [[nodiscard]] static EngineEvent token(std::string delta);
    [[nodiscard]] static EngineEvent progress(std::string message);
    [[nodiscard]] static EngineEvent tool_started(std::string call_id,
                                                  std::string name);
    [[nodiscard]] static EngineEvent tool_finished(std::string call_id,
                                                   std::string name,
                                                   bool ok,
                                                   std::string error = {},
                                                   std::string status = {});
    [[nodiscard]] static EngineEvent confirmation_resolved(std::string confirmation_token_,
                                                          std::string tool_name_,
                                                          std::string outcome);
    [[nodiscard]] static EngineEvent confirmation_requested(std::string confirmation_token_,
                                                           std::string tool_name_,
                                                           std::string summary,
                                                           bool changes_state_,
                                                           std::string preview_json_);
    [[nodiscard]] static EngineEvent cancelled();
    [[nodiscard]] static EngineEvent error(EngineErrorStage stage, std::string message);
    [[nodiscard]] static EngineEvent done(std::string final_message, bool ok, bool was_cancelled_);
};

} // namespace arnday
