// SPDX-License-Identifier: MIT
//
// tests/engine_bridge_m1_test.cpp — M1 regression tests at the Qt boundary
// (EngineBridge + ChatMessageModel), fully offline.
//
//   B1  changing provider / model / key keeps the conversation: the new
//       engine's model receives the old history; an interrupted turn and a
//       missing-key detour do not corrupt it; "New chat" really starts fresh
//   B3  the confirmation card disappears when the confirmation ends
//   B6  UI-side errors never end or alter the active turn; engine errors are
//       shown, and only the turn's Done ends it
//   B7  the error code reaches the UI (lastErrorCode)

#include <QCoreApplication>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

#include "arnday/mock_model_provider.hpp"
#include "arnday/qt/engine_bridge.hpp"

using namespace std::chrono_literals;
using arnday::testing::MockConfig;
using arnday::testing::MockModelProvider;
using arnday::testing::MockTurnStep;

namespace {

void check(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class MemorySecretStore final : public arnday::ISecretStore {
public:
    arnday::SecretStoreStatus store_secret(std::string_view id, std::string_view value) noexcept override {
        std::lock_guard lock(mutex_);
        values_[std::string(id)] = std::string(value);
        return arnday::SecretStoreStatus::Ok;
    }
    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        const auto it = values_.find(std::string(id));
        return it == values_.end() ? std::nullopt : std::optional<std::string>{it->second};
    }
    arnday::SecretStoreStatus delete_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        values_.erase(std::string(id));
        return arnday::SecretStoreStatus::Ok;
    }
    bool has_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        return values_.contains(std::string(id));
    }
    std::string_view backend_name() const noexcept override { return "Memory"; }
    std::string last_error() const noexcept override { return {}; }
private:
    std::mutex mutex_;
    std::map<std::string, std::string> values_;
};

std::filesystem::path make_temp_settings() {
    static std::mt19937_64 rng{std::random_device{}()};
    const auto dir = std::filesystem::temp_directory_path() / ("arnday-bridge-m1-" + std::to_string(rng()));
    std::filesystem::create_directories(dir);
    return dir / "settings.json";
}

bool wait_until(const std::function<bool()>& predicate, std::chrono::milliseconds timeout = 3s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        if (predicate()) return true;
        std::this_thread::sleep_for(5ms);
    }
    QCoreApplication::processEvents();
    return predicate();
}

MockTurnStep reply(std::string text) {
    MockTurnStep s;
    s.text = std::move(text);
    return s;
}

/// Every engine the bridge builds gets the next scripted mock; the test keeps
/// a handle on each to inspect what that "model" received.
struct MockFactory {
    std::vector<MockConfig> configs;
    std::vector<std::shared_ptr<MockModelProvider>> created;
    arnday::EngineBridge::ProviderFactory fn() {
        return [this](arnday::ProviderId) {
            MockConfig cfg = created.size() < configs.size() ? configs[created.size()] : MockConfig{};
            auto mock = std::make_shared<MockModelProvider>(cfg);
            created.push_back(mock);
            return std::shared_ptr<arn::core::IModelProvider>(mock);
        };
    }
};

QString state_of(arnday::EngineBridge& b, int row) {
    return b.messages()->data(b.messages()->index(row), arnday::ChatMessageModel::StateRole).toString();
}
QString text_of(arnday::EngineBridge& b, int row) {
    return b.messages()->data(b.messages()->index(row), arnday::ChatMessageModel::TextRole).toString();
}

struct Fixture {
    std::filesystem::path settings = make_temp_settings();
    std::shared_ptr<MemorySecretStore> store = std::make_shared<MemorySecretStore>();
    MockFactory factory;
    std::unique_ptr<arnday::EngineBridge> bridge;

    explicit Fixture(std::vector<MockConfig> configs) {
        factory.configs = std::move(configs);
        bridge = std::make_unique<arnday::EngineBridge>(store, settings, factory.fn());
        check(bridge->startWithConfiguredProvider(), "bridge start");
        check(wait_until([&] { return bridge->ready(); }), "first engine not ready");
    }
    ~Fixture() {
        bridge->shutdownEngine();
        bridge.reset();
        std::error_code ec;
        std::filesystem::remove_all(settings.parent_path(), ec);
    }
    void ask(const QString& text) {
        bridge->sendPrompt(text);
        check(wait_until([&] { return !bridge->busy(); }), "turn did not finish: " + text.toStdString());
    }
};

// --------------------------------------------------------------------- B1
void test_b1_model_change_keeps_conversation() {
    MockConfig first;
    first.script = {reply("Paris.")};
    Fixture f({first, MockConfig{}});
    f.ask("Capital of France?");
    check(f.bridge->messages()->rowCount() == 2, "two rows after the first turn");

    f.bridge->setSelectedModel("mock-default"); // replaces the engine
    check(wait_until([&] { return f.bridge->ready(); }), "engine after model change not ready");
    check(f.factory.created.size() == 2, "a new engine/provider was built");
    check(f.bridge->carriedMessagesForTests() == 0, "carried conversation consumed by the new engine");
    check(f.bridge->messages()->rowCount() == 2 && state_of(*f.bridge, 0) == "complete",
          "the visible history is unchanged");

    f.ask("And Germany?");
    const auto seen = f.factory.created[1]->last_request_messages();
    check(seen.size() == 3, "new model must receive 3 messages, got " + std::to_string(seen.size()));
    check(seen[0].text == "Capital of France?" && seen[1].text == "Paris.",
          "new model must see the previous turn");
}

void test_b1_change_during_generation() {
    MockConfig first;
    first.gate_each_turn = true;
    first.script = {reply("First answer.")};
    Fixture f({first, MockConfig{}});
    f.factory.created[0]->release_next_turn();
    f.ask("kept question");
    f.bridge->sendPrompt("interrupted question"); // blocks inside the model
    check(f.bridge->busy(), "second turn is busy");
    f.bridge->setSelectedModel("mock-default");    // change while generating
    check(!f.bridge->busy(), "composer unlocked after the interrupted turn");
    check(state_of(*f.bridge, 2) == "excluded", "interrupted question is marked outside the context, got "
          + state_of(*f.bridge, 2).toStdString());
    check(state_of(*f.bridge, 3) == "failed", "interrupted answer is marked failed");
    check(state_of(*f.bridge, 0) == "complete" && state_of(*f.bridge, 1) == "complete", "earlier turn intact");
    check(wait_until([&] { return f.bridge->ready(); }), "new engine ready");

    f.ask("third question");
    const auto seen = f.factory.created[1]->last_request_messages();
    check(seen.size() == 3, "new model sees kept turn + new question, got " + std::to_string(seen.size()));
    for (const auto& m : seen) check(m.text != "interrupted question", "interrupted turn must not be in context");
}

void test_b1_missing_key_detour_keeps_conversation() {
    MockConfig first;
    first.script = {reply("Answer one.")};
    Fixture f({first, MockConfig{}});
    f.ask("question one");

    f.bridge->setSelectedProvider("gemini"); // no key stored: no engine at all
    check(!f.bridge->engineAvailableForTests(), "no engine without a key");
    check(f.bridge->carriedMessagesForTests() == 2, "conversation kept while no engine exists");
    check(f.bridge->messages()->rowCount() == 2, "history still visible");

    f.bridge->setSelectedProvider("mock");
    check(wait_until([&] { return f.bridge->ready(); }), "back on mock");
    check(f.bridge->carriedMessagesForTests() == 0, "conversation restored into the new engine");
    f.ask("question two");
    const auto seen = f.factory.created.back()->last_request_messages();
    check(seen.size() == 3 && seen[0].text == "question one", "restored after the detour");
}

void test_b1_new_chat_does_not_resurrect_old_conversation() {
    MockConfig first;
    first.script = {reply("old answer")};
    Fixture f({first, MockConfig{}, MockConfig{}});
    f.ask("old question");
    f.bridge->resetConversation();
    check(f.bridge->messages()->rowCount() == 0, "chat cleared");
    f.bridge->setSelectedModel("mock-default");
    check(wait_until([&] { return f.bridge->ready(); }), "ready after change");
    f.ask("fresh question");
    const auto seen = f.factory.created.back()->last_request_messages();
    check(seen.size() == 1 && seen[0].text == "fresh question", "New chat must not bring the old one back");
}

// --------------------------------------------------------------------- B6 / B7
void test_b6_ui_error_does_not_touch_active_turn() {
    MockConfig gated;
    gated.gate_each_turn = true;
    gated.script = {reply("Streaming answer.")};
    Fixture f({gated});
    f.bridge->sendPrompt("long question");
    check(f.bridge->busy(), "busy during the turn");

    f.bridge->setSelectedProvider("not-a-provider");    // UI-side error #1
    f.bridge->saveApiKeyFor("mock", "irrelevant");      // UI-side error #2
    QCoreApplication::processEvents();
    check(!f.bridge->lastError().isEmpty(), "the UI error is shown");
    check(f.bridge->lastErrorCode().isEmpty(), "UI-side errors carry no engine error code");
    check(f.bridge->busy(), "a UI error must not end the active turn");
    check(state_of(*f.bridge, 1) == "streaming", "the answer is still streaming, got "
          + state_of(*f.bridge, 1).toStdString());

    f.factory.created[0]->release_next_turn();
    check(wait_until([&] { return !f.bridge->busy(); }), "turn finished normally");
    check(state_of(*f.bridge, 1) == "complete" && text_of(*f.bridge, 1) == "Streaming answer.",
          "the answer completed normally after UI errors");
    check(state_of(*f.bridge, 0) == "complete", "the question stays in context");
}

void test_b6_b7_engine_error_typed_and_turn_ends_on_done() {
    MockConfig failing;
    MockTurnStep fail;
    fail.kind = MockTurnStep::Kind::Fail;
    fail.fail_code = arn::core::ErrorCode::rate_limited;
    fail.fail_http_status = 429;
    fail.text = "slow down";
    failing.script = {fail, reply("Recovered.")};
    Fixture f({failing});
    f.ask("first");
    check(f.bridge->lastErrorCode() == "rate_limited", "typed code reaches the UI, got "
          + f.bridge->lastErrorCode().toStdString());
    check(f.bridge->lastError().contains("Too many requests"), "friendly text for the code");
    check(state_of(*f.bridge, 1) == "failed", "failed answer marked failed");
    check(state_of(*f.bridge, 0) == "excluded", "a failed turn's question is outside the context");
    f.ask("second");
    check(state_of(*f.bridge, 3) == "complete", "the next turn works");
    check(f.bridge->activeTurnForTests() == 0, "no turn left active");
}

// --------------------------------------------------------------------- B3
void test_b3_card_lifecycle() {
    MockConfig cfg;
    MockTurnStep call;
    call.kind = MockTurnStep::Kind::CallTool;
    call.tool_name = "memory_note";
    call.tool_id = "call-1";
    call.tool_arguments = {{"note", "x"}};
    MockTurnStep call2 = call;
    call2.tool_id = "call-2";
    cfg.script = {call, call2, reply("Saved.")};
    Fixture f({cfg});

    // Stop while the card is shown: the card goes away with the turn.
    f.bridge->sendPrompt("note x");
    check(wait_until([&] { return f.bridge->confirmationPending(); }), "card shown");
    const QString stale = f.bridge->pendingConfirmationTokenForTests();
    f.bridge->cancel();
    check(wait_until([&] { return !f.bridge->busy(); }, 1s), "Stop during confirmation ended the turn within 1 s");
    check(!f.bridge->confirmationPending(), "card removed after cancellation");

    // Next turn: approve through the card.
    f.bridge->sendPrompt("note y");
    check(wait_until([&] { return f.bridge->confirmationPending(); }), "second card shown");
    check(f.bridge->pendingConfirmationTokenForTests() != stale, "a new token for a new confirmation");
    f.bridge->answerConfirmation(true);
    check(!f.bridge->confirmationPending(), "card removed on answer");
    check(wait_until([&] { return !f.bridge->busy(); }), "turn completed");
    check(state_of(*f.bridge, 3) == "complete", "approved turn completed");
    // Clicking again (stale card) does nothing.
    f.bridge->answerConfirmation(true);
    check(!f.bridge->busy() && !f.bridge->confirmationPending(), "stale click is a no-op");
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        {"B1 model change keeps conversation", test_b1_model_change_keeps_conversation},
        {"B1 change during generation", test_b1_change_during_generation},
        {"B1 missing-key detour keeps conversation", test_b1_missing_key_detour_keeps_conversation},
        {"B1 New chat does not resurrect", test_b1_new_chat_does_not_resurrect_old_conversation},
        {"B6 UI error does not touch active turn", test_b6_ui_error_does_not_touch_active_turn},
        {"B6/B7 engine error typed, turn ends on Done", test_b6_b7_engine_error_typed_and_turn_ends_on_done},
        {"B3 confirmation card lifecycle", test_b3_card_lifecycle},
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
    std::cout << (failed ? "Bridge M1 tests FAILED\n" : "Bridge M1 tests passed\n");
    return failed ? 1 : 0;
}
