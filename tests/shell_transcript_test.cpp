// SPDX-License-Identifier: MIT
//
// tests/shell_transcript_test.cpp — the M3 display transcript (snapshot
// source) in isolation, plus the engine's Ready/Done context_turns that drive
// its in_context marks (checked against ARN Core's real history trimming).

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "arnday/assistant_engine.hpp"
#include "arnday/mock_model_provider.hpp"
#include "arnday/shell/transcript.hpp"

using namespace std::chrono_literals;
using json = nlohmann::json;
using arnday::shell::Transcript;
using arnday::shell::TranscriptLimits;

namespace {

int g_checks = 0;
void check(bool cond, const std::string& msg) {
    ++g_checks;
    if (!cond) throw std::runtime_error(msg);
}

std::int64_t g_now = 1'700'000'000'000;
Transcript make(TranscriptLimits limits = {}) {
    return Transcript(limits, [] { return g_now++; });
}

std::vector<std::string> kinds(const json& items) {
    std::vector<std::string> k;
    for (const auto& i : items) k.push_back(i["kind"].get<std::string>());
    return k;
}

void test_phases_and_segments() {
    Transcript t = make();
    check(t.phase().empty() && t.active_turn() == 0 && t.items_json().empty(), "idle and empty");
    const auto r0 = t.revision();
    t.begin_turn(1, "remember dark mode");
    check(t.phase() == "thinking" && t.active_turn() == 1 && t.revision() > r0, "thinking");
    t.append_text(1, "Let me ");
    t.append_text(1, "note that.");
    check(t.phase() == "responding", "responding");
    t.confirmation_requested(1, "confirm-1", "call-1", "memory_note", "Store a note", true, json{{"note", "x"}});
    check(t.phase() == "waiting_confirmation", "waiting");
    check(t.active_turn_json()["confirmation_id"] == "confirm-1", "active turn names the card");
    t.confirmation_resolved(1, "confirm-1", "approved");
    check(t.phase() == "thinking" && t.active_turn_json()["confirmation_id"].is_null(), "back to thinking");
    t.tool_started(1, "call-1", "memory_note");
    check(t.phase() == "running_tool", "running tool");
    t.tool_finished(1, "call-1", "memory_note", "completed", "");
    t.append_text(1, "Saved.");
    t.complete_text(1, "Saved.");        // streamed already: ignored
    t.finish_turn(1, "completed");
    const json items = t.items_json();
    check(kinds(items) == std::vector<std::string>{"user", "assistant", "confirmation", "tool", "assistant"},
          "text, card, tool, text — in order");
    check(items[1]["text"] == "Let me note that." && items[4]["text"] == "Saved.", "two text segments");
    check(items[1]["status"] == "completed" && items[4]["status"] == "completed", "segments completed");
    check(items[2]["status"] == "approved" && items[3]["status"] == "completed", "card and tool statuses");
    check(items[0]["created_at"].get<std::int64_t>() >= 1'700'000'000'000, "injected clock");
    check(t.phase().empty() && t.active_turn() == 0, "idle again");
}

void test_non_streamed_answer_and_stale_events() {
    Transcript t = make();
    t.begin_turn(5, "hi");
    t.complete_text(5, "Whole answer.");     // provider did not stream
    t.finish_turn(5, "completed");
    check(t.items_json()[1]["text"] == "Whole answer.", "final text used when nothing streamed");
    const auto rev = t.revision();
    const auto n = t.size();
    // Events of a finished / unknown turn change nothing.
    t.append_text(5, "late");
    t.append_text(99, "intruder");
    t.tool_started(5, "c", "x");
    t.confirmation_requested(99, "c-99", "k", "t", "s", false, nullptr);
    t.finish_turn(99, "failed");
    check(t.size() == n && t.revision() == rev, "stale events ignored");
}

void test_cancel_closes_open_items() {
    Transcript t = make();
    t.begin_turn(2, "x");
    t.tool_started(2, "c1", "memory_note");
    t.confirmation_requested(2, "k1", "c2", "memory_note", "s", true, nullptr);
    t.cancel_requested(2);
    check(t.phase() == "cancelling", "cancelling");
    t.confirmation_resolved(2, "k1", "canceled");
    check(t.phase() == "cancelling", "stays cancelling until the turn ends");
    t.finish_turn(2, "cancelled");
    const json items = t.items_json();
    check(items[0]["status"] == "cancelled" && items[0]["in_context"] == false, "user cancelled, out of context");
    check(items[1]["status"] == "canceled", "running tool closed");
    check(items[2]["status"] == "canceled", "card closed");
}

void test_context_marks() {
    Transcript t = make();
    for (std::uint64_t turn = 1; turn <= 3; ++turn) {
        t.begin_turn(turn, "q" + std::to_string(turn));
        t.append_text(turn, "a");
        t.finish_turn(turn, "completed");
    }
    t.begin_turn(4, "stopped");
    t.finish_turn(4, "cancelled");
    t.set_context_turns(2);   // ARN Core trimmed the oldest completed turn
    std::vector<bool> in;
    for (const auto& i : t.items_json()) if (i["kind"] == "user") in.push_back(i["in_context"].get<bool>());
    check(in == std::vector<bool>{false, true, true, false}, "trimmed and rolled-back turns are out of context");
    check(t.in_context_turn_ids() == json::array({2, 3}), "in-context ids");
    t.drop_context();
    check(t.in_context_turn_ids().empty(), "restore failure drops everything");
}

void test_reset_and_limits() {
    Transcript t = make({.max_items = 4, .max_text_bytes = 1 << 20});
    const std::string first = t.conversation_id();
    for (std::uint64_t turn = 1; turn <= 4; ++turn) {
        t.begin_turn(turn, "q");
        t.append_text(turn, "a");
        t.finish_turn(turn, "completed");
    }
    check(t.size() <= 4 && t.truncated(), "item limit drops whole old turns");
    check(t.items_json()[0]["kind"] == "user", "starts at a turn boundary");
    // The active turn is never dropped, however long.
    Transcript big = make({.max_items = 100, .max_text_bytes = 2000});
    big.begin_turn(1, "old");
    big.finish_turn(1, "completed");
    big.begin_turn(2, "long");
    big.append_text(2, std::string(5000, 'x'));
    check(big.active_turn() == 2 && big.items_json()[0]["turn_id"] == 2, "old turn dropped, active turn kept");
    t.notice("restored", "kept");
    t.reset();
    check(t.items_json().empty() && !t.truncated() && t.conversation_id() != first, "reset: new conversation");
    check(t.context_turns() == 0, "empty context after reset");
}

// ---- engine: context_turns follows ARN Core's real history ----------------
void test_engine_context_turns() {
    arnday::testing::MockConfig cfg;
    for (int i = 0; i < 4; ++i) {
        arnday::testing::MockTurnStep s;
        s.text = "answer " + std::to_string(i);
        cfg.script.push_back(s);
    }
    arnday::EngineConfig ec;
    ec.provider_override = std::make_shared<arnday::testing::MockModelProvider>(cfg);
    ec.max_history_entries = 4;   // two user+assistant turns
    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "start");
    auto next = [&](arnday::EngineEventKind kind) {
        const auto end = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < end) {
            auto e = engine.events()->try_pop_for(10ms);
            if (e && e->kind == kind) return *e;
        }
        throw std::runtime_error("engine event timeout");
    };
    check(next(arnday::EngineEventKind::Ready).context_turns == 0, "Ready: empty history");
    std::vector<std::int64_t> seen;
    for (int i = 0; i < 4; ++i) {
        engine.submit_prompt("q" + std::to_string(i));
        seen.push_back(next(arnday::EngineEventKind::Done).context_turns);
    }
    // ARN Core trims whole oldest turns at the START of each request, so after
    // a turn the history holds at most max_history_entries + that turn.
    check(seen[0] == 1 && seen[1] == 2 && seen[2] == 3, "turns accumulate");
    check(seen[3] == 3, "the 4th turn trimmed the oldest one (got " + std::to_string(seen[3]) + ")");
    engine.shutdown();
}

} // namespace

int main() {
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        {"phases and text segments", test_phases_and_segments},
        {"non-streamed answer, stale events", test_non_streamed_answer_and_stale_events},
        {"cancel closes open items", test_cancel_closes_open_items},
        {"context marks", test_context_marks},
        {"reset and limits", test_reset_and_limits},
        {"engine context_turns", test_engine_context_turns},
    };
    int failed = 0;
    for (const auto& t : tests) {
        try {
            t.fn();
            std::cout << "[ ok ] " << t.name << '\n';
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << t.name << ": " << ex.what() << '\n';
        }
    }
    std::cout << (failed ? "Transcript tests FAILED" : "Transcript tests passed") << " (" << g_checks << " checks)\n";
    return failed ? 1 : 0;
}
