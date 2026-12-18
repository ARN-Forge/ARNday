// SPDX-License-Identifier: MIT
//
// transcript.cpp — see transcript.hpp.

#include "arnday/shell/transcript.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>

namespace arnday::shell {

namespace {

using json = nlohmann::json;

std::uint64_t turn_of(const json& item) {
    const auto it = item.find("turn_id");
    return it != item.end() && it->is_number_unsigned() ? it->get<std::uint64_t>() : 0;
}

} // namespace

Transcript::Transcript(TranscriptLimits limits, Clock clock)
    : limits_(limits), clock_(std::move(clock)) {
    // Conversation ids must not repeat across app runs (a page could compare them).
    std::random_device rd;
    char buf[17];
    std::snprintf(buf, sizeof buf, "%08x%08x", rd(), rd());
    id_prefix_ = buf;
    reset();
}

std::int64_t Transcript::now() const {
    if (clock_) return clock_();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::size_t Transcript::text_size(const json& item) {
    std::size_t n = 96;   // ids, kind, status, timestamps
    for (const char* k : {"text", "summary", "message", "error", "name", "tool_name"}) {
        const auto it = item.find(k);
        if (it != item.end() && it->is_string()) n += it->get_ref<const std::string&>().size();
    }
    const auto p = item.find("preview");
    if (p != item.end() && !p->is_null()) n += p->dump().size();
    return n;
}

void Transcript::reset() {
    items_.clear();
    text_bytes_ = 0;
    active_.reset();
    committed_.clear();
    context_turns_ = 0;       // a new conversation: ARN Core's history is empty
    truncated_ = false;
    conversation_id_ = "c-" + id_prefix_ + "-" + std::to_string(next_conversation_++);
    touch();
}

bool Transcript::is_active(std::uint64_t turn) const noexcept {
    return active_ && turn != 0 && active_->turn_id == turn;
}

std::string_view Transcript::phase() const noexcept {
    return active_ ? std::string_view(active_->phase) : std::string_view{};
}

void Transcript::set_phase(std::string phase) {
    if (!active_) return;
    active_->phase = active_->cancelling ? "cancelling" : std::move(phase);
}

void Transcript::add(json item) {
    item["id"] = "i-" + std::to_string(next_item_++);
    item["created_at"] = now();
    text_bytes_ += text_size(item);
    items_.push_back(std::move(item));
    touch();
    enforce_limits();
}

void Transcript::enforce_limits() {
    while (!items_.empty() && (items_.size() > limits_.max_items || text_bytes_ > limits_.max_text_bytes)) {
        const std::uint64_t turn = turn_of(items_.front());
        if (active_ && turn == active_->turn_id) break;    // never drop the turn in progress
        // Drop the oldest item and the rest of its turn (a turn is contiguous).
        do {
            text_bytes_ -= std::min(text_bytes_, text_size(items_.front()));
            items_.pop_front();
        } while (turn != 0 && !items_.empty() && turn_of(items_.front()) == turn);
        truncated_ = true;
    }
}

// ---------------------------------------------------------------- turns
void Transcript::begin_turn(std::uint64_t turn, std::string_view user_text) {
    if (turn == 0) return;
    if (active_) finish_turn(active_->turn_id, "cancelled");   // defensive; the bridge allows one turn
    active_ = Active{turn, "thinking"};
    add({{"kind", "user"}, {"turn_id", turn}, {"text", std::string(user_text)},
         {"status", "active"}, {"in_context", true}});
}

void Transcript::append_text(std::uint64_t turn, std::string_view delta) {
    if (!is_active(turn) || delta.empty()) return;
    active_->streamed = true;
    const bool open = active_->segment_open && !items_.empty()
                      && items_.back().value("kind", "") == "assistant" && turn_of(items_.back()) == turn;
    if (!open) {
        add({{"kind", "assistant"}, {"turn_id", turn}, {"text", ""}, {"status", "streaming"}});
        active_->segment_open = true;
    }
    items_.back()["text"].get_ref<std::string&>().append(delta);
    text_bytes_ += delta.size();
    set_phase("responding");
    touch();
    if (text_bytes_ > limits_.max_text_bytes) enforce_limits();
}

void Transcript::complete_text(std::uint64_t turn, std::string_view text) {
    if (!is_active(turn) || active_->streamed || text.empty()) return;
    append_text(turn, text);
}

void Transcript::tool_started(std::uint64_t turn, std::string_view call_id, std::string_view name) {
    if (!is_active(turn)) return;
    active_->segment_open = false;
    add({{"kind", "tool"}, {"turn_id", turn}, {"call_id", std::string(call_id)},
         {"name", std::string(name)}, {"status", "running"}});
    set_phase("running_tool");
}

void Transcript::tool_finished(std::uint64_t turn, std::string_view call_id, std::string_view name,
                               std::string_view status, std::string_view error) {
    if (!is_active(turn)) return;
    for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
        if (turn_of(*it) != turn) {
            if (turn_of(*it) != 0) break;
            continue;
        }
        if ((*it).value("kind", "") == "tool" && (*it).value("call_id", "") == call_id
            && (*it).value("status", "") == "running") {
            (*it)["status"] = std::string(status);
            if (!error.empty()) {
                (*it)["error"] = std::string(error);
                text_bytes_ += error.size();
            }
            (*it)["finished_at"] = now();
            break;
        }
    }
    (void)name;
    active_->segment_open = false;
    set_phase("thinking");
    touch();
}

void Transcript::confirmation_requested(std::uint64_t turn, std::string_view confirmation_id,
                                        std::string_view call_id, std::string_view tool_name,
                                        std::string_view summary, bool changes_state, json preview) {
    if (!is_active(turn)) return;
    active_->segment_open = false;
    active_->pending_confirmation = std::string(confirmation_id);
    add({{"kind", "confirmation"}, {"turn_id", turn}, {"confirmation_id", std::string(confirmation_id)},
         {"call_id", std::string(call_id)}, {"tool_name", std::string(tool_name)},
         {"summary", std::string(summary)}, {"changes_state", changes_state},
         {"preview", std::move(preview)}, {"status", "pending"}});
    set_phase("waiting_confirmation");
}

void Transcript::confirmation_resolved(std::uint64_t turn, std::string_view confirmation_id,
                                       std::string_view outcome) {
    if (!is_active(turn)) return;
    for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
        if ((*it).value("kind", "") == "confirmation" && (*it).value("confirmation_id", "") == confirmation_id) {
            if ((*it).value("status", "") == "pending") {
                (*it)["status"] = std::string(outcome);
                (*it)["resolved_at"] = now();
            }
            break;
        }
        if (turn_of(*it) != 0 && turn_of(*it) != turn) break;
    }
    if (active_->pending_confirmation == confirmation_id) active_->pending_confirmation.clear();
    set_phase("thinking");
    touch();
}

void Transcript::turn_error(std::uint64_t turn, std::string_view code, std::string_view message, bool retryable) {
    if (!is_active(turn)) return;
    active_->segment_open = false;
    add({{"kind", "error"}, {"turn_id", turn}, {"code", std::string(code)},
         {"message", std::string(message)}, {"retryable", retryable}});
}

void Transcript::cancel_requested(std::uint64_t turn) {
    if (!is_active(turn)) return;
    active_->cancelling = true;
    active_->phase = "cancelling";
    touch();
}

void Transcript::finish_turn(std::uint64_t turn, std::string_view status) {
    if (!is_active(turn)) return;
    const std::string st(status);
    const bool completed = st == "completed";
    const std::int64_t t = now();
    for (auto it = items_.rbegin(); it != items_.rend(); ++it) {
        const std::uint64_t owner = turn_of(*it);
        if (owner != turn) {
            if (owner != 0 && owner < turn) break;
            continue;
        }
        json& item = *it;
        const std::string kind = item.value("kind", "");
        if (kind == "user") {
            item["status"] = st;
            item["in_context"] = completed;   // ARN Core rolls a cancelled/failed turn back
        } else if (kind == "assistant") {
            item["status"] = st;
            item["finished_at"] = t;
        } else if (kind == "tool" && item.value("status", "") == "running") {
            item["status"] = "canceled";
            item["finished_at"] = t;
        } else if (kind == "confirmation" && item.value("status", "") == "pending") {
            item["status"] = "canceled";
            item["resolved_at"] = t;
        }
    }
    if (completed) {
        committed_.push_back(turn);
        if (committed_.size() > limits_.max_items) committed_.erase(committed_.begin());
    }
    active_.reset();
    apply_context();
    touch();
}

// ---------------------------------------------------------------- context
void Transcript::set_context_turns(std::int64_t n) {
    if (n < 0) return;
    context_turns_ = n;
    apply_context();
    touch();
}

void Transcript::apply_context() {
    if (!context_turns_) return;
    const auto n = static_cast<std::size_t>(std::max<std::int64_t>(0, *context_turns_));
    const std::size_t first = committed_.size() > n ? committed_.size() - n : 0;
    for (auto& item : items_) {
        if (item.value("kind", "") != "user" || item.value("status", "") != "completed") continue;
        const std::uint64_t turn = turn_of(item);
        const bool in = std::find(committed_.begin() + static_cast<std::ptrdiff_t>(first),
                                  committed_.end(), turn) != committed_.end();
        item["in_context"] = in;
    }
}

void Transcript::drop_context() {
    committed_.clear();
    context_turns_ = 0;
    for (auto& item : items_) {
        if (item.value("kind", "") == "user" && item.value("status", "") != "active") item["in_context"] = false;
    }
    touch();
}

void Transcript::notice(std::string_view kind, std::string_view text) {
    add({{"kind", "notice"}, {"notice", std::string(kind)}, {"text", std::string(text)}});
}

// ---------------------------------------------------------------- views
json Transcript::items_json() const {
    json a = json::array();
    for (const auto& item : items_) a.push_back(item);
    return a;
}

json Transcript::in_context_turn_ids() const {
    json ids = json::array();
    for (const auto& item : items_) {
        if (item.value("kind", "") == "user" && item.value("status", "") == "completed"
            && item.value("in_context", false)) {
            ids.push_back(turn_of(item));
        }
    }
    return ids;
}

json Transcript::active_turn_json() const {
    if (!active_) return nullptr;
    return {{"turn_id", active_->turn_id}, {"phase", active_->phase},
            {"confirmation_id", active_->pending_confirmation.empty() ? json(nullptr)
                                                                      : json(active_->pending_confirmation)}};
}

} // namespace arnday::shell
