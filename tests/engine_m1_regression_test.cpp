// SPDX-License-Identifier: MIT
//
// tests/engine_m1_regression_test.cpp — regression tests for the M1 backend
// fixes (B1-B5, B7) at the AssistantEngine level. Fully offline: every model
// answer comes from the stateless MockModelProvider.
//
//   B1  conversation carried from one engine to the next (take_conversation /
//       initial_conversation), interrupted turns never half-written
//   B2  Stop while a confirmation is pending ends the turn at once; Stop also
//       cancels queued prompts; Stop racing an answer never deadlocks
//   B3  every confirmation resolves exactly once (approved / rejected /
//       timeout / canceled) before Done; stale tokens are refused
//   B4  typed ToolStarted / ToolFinished pairs with the model's call id
//   B5  stateless Mock: export / JSON / import round trip; invalid data rejected
//   B7  typed errors (code, HTTP status, retryable) instead of plain strings

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "arnday/arnday_tools.hpp"
#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/mock_model_provider.hpp"

#include <arn/core/persistence/conversation_store.hpp>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using arnday::EngineEvent;
using arnday::EngineEventKind;
using arnday::testing::MockConfig;
using arnday::testing::MockModelProvider;
using arnday::testing::MockTurnStep;

namespace {

int g_checks = 0;
void check(bool cond, const std::string& msg) {
    ++g_checks;
    if (!cond) throw std::runtime_error(msg);
}

MockTurnStep reply(std::string text) {
    MockTurnStep s;
    s.kind = MockTurnStep::Kind::ReplyText;
    s.text = std::move(text);
    return s;
}
MockTurnStep call_tool(std::string name, std::string id, nlohmann::json args) {
    MockTurnStep s;
    s.kind = MockTurnStep::Kind::CallTool;
    s.tool_name = std::move(name);
    s.tool_id = std::move(id);
    s.tool_arguments = std::move(args);
    return s;
}
MockTurnStep failure(arn::core::ErrorCode code, std::string msg, std::optional<int> http = {}) {
    MockTurnStep s;
    s.kind = MockTurnStep::Kind::Fail;
    s.fail_code = code;
    s.text = std::move(msg);
    s.fail_http_status = http;
    return s;
}

/// Engine wrapper with an event log.
struct Harness {
    std::shared_ptr<MockModelProvider> mock;
    std::unique_ptr<arnday::AssistantEngine> engine;
    std::vector<EngineEvent> log;

    explicit Harness(MockConfig cfg, std::chrono::milliseconds confirm_timeout = 60s,
                     std::optional<arn::core::Conversation> initial = {}) {
        mock = std::make_shared<MockModelProvider>(std::move(cfg));
        arnday::EngineConfig ec;
        ec.provider_override = mock;
        ec.confirmation_timeout = confirm_timeout;
        ec.initial_conversation = std::move(initial);
        engine = std::make_unique<arnday::AssistantEngine>(std::move(ec));
        check(engine->start(), "engine.start()");
        check(wait_for(EngineEventKind::Ready, 0, 3s).has_value(), "engine never became Ready");
    }

    /// Wait for an event of `kind` (for `turn`, or any turn when 0); everything
    /// popped is appended to the log.
    std::optional<EngineEvent> wait_for(EngineEventKind kind, std::uint64_t turn,
                                        std::chrono::milliseconds window) {
        for (std::size_t i = scanned_; i < log.size(); ++i) {
            if (log[i].kind == kind && (turn == 0 || log[i].turn_id == turn)) {
                scanned_ = i + 1;
                return log[i];
            }
        }
        scanned_ = log.size();
        const auto end = Clock::now() + window;
        while (Clock::now() < end) {
            auto e = engine->events()->try_pop_for(10ms);
            if (!e) continue;
            log.push_back(*e);
            scanned_ = log.size();
            if (e->kind == kind && (turn == 0 || e->turn_id == turn)) return *e;
        }
        return std::nullopt;
    }

    std::vector<EngineEvent> of_turn(std::uint64_t turn) const {
        std::vector<EngineEvent> out;
        for (const auto& e : log) if (e.turn_id == turn) out.push_back(e);
        return out;
    }

    std::size_t scanned_{0};
};

int count(const std::vector<EngineEvent>& ev, EngineEventKind k) {
    int n = 0;
    for (const auto& e : ev) n += e.kind == k;
    return n;
}

std::ptrdiff_t index_of(const std::vector<EngineEvent>& ev, EngineEventKind k) {
    for (std::size_t i = 0; i < ev.size(); ++i) if (ev[i].kind == k) return static_cast<std::ptrdiff_t>(i);
    return -1;
}

MockConfig note_script(int repeats = 1) {
    MockConfig cfg;
    for (int i = 0; i < repeats; ++i) {
        cfg.script.push_back(call_tool("memory_note", "call-" + std::to_string(i + 1),
                                       {{"note", "dark mode " + std::to_string(i)}}));
        cfg.script.push_back(reply("Saved."));
    }
    return cfg;
}

// ===================================================================== B2
void test_b2_stop_during_confirmation_is_immediate() {
    // Two tool calls: the first is interrupted (its follow-up reply is never
    // requested), the second belongs to the next turn.
    MockConfig cfg;
    cfg.script = {call_tool("memory_note", "call-1", {{"note", "a"}}),
                  call_tool("memory_note", "call-2", {{"note", "b"}}),
                  reply("Saved.")};
    Harness h(cfg, /*confirm_timeout=*/60s);
    const auto turn = h.engine->submit_prompt("remember dark mode");
    check(turn > 0, "submit_prompt returned no turn id");
    check(h.wait_for(EngineEventKind::ConfirmationRequested, turn, 3s).has_value(),
          "no ConfirmationRequested");
    const auto t0 = Clock::now();
    h.engine->request_cancel();
    auto done = h.wait_for(EngineEventKind::Done, turn, 3s);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    check(done.has_value(), "no Done after Stop");
    check(done->was_cancelled && !done->ok, "Done after Stop must be cancelled");
    check(ms < 500, "Stop during confirmation took " + std::to_string(ms) + " ms (must be < 500)");
    auto ev = h.of_turn(turn);
    check(count(ev, EngineEventKind::ConfirmationResolved) == 1, "exactly one ConfirmationResolved");
    const auto resolved = ev[static_cast<std::size_t>(index_of(ev, EngineEventKind::ConfirmationResolved))];
    check(resolved.confirmation_outcome == "canceled", "outcome must be canceled, got " + resolved.confirmation_outcome);
    check(index_of(ev, EngineEventKind::ConfirmationResolved) < index_of(ev, EngineEventKind::Done),
          "ConfirmationResolved must precede Done");
    check(count(ev, EngineEventKind::ToolStarted) == 0, "a cancelled confirmation must not start the tool");
    check(count(ev, EngineEventKind::Error) == 0, "cancellation is not an error");
    // The engine is usable afterwards and the next confirmation works normally.
    const auto next = h.engine->submit_prompt("again");
    auto req = h.wait_for(EngineEventKind::ConfirmationRequested, next, 3s);
    check(req.has_value(), "second turn did not reach its confirmation");
    check(h.engine->submit_answer_confirmation(req->confirmation_token, true), "answer refused");
    auto done2 = h.wait_for(EngineEventKind::Done, next, 3s);
    check(done2.has_value() && done2->ok, "second turn did not complete");
}

void test_b2_stop_cancels_queued_prompts() {
    MockConfig cfg;
    cfg.gate_each_turn = true; // the first prompt blocks inside the model
    Harness h(cfg);
    const auto a = h.engine->submit_prompt("one");
    const auto b = h.engine->submit_prompt("two");
    const auto c = h.engine->submit_prompt("three");
    std::this_thread::sleep_for(50ms);
    const auto t0 = Clock::now();
    h.engine->request_cancel();
    for (auto t : {a, b, c}) {
        auto d = h.wait_for(EngineEventKind::Done, t, 2s);
        check(d.has_value() && d->was_cancelled, "queued turn " + std::to_string(t) + " not cancelled");
    }
    check(Clock::now() - t0 < 1s, "cancelling the queue took too long");
    check(h.mock->request_count() <= 1, "queued prompts must not reach the model after Stop");
    // A prompt submitted after the Stop runs normally.
    h.mock->release_next_turn();
    const auto d = h.engine->submit_prompt("four");
    h.mock->release_next_turn();
    auto done = h.wait_for(EngineEventKind::Done, d, 3s);
    check(done.has_value() && done->ok, "a prompt submitted after Stop must run");
}

void test_b2_b3_stop_racing_answer_never_deadlocks() {
    // 50 rounds: an approve and a Stop hit the same pending confirmation at the
    // same moment. Whatever wins, the turn ends with exactly one resolution and
    // exactly one Done, quickly. (A fresh engine per round keeps the mock
    // script aligned whichever side wins.)
    for (int round = 0; round < 50; ++round) {
        Harness h(note_script(), 60s);
        const auto turn = h.engine->submit_prompt("race " + std::to_string(round));
        auto req = h.wait_for(EngineEventKind::ConfirmationRequested, turn, 3s);
        check(req.has_value(), "round " + std::to_string(round) + ": no confirmation");
        std::atomic<bool> go{false};
        std::thread answerer([&] { while (!go) {} (void)h.engine->submit_answer_confirmation(req->confirmation_token, true); });
        std::thread stopper([&] { while (!go) {} h.engine->request_cancel(); });
        go = true;
        answerer.join();
        stopper.join();
        auto done = h.wait_for(EngineEventKind::Done, turn, 2s);
        check(done.has_value(), "round " + std::to_string(round) + ": deadlock (no Done)");
        auto ev = h.of_turn(turn);
        check(count(ev, EngineEventKind::ConfirmationResolved) == 1,
              "round " + std::to_string(round) + ": resolutions != 1");
        check(count(ev, EngineEventKind::Done) == 1, "round " + std::to_string(round) + ": Done != 1");
        check(count(ev, EngineEventKind::ToolStarted) == count(ev, EngineEventKind::ToolFinished),
              "round " + std::to_string(round) + ": unpaired tool events");
    }
}

void test_b2_shutdown_during_confirmation_is_prompt() {
    for (int i = 0; i < 10; ++i) {
        Harness h(note_script(), 60s);
        const auto turn = h.engine->submit_prompt("pending at shutdown");
        check(h.wait_for(EngineEventKind::ConfirmationRequested, turn, 3s).has_value(), "no confirmation");
        const auto t0 = Clock::now();
        h.engine->shutdown();
        check(Clock::now() - t0 < 1s, "shutdown blocked on a pending confirmation");
        check(!h.engine->submit_answer_confirmation("anything", true), "answers after shutdown are refused");
    }
}

// ===================================================================== B3
void test_b3_timeout_resolves_and_stale_token_is_harmless() {
    Harness h(note_script(2), /*confirm_timeout=*/300ms);
    const auto t1 = h.engine->submit_prompt("first");
    auto req1 = h.wait_for(EngineEventKind::ConfirmationRequested, t1, 3s);
    check(req1.has_value(), "no first confirmation");
    auto res1 = h.wait_for(EngineEventKind::ConfirmationResolved, t1, 3s);
    check(res1.has_value() && res1->confirmation_outcome == "timeout", "timeout must resolve as timeout");
    check(res1->confirmation_token == req1->confirmation_token, "resolution must name the same token");
    auto done1 = h.wait_for(EngineEventKind::Done, t1, 3s);
    check(done1.has_value() && done1->ok, "the turn continues after a timeout (tool declined)");
    check(count(h.of_turn(t1), EngineEventKind::ToolStarted) == 0, "timed-out tool must not run");

    // The stale card is clicked: refused, no event at all.
    const auto before = h.log.size();
    check(!h.engine->submit_answer_confirmation(req1->confirmation_token, true), "stale token must be refused");
    std::this_thread::sleep_for(100ms);
    while (auto e = h.engine->events()->try_pop()) h.log.push_back(*e);
    check(h.log.size() == before, "a stale answer must not produce any event");

    // Next turn: the old token cannot answer the new confirmation.
    const auto t2 = h.engine->submit_prompt("second");
    auto req2 = h.wait_for(EngineEventKind::ConfirmationRequested, t2, 3s);
    check(req2.has_value(), "no second confirmation");
    check(req2->confirmation_token != req1->confirmation_token, "tokens must be unique");
    check(!h.engine->submit_answer_confirmation(req1->confirmation_token, true),
          "an old token must not answer a new confirmation");
    check(h.engine->submit_answer_confirmation(req2->confirmation_token, false), "rejection refused");
    auto res2 = h.wait_for(EngineEventKind::ConfirmationResolved, t2, 3s);
    check(res2.has_value() && res2->confirmation_outcome == "rejected", "rejection must resolve as rejected");
    check(h.wait_for(EngineEventKind::Done, t2, 3s).has_value(), "second turn did not finish");
}

void test_b3_approved_resolution_precedes_done() {
    Harness h(note_script());
    const auto t = h.engine->submit_prompt("note");
    auto req = h.wait_for(EngineEventKind::ConfirmationRequested, t, 3s);
    check(req.has_value(), "no confirmation");
    check(!req->tool_call_id.empty(), "ConfirmationRequested must carry the call id");
    check(req->preview_json.find("dark mode") != std::string::npos, "preview must show the arguments");
    check(h.engine->submit_answer_confirmation(req->confirmation_token, true), "approve refused");
    check(h.wait_for(EngineEventKind::Done, t, 3s).has_value(), "no Done");
    auto ev = h.of_turn(t);
    check(count(ev, EngineEventKind::ConfirmationRequested) == 1,
          "exactly one confirmation (ARN Core must not ask twice)");
    const auto r = index_of(ev, EngineEventKind::ConfirmationResolved);
    check(r >= 0 && ev[static_cast<std::size_t>(r)].confirmation_outcome == "approved", "outcome approved");
    check(r < index_of(ev, EngineEventKind::Done), "resolution before Done");
}

// ===================================================================== B4
void test_b4_tool_lifecycle_is_typed_and_paired() {
    MockConfig cfg = note_script();
    cfg.script.push_back(call_tool("current_datetime", "call-clock", nlohmann::json::object()));
    cfg.script.push_back(reply("It is now."));
    Harness h(cfg);

    // Approved, confirmation-required tool.
    const auto t1 = h.engine->submit_prompt("note");
    auto req = h.wait_for(EngineEventKind::ConfirmationRequested, t1, 3s);
    check(req.has_value(), "no confirmation");
    check(h.engine->submit_answer_confirmation(req->confirmation_token, true), "approve refused");
    check(h.wait_for(EngineEventKind::Done, t1, 3s).has_value(), "no Done");
    auto ev = h.of_turn(t1);
    check(count(ev, EngineEventKind::ToolStarted) == 1 && count(ev, EngineEventKind::ToolFinished) == 1,
          "approved tool: exactly one started/finished pair");
    const auto s = index_of(ev, EngineEventKind::ToolStarted);
    const auto f = index_of(ev, EngineEventKind::ToolFinished);
    const auto& started = ev[static_cast<std::size_t>(s)];
    const auto& finished = ev[static_cast<std::size_t>(f)];
    check(started.tool_call_id == "call-1", "ToolStarted must carry the model's call id, got '" + started.tool_call_id + "'");
    check(finished.tool_call_id == "call-1" && finished.tool_name == "memory_note", "ToolFinished identity");
    check(finished.tool_status == "completed" && finished.ok, "ToolFinished status completed");
    check(index_of(ev, EngineEventKind::ConfirmationResolved) < s, "the tool starts only after approval");
    check(s < f && f < index_of(ev, EngineEventKind::Done), "order: started < finished < Done");

    // Read-only tool: allowed by policy, no confirmation, still a pair.
    const auto t2 = h.engine->submit_prompt("time?");
    check(h.wait_for(EngineEventKind::Done, t2, 3s).has_value(), "no Done for clock turn");
    auto ev2 = h.of_turn(t2);
    check(count(ev2, EngineEventKind::ConfirmationRequested) == 0, "read-only tool must not ask");
    check(count(ev2, EngineEventKind::ToolStarted) == 1 && count(ev2, EngineEventKind::ToolFinished) == 1,
          "read-only tool: one pair");
    check(ev2[static_cast<std::size_t>(index_of(ev2, EngineEventKind::ToolStarted))].tool_call_id == "call-clock",
          "clock call id");
}

void test_b4_rejected_or_unknown_tools_produce_no_tool_events() {
    MockConfig cfg = note_script();
    cfg.script.push_back(call_tool("delete_everything", "call-x", nlohmann::json::object()));
    cfg.script.push_back(reply("Could not."));
    Harness h(cfg);
    const auto t1 = h.engine->submit_prompt("note");
    auto req = h.wait_for(EngineEventKind::ConfirmationRequested, t1, 3s);
    check(req.has_value(), "no confirmation");
    check(h.engine->submit_answer_confirmation(req->confirmation_token, false), "reject refused");
    check(h.wait_for(EngineEventKind::Done, t1, 3s).has_value(), "no Done (rejected)");
    check(count(h.of_turn(t1), EngineEventKind::ToolStarted) == 0, "rejected tool must not start");
    const auto t2 = h.engine->submit_prompt("unknown tool");
    check(h.wait_for(EngineEventKind::Done, t2, 3s).has_value(), "no Done (unknown tool)");
    check(count(h.of_turn(t2), EngineEventKind::ToolStarted) == 0, "unknown tool must not start");
    // No progress text is ever interpreted as a tool event any more.
    for (const auto& e : h.log) {
        if (e.kind == EngineEventKind::ToolStarted) {
            check(e.tool_call_id.rfind("Running", 0) != 0, "tool call id derived from progress text");
        }
    }
}

// ===================================================================== B5
void test_b5_stateless_mock_export_json_import_roundtrip() {
    MockConfig cfg = note_script();
    cfg.script.push_back(reply("Second answer."));
    auto mock = std::make_shared<MockModelProvider>(cfg);
    arn::core::AgentSession session({.system_instruction = "You are a test."});
    std::vector<std::string> notes;
    session.set_tools(arnday::make_default_tool_registry(&notes));
    session.set_tool_policy(arn::core::ToolPolicy{});
    session.set_confirmation_handler([](const arn::core::ConfirmationRequest&) { return true; });
    check(session.configure_provider(mock, "").ok, "configure_provider with the stateless Mock");
    check(session.send("remember dark mode").has_value(), "turn with a tool call failed");
    check(notes.size() == 1, "the approved tool must have run once");

    auto exported = session.export_conversation("roundtrip");
    check(exported.has_value(), "export failed with the stateless Mock (B5)");
    check(exported->messages.size() == 4, "user, assistant(tool call), tool, assistant: got "
          + std::to_string(exported->messages.size()));

    // JSON (the persistence format) round trip.
    const nlohmann::json doc = arn::core::conversation_to_json(*exported);
    auto parsed = arn::core::conversation_from_json(doc);
    check(parsed.has_value(), "conversation_from_json rejected our own export");
    check(parsed->messages.size() == exported->messages.size(), "JSON round trip lost messages");

    // Import into a fresh session and continue: the model sees the old turn.
    auto mock2 = std::make_shared<MockModelProvider>(MockConfig{});
    arn::core::AgentSession next({.system_instruction = "ignored, replaced by import"});
    check(next.configure_provider(mock2, "").ok, "configure second session");
    check(next.import_conversation(std::move(*parsed)).has_value(), "import failed");
    check(next.send("and now?").has_value(), "continuation failed");
    const auto seen = mock2->last_request_messages();
    check(seen.size() == 5 && seen.front().text == "remember dark mode",
          "the continued request must contain the restored history");
}

void test_b5_invalid_conversation_is_rejected_without_damage() {
    auto mock = std::make_shared<MockModelProvider>(MockConfig{});
    arn::core::AgentSession session({.system_instruction = "test"});
    check(session.configure_provider(mock, "").ok, "configure");
    check(session.send("hello").has_value(), "first turn");
    const auto before = session.history();

    // A tool result without the assistant tool call it answers.
    arn::core::Conversation broken;
    broken.id = "broken";
    broken.messages.push_back(arn::core::ChatMessage::user_message("hi"));
    broken.messages.push_back(arn::core::ChatMessage::tool_message("nope", "memory_note", {{"ok", true}}));
    check(!session.import_conversation(broken).has_value(), "a malformed conversation must be rejected");
    check(session.history().size() == before.size(), "a rejected import must leave the history unchanged");

    // A corrupt document never yields a conversation.
    nlohmann::json doc = arn::core::conversation_to_json(*session.export_conversation("x"));
    doc["version"] = 999;
    check(!arn::core::conversation_from_json(doc).has_value(), "unsupported version must be rejected");
}

// ===================================================================== B1
void test_b1_conversation_carries_to_next_engine() {
    MockConfig cfg;
    cfg.script = {reply("Paris."), reply("About 2.1 million.")};
    std::optional<arn::core::Conversation> carried;
    {
        Harness a(cfg);
        auto t1 = a.engine->submit_prompt("Capital of France?");
        check(a.wait_for(EngineEventKind::Done, t1, 3s).has_value(), "turn 1");
        auto t2 = a.engine->submit_prompt("Population?");
        check(a.wait_for(EngineEventKind::Done, t2, 3s).has_value(), "turn 2");
        check(!a.engine->take_conversation().has_value(), "no conversation before shutdown");
        a.engine->shutdown();
        carried = a.engine->take_conversation();
        check(carried.has_value() && carried->messages.size() == 4, "4 messages carried");
        check(!a.engine->take_conversation().has_value(), "take_conversation hands it out once");
    }
    Harness b(MockConfig{}, 60s, carried);
    bool restored_ok = false;
    for (const auto& e : b.log) {
        if (e.kind == EngineEventKind::Ready) restored_ok = e.restored_messages == 4;
    }
    check(restored_ok, "Ready must report 4 restored messages");
    auto t = b.engine->submit_prompt("And Berlin?");
    check(b.wait_for(EngineEventKind::Done, t, 3s).has_value(), "continued turn");
    const auto seen = b.mock->last_request_messages();
    check(seen.size() == 5 && seen[0].text == "Capital of France?" && seen[3].text == "About 2.1 million.",
          "the new engine's model must see the previous conversation");
}

void test_b1_interrupted_turn_is_not_carried() {
    MockConfig cfg;
    cfg.script = {reply("First answer.")};
    cfg.gate_each_turn = true;
    Harness a(cfg);
    a.mock->release_next_turn();
    auto t1 = a.engine->submit_prompt("kept question");
    check(a.wait_for(EngineEventKind::Done, t1, 3s).has_value(), "turn 1");
    auto t2 = a.engine->submit_prompt("interrupted question"); // blocks in the gate
    std::this_thread::sleep_for(50ms);
    a.engine->shutdown(); // provider/model change while generating
    auto conversation = a.engine->take_conversation();
    check(conversation.has_value() && conversation->messages.size() == 2,
          "only the completed turn is carried (ARN Core rolls the interrupted one back)");
    bool done_cancelled = false;
    while (auto e = a.engine->events()->try_pop()) {
        if (e->kind == EngineEventKind::Done && e->turn_id == t2) done_cancelled = e->was_cancelled;
    }
    check(done_cancelled, "the interrupted turn still ends with a cancelled Done");
}

void test_b1_invalid_initial_conversation_reports_and_starts_clean() {
    arn::core::Conversation broken;
    broken.id = "broken";
    broken.messages.push_back(arn::core::ChatMessage::tool_message("x", "y", nlohmann::json::object()));
    Harness h(MockConfig{}, 60s, broken);
    bool conversation_error = false;
    std::size_t restored = 99;
    for (const auto& e : h.log) {
        if (e.kind == EngineEventKind::Error && e.error_stage == arnday::EngineErrorStage::Conversation) {
            conversation_error = !e.error_code.empty();
        }
        if (e.kind == EngineEventKind::Ready) restored = e.restored_messages;
    }
    check(conversation_error, "a failed restore must be reported with a typed error");
    check(restored == 0, "a failed restore restores nothing");
    auto t = h.engine->submit_prompt("still works?");
    auto done = h.wait_for(EngineEventKind::Done, t, 3s);
    check(done.has_value() && done->ok, "the engine stays usable after a failed restore");
    check(h.mock->last_request_messages().size() == 1, "no partial history after a failed restore");
}

// ===================================================================== B7
void test_b7_errors_are_typed() {
    struct Case { arn::core::ErrorCode code; std::optional<int> http; const char* name; bool retryable; };
    const Case cases[] = {
        {arn::core::ErrorCode::authentication, 401, "authentication", false},
        {arn::core::ErrorCode::rate_limited, 429, "rate_limited", true},
        {arn::core::ErrorCode::network, std::nullopt, "network", true},
        {arn::core::ErrorCode::timeout, std::nullopt, "timeout", true},
        {arn::core::ErrorCode::provider_error, 503, "provider_error", true},
        {arn::core::ErrorCode::quota_exceeded, 402, "quota_exceeded", false},
    };
    MockConfig cfg;
    for (const auto& c : cases) cfg.script.push_back(failure(c.code, std::string("simulated ") + c.name, c.http));
    Harness h(cfg);
    for (const auto& c : cases) {
        const auto t = h.engine->submit_prompt(std::string("trigger ") + c.name);
        auto err = h.wait_for(EngineEventKind::Error, t, 3s);
        check(err.has_value(), std::string("no Error for ") + c.name);
        check(err->error_code == c.name, std::string("error_code ") + err->error_code + " != " + c.name);
        check(err->error_stage == arnday::EngineErrorStage::Prompt, "stage Prompt");
        check(err->http_status == c.http.value_or(0), std::string("http status for ") + c.name);
        check(err->retryable == c.retryable, std::string("retryable for ") + c.name);
        check(err->text.find(std::string("simulated ") + c.name) != std::string::npos, "message kept");
        auto done = h.wait_for(EngineEventKind::Done, t, 3s);
        check(done.has_value() && !done->ok && !done->was_cancelled, "failed turn ends with Done(ok=false)");
    }
}

void test_b7_cancellation_is_not_an_error() {
    MockConfig cfg;
    cfg.gate_each_turn = true;
    Harness h(cfg);
    const auto t = h.engine->submit_prompt("block");
    std::this_thread::sleep_for(50ms);
    h.engine->request_cancel();
    auto done = h.wait_for(EngineEventKind::Done, t, 3s);
    check(done.has_value() && done->was_cancelled, "cancelled Done");
    check(count(h.of_turn(t), EngineEventKind::Error) == 0, "cancellation must not be reported as Error");
    check(count(h.of_turn(t), EngineEventKind::Cancelled) == 1, "exactly one Cancelled");
}

void test_b7_missing_key_is_typed_authentication() {
    struct EmptyStore final : arnday::ISecretStore {
        arnday::SecretStoreStatus store_secret(std::string_view, std::string_view) noexcept override {
            return arnday::SecretStoreStatus::Ok;
        }
        std::optional<std::string> load_secret(std::string_view) noexcept override { return std::nullopt; }
        arnday::SecretStoreStatus delete_secret(std::string_view) noexcept override {
            return arnday::SecretStoreStatus::Ok;
        }
        bool has_secret(std::string_view) noexcept override { return false; }
        std::string_view backend_name() const noexcept override { return "Empty"; }
        std::string last_error() const noexcept override { return {}; }
    };
    arnday::EngineConfig ec;
    ec.provider_id = arnday::ProviderId::gemini;
    ec.secret_store = std::make_shared<EmptyStore>();
    ec.provider_override = std::make_shared<MockModelProvider>(MockConfig{});
    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "start");
    std::optional<EngineEvent> err;
    const auto end = Clock::now() + 3s;
    while (!err && Clock::now() < end) {
        auto e = engine.events()->try_pop_for(20ms);
        if (e && e->kind == EngineEventKind::Error) err = *e;
    }
    check(err.has_value(), "missing key must be reported");
    check(err->error_code == "authentication", "missing key code, got " + err->error_code);
    check(err->error_stage == arnday::EngineErrorStage::ProviderConfiguration, "stage");
    // A prompt to an unconfigured engine fails cleanly, typed.
    const auto t = engine.submit_prompt("hello");
    std::optional<EngineEvent> done;
    std::optional<EngineEvent> perr;
    const auto end2 = Clock::now() + 3s;
    while (!done && Clock::now() < end2) {
        auto e = engine.events()->try_pop_for(20ms);
        if (!e || e->turn_id != t) continue;
        if (e->kind == EngineEventKind::Error) perr = *e;
        if (e->kind == EngineEventKind::Done) done = *e;
    }
    check(perr.has_value() && perr->error_code == "invalid_configuration", "prompt error is typed");
    check(done.has_value() && !done->ok, "prompt to an unconfigured engine ends with Done(ok=false)");
    engine.shutdown();
    check(!engine.take_conversation().has_value(), "nothing to carry from an unconfigured engine");
}

void test_turn_ids_are_unique_and_stamped() {
    MockConfig cfg;
    cfg.script = {reply("a"), reply("b")};
    Harness h(cfg);
    const auto t1 = h.engine->submit_prompt("1");
    const auto t2 = h.engine->submit_prompt("2");
    check(t1 > 0 && t2 > t1, "turn ids increase");
    check(h.wait_for(EngineEventKind::Done, t2, 3s).has_value(), "both turns finish");
    for (const auto& e : h.log) {
        if (e.kind == EngineEventKind::Token || e.kind == EngineEventKind::Done) {
            check(e.turn_id == t1 || e.turn_id == t2, "every turn event carries its turn id");
        }
    }
    check(count(h.of_turn(t1), EngineEventKind::Done) == 1 && count(h.of_turn(t2), EngineEventKind::Done) == 1,
          "exactly one Done per turn");
}

} // namespace

int main() {
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        {"B2 stop during confirmation is immediate", test_b2_stop_during_confirmation_is_immediate},
        {"B2 stop cancels queued prompts", test_b2_stop_cancels_queued_prompts},
        {"B2/B3 stop racing answer x50", test_b2_b3_stop_racing_answer_never_deadlocks},
        {"B2 shutdown during confirmation x10", test_b2_shutdown_during_confirmation_is_prompt},
        {"B3 timeout + stale token", test_b3_timeout_resolves_and_stale_token_is_harmless},
        {"B3 approved resolution precedes Done", test_b3_approved_resolution_precedes_done},
        {"B4 typed, paired tool lifecycle", test_b4_tool_lifecycle_is_typed_and_paired},
        {"B4 rejected/unknown tools: no tool events", test_b4_rejected_or_unknown_tools_produce_no_tool_events},
        {"B5 export/JSON/import round trip", test_b5_stateless_mock_export_json_import_roundtrip},
        {"B5 invalid conversation rejected", test_b5_invalid_conversation_is_rejected_without_damage},
        {"B1 conversation carried to next engine", test_b1_conversation_carries_to_next_engine},
        {"B1 interrupted turn not carried", test_b1_interrupted_turn_is_not_carried},
        {"B1 invalid initial conversation", test_b1_invalid_initial_conversation_reports_and_starts_clean},
        {"B7 typed errors", test_b7_errors_are_typed},
        {"B7 cancellation is not an error", test_b7_cancellation_is_not_an_error},
        {"B7 missing key typed", test_b7_missing_key_is_typed_authentication},
        {"turn ids", test_turn_ids_are_unique_and_stamped},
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
    std::cout << (failed ? "M1 regression tests FAILED: " : "M1 regression tests passed: ")
              << (sizeof(tests) / sizeof(tests[0]) - failed) << "/" << (sizeof(tests) / sizeof(tests[0]))
              << " (" << g_checks << " checks)\n";
    return failed ? 1 : 0;
}
