// SPDX-License-Identifier: MIT
//
// transcript.hpp — the conversation as the user SEES it (M3).
//
// ARN Core's history is the model's *context*: it has no timestamps, rolls
// cancelled/failed turns back and trims the oldest turns. The UI must show
// more than that (a stopped answer, a failed turn, tool runs, how each
// confirmation ended) and must get it all back after a page reload. Every
// event the frontend sees passes through ShellBridge, so the bridge keeps
// this display transcript and serves it as `conversation.snapshot`.
//
// What is real here and what is not:
//   * every item comes from an engine event or an accepted command;
//   * timestamps are the moments the BACKEND observed those events (Unix ms);
//   * `in_context` on a user item says whether ARN Core still holds that turn
//     (derived from EngineEvent::context_turns of Ready/Done); a cancelled or
//     failed turn is never in context;
//   * nothing is persisted: the transcript lives as long as the process (no
//     new history persistence in M3).
//
// Items (JSON objects, field "kind"):
//   user          {id, kind, turn_id, text, status, in_context, created_at}
//   assistant     {id, kind, turn_id, text, status, created_at, finished_at?}
//                 status: streaming | completed | cancelled | failed
//   tool          {id, kind, turn_id, call_id, name, status, error?, created_at}
//                 status: running | completed | failed | canceled
//   confirmation  {id, kind, turn_id, confirmation_id, call_id, tool_name, summary,
//                  changes_state, preview, status, created_at, resolved_at?}
//                 status: pending | approved | rejected | timeout | canceled
//   error         {id, kind, turn_id, code, message, retryable, created_at}
//   notice        {id, kind, notice, text, created_at}
//                 notice: restored | restore_failed | engine_changed
//
// Bounded: at most `max_items` items and about `max_text_bytes` of text;
// the oldest whole turns are dropped first (never the active turn) and
// `truncated` becomes true.
//
// Not thread-safe: owned and used by ShellBridge on its single (UI) thread.

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace arnday::shell {

struct TranscriptLimits {
    std::size_t max_items{1000};
    std::size_t max_text_bytes{4 * 1024 * 1024};
};

class Transcript {
public:
    /// Wall clock in Unix milliseconds (injectable for tests).
    using Clock = std::function<std::int64_t()>;

    explicit Transcript(TranscriptLimits limits = {}, Clock clock = {});

    // ---- conversation ------------------------------------------------------
    /// Forget everything and start a new conversation (new conversation_id).
    void reset();
    [[nodiscard]] const std::string& conversation_id() const noexcept { return conversation_id_; }
    /// Grows with every change (items, statuses, streamed text, phase).
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    [[nodiscard]] bool truncated() const noexcept { return truncated_; }
    [[nodiscard]] std::size_t size() const noexcept { return items_.size(); }
    [[nodiscard]] std::size_t text_bytes() const noexcept { return text_bytes_; }

    // ---- turn lifecycle (all ignore events of a turn that is not active) ----
    void begin_turn(std::uint64_t turn, std::string_view user_text);
    void append_text(std::uint64_t turn, std::string_view delta);
    /// The final answer. Only used when nothing was streamed for the turn
    /// (non-streaming provider); otherwise the streamed text is the record.
    void complete_text(std::uint64_t turn, std::string_view text);
    void tool_started(std::uint64_t turn, std::string_view call_id, std::string_view name);
    void tool_finished(std::uint64_t turn, std::string_view call_id, std::string_view name,
                       std::string_view status, std::string_view error);
    void confirmation_requested(std::uint64_t turn, std::string_view confirmation_id,
                                std::string_view call_id, std::string_view tool_name,
                                std::string_view summary, bool changes_state, nlohmann::json preview);
    void confirmation_resolved(std::uint64_t turn, std::string_view confirmation_id, std::string_view outcome);
    void turn_error(std::uint64_t turn, std::string_view code, std::string_view message, bool retryable);
    void cancel_requested(std::uint64_t turn);
    /// status: completed | cancelled | failed. Ends the active turn.
    void finish_turn(std::uint64_t turn, std::string_view status);

    // ---- context / notices ---------------------------------------------------
    /// ARN Core reports `n` user turns in its history: the last n committed
    /// turns are in context, older committed ones were trimmed.
    void set_context_turns(std::int64_t n);
    /// The model's context was lost (restore failed): nothing shown is in it.
    void drop_context();
    void notice(std::string_view kind, std::string_view text);

    // ---- views ---------------------------------------------------------------
    [[nodiscard]] std::uint64_t active_turn() const noexcept { return active_ ? active_->turn_id : 0; }
    /// thinking | responding | running_tool | waiting_confirmation | cancelling ("" when idle)
    [[nodiscard]] std::string_view phase() const noexcept;
    [[nodiscard]] std::optional<std::int64_t> context_turns() const noexcept { return context_turns_; }
    [[nodiscard]] nlohmann::json items_json() const;
    /// turn_ids of the displayed completed turns that are still in context.
    [[nodiscard]] nlohmann::json in_context_turn_ids() const;
    /// {turn_id, phase, confirmation_id|null} or null when idle.
    [[nodiscard]] nlohmann::json active_turn_json() const;

private:
    struct Active {
        std::uint64_t turn_id{0};
        std::string phase;
        bool cancelling{false};
        bool streamed{false};
        bool segment_open{false};      // the last item is this turn's assistant text
        std::string pending_confirmation;
    };

    void add(nlohmann::json item);
    [[nodiscard]] bool is_active(std::uint64_t turn) const noexcept;
    void set_phase(std::string phase);
    void touch() noexcept { ++revision_; }
    void enforce_limits();
    void apply_context();
    [[nodiscard]] std::int64_t now() const;
    static std::size_t text_size(const nlohmann::json& item);

    TranscriptLimits limits_;
    Clock clock_;
    std::deque<nlohmann::json> items_;
    std::size_t text_bytes_{0};
    std::optional<Active> active_;
    std::vector<std::uint64_t> committed_;   // completed turns, oldest first
    std::optional<std::int64_t> context_turns_;
    std::string conversation_id_;
    std::string id_prefix_;
    std::uint64_t next_item_{1};
    std::uint64_t next_conversation_{1};
    std::uint64_t revision_{0};
    bool truncated_{false};
};

} // namespace arnday::shell
