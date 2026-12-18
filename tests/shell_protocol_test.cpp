// SPDX-License-Identifier: MIT
//
// tests/shell_protocol_test.cpp — ShellBridge v1 protocol validation (M2):
// serialization, version, unknown types, missing/extra fields, wrong types,
// size and depth limits, malformed JSON / invalid UTF-8, message-id syntax.
// M3: conversation.sync, secrets.set_api_key / secrets.clear_api_key (key
// validation that never echoes the value, move-only wiped SecretText), seq.

#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "arnday/shell/protocol.hpp"

using namespace arnday::shell;
using json = nlohmann::json;

namespace {

int g_checks = 0;
void check(bool cond, const std::string& msg) {
    ++g_checks;
    if (!cond) throw std::runtime_error(msg);
}

std::string msg(std::string_view type, json payload, std::string_view id = "f-1", json version = 1) {
    return json{{"protocol_version", version}, {"message_id", std::string(id)},
                {"type", std::string(type)}, {"payload", std::move(payload)}}.dump();
}

void expect_code(const std::string& text, const std::string& code, const std::string& what,
                 const ParseOptions& po = {}) {
    auto r = parse_command(text, po);
    check(!r.has_value(), what + ": expected rejection '" + code + "', got acceptance");
    check(r.error().code == code, what + ": expected '" + code + "', got '" + r.error().code + "'");
}

void test_valid_commands() {
    auto ready = parse_command(msg("app.ready", json::object()));
    check(ready && std::holds_alternative<AppReady>(ready->payload) && ready->message_id == "f-1", "app.ready");

    auto submit = parse_command(msg("assistant.submit", {{"text", "Привіт, ARNday"}}));
    check(submit && std::get<AssistantSubmit>(submit->payload).text == "Привіт, ARNday", "submit with UTF-8");

    auto cancel = parse_command(msg("assistant.cancel", json::object()));
    check(cancel && !std::get<AssistantCancel>(cancel->payload).turn_id, "cancel without turn");
    auto cancel2 = parse_command(msg("assistant.cancel", {{"turn_id", 7}}));
    check(cancel2 && std::get<AssistantCancel>(cancel2->payload).turn_id == 7u, "cancel with turn");

    auto conf = parse_command(msg("confirmation.respond", {{"confirmation_id", "confirm-1"}, {"turn_id", 3}, {"approved", true}}));
    check(conf && std::get<ConfirmationRespond>(conf->payload).approved, "confirmation.respond");

    check(parse_command(msg("conversation.new", json::object())).has_value(), "conversation.new");
    check(parse_command(msg("settings.get", json::object())).has_value(), "settings.get");
    auto upd = parse_command(msg("settings.update", {{"selected_provider", "openrouter"},
                                                     {"selected_model", "meta-llama/llama-3.1-8b-instruct:free"}}));
    check(upd && std::get<SettingsUpdate>(upd->payload).selected_model.has_value(), "settings.update");
    auto upd2 = parse_command(msg("settings.update", {{"selected_model", ""}}));
    check(upd2.has_value(), "empty model = provider default");
}

void test_version_and_envelope() {
    expect_code(msg("app.ready", json::object(), "f-1", 2), "unsupported_version", "version 2");
    expect_code(msg("app.ready", json::object(), "f-1", 0), "unsupported_version", "version 0");
    expect_code(msg("app.ready", json::object(), "f-1", "1"), "unsupported_version", "version as string");
    expect_code(msg("app.ready", json::object(), "f-1", 1.0), "unsupported_version", "version as float");
    expect_code(json{{"message_id", "a"}, {"type", "app.ready"}, {"payload", json::object()}}.dump(),
                "bad_envelope", "missing protocol_version");
    expect_code(json{{"protocol_version", 1}, {"message_id", "a"}, {"type", "app.ready"}}.dump(),
                "bad_envelope", "missing payload");
    expect_code(json{{"protocol_version", 1}, {"message_id", "a"}, {"type", "app.ready"},
                     {"payload", json::object()}, {"eval", "x"}}.dump(), "bad_envelope", "extra envelope field");
    expect_code(msg("app.ready", json::array()), "bad_envelope", "payload array");
    expect_code(msg("app.ready", "x"), "bad_envelope", "payload string");
    expect_code(json{{"protocol_version", 1}, {"message_id", "a"}, {"type", 5}, {"payload", json::object()}}.dump(),
                "bad_envelope", "numeric type");
}

void test_message_ids() {
    expect_code(msg("app.ready", json::object(), ""), "bad_message_id", "empty id");
    expect_code(msg("app.ready", json::object(), std::string(65, 'a')), "bad_message_id", "65-char id");
    expect_code(msg("app.ready", json::object(), "a b"), "bad_message_id", "space in id");
    expect_code(msg("app.ready", json::object(), "<script>"), "bad_message_id", "markup in id");
    expect_code(json{{"protocol_version", 1}, {"message_id", 5}, {"type", "app.ready"},
                     {"payload", json::object()}}.dump(), "bad_message_id", "numeric id");
    check(valid_message_id("f-1.2:3_x"), "allowed punctuation");
}

void test_unknown_types() {
    for (const char* t : {"eval", "shell.exec", "fs.read", "assistant.message_delta", "app.initialized",
                          "settings.set_api_key", "selftest.report", "ASSISTANT.SUBMIT", ""}) {
        expect_code(msg(t, json::object()), "unknown_type", std::string("type '") + t + "'");
    }
    // The test-only command is accepted only when explicitly enabled.
    ParseOptions po;
    po.allow_test_messages = true;
    check(parse_command(msg("selftest.report", {{"ok", true}, {"summary", "s"}}), po).has_value(),
          "selftest.report with allow_test_messages");
    // Event types are never commands.
    for (auto t : kEventTypes) expect_code(msg(t, json::object()), "unknown_type", "event as command");
}

void test_missing_and_invalid_fields() {
    expect_code(msg("assistant.submit", json::object()), "invalid_payload", "submit without text");
    expect_code(msg("assistant.submit", {{"text", 5}}), "invalid_payload", "text number");
    expect_code(msg("assistant.submit", {{"text", "   \n"}}), "invalid_payload", "whitespace text");
    expect_code(msg("assistant.submit", {{"text", "hi"}, {"model", "x"}}), "invalid_payload", "extra field");
    expect_code(msg("assistant.submit", {{"text", std::string(kMaxPromptBytes + 1, 'a')}}), "invalid_payload",
                "prompt too long");
    expect_code(msg("app.ready", {{"x", 1}}), "invalid_payload", "app.ready with field");
    expect_code(msg("assistant.cancel", {{"turn_id", 0}}), "invalid_payload", "turn 0");
    expect_code(msg("assistant.cancel", {{"turn_id", -1}}), "invalid_payload", "negative turn");
    expect_code(msg("assistant.cancel", {{"turn_id", 1.5}}), "invalid_payload", "fractional turn");
    expect_code(msg("assistant.cancel", {{"turn_id", "1"}}), "invalid_payload", "string turn");
    expect_code(msg("assistant.cancel", {{"turn_id", 9007199254740992ULL}}), "invalid_payload", "turn > 2^53-1");
    expect_code(msg("confirmation.respond", {{"confirmation_id", "c"}, {"turn_id", 1}}), "invalid_payload",
                "missing approved");
    expect_code(msg("confirmation.respond", {{"confirmation_id", "c"}, {"turn_id", 1}, {"approved", "yes"}}),
                "invalid_payload", "approved string");
    expect_code(msg("confirmation.respond", {{"confirmation_id", ""}, {"turn_id", 1}, {"approved", true}}),
                "invalid_payload", "empty confirmation id");
    expect_code(msg("settings.update", json::object()), "invalid_payload", "empty update");
    expect_code(msg("settings.update", {{"api_key", "sk-123"}}), "invalid_payload", "api_key not accepted");
    expect_code(msg("settings.update", {{"selected_provider", "../../etc"}}), "invalid_payload",
                "path-like provider");
    expect_code(msg("settings.update", {{"selected_model", "a b"}}), "invalid_payload", "space in model");
    expect_code(msg("settings.update", {{"selected_provider", ""}}), "invalid_payload", "empty provider");
}

void test_size_depth_and_malformed() {
    std::string big = msg("assistant.submit", {{"text", "x"}});
    big.insert(big.size() - 2, std::string(kMaxInboundBytes, ' ')); // valid JSON padding
    expect_code(big, "too_large", "65 KiB message");

    std::string deep = std::string(100, '[') + std::string(100, ']');
    expect_code(deep, "too_deep", "deep array");
    std::string deep_obj = msg("assistant.submit", {{"text", "x"}});
    deep_obj = R"({"protocol_version":1,"message_id":"a","type":"settings.update","payload":{"selected_model":)"
             + std::string(20, '[') + std::string(20, ']') + "}}";
    expect_code(deep_obj, "too_deep", "deep payload value");
    // Brackets inside strings do not count as nesting.
    check(json_depth(R"({"a":"[[[[[[[[[[[[[[[[[[[[[[["})") == 1, "brackets inside strings ignored");
    check(json_depth(R"({"a":"\"[[[[[[[[[[[[[[[["})") == 1, "escaped quote handled");

    for (const char* bad : {"", "{", "{\"protocol_version\":1,", "null", "not json", "{'a':1}", "[1,2]",
                            "\"string\"", "42", "{\"a\":1}}"}) {
        auto r = parse_command(bad);
        check(!r.has_value(), std::string("malformed accepted: ") + bad);
        check(r.error().code == "malformed_json" || r.error().code == "not_an_object",
              std::string("malformed code for: ") + bad + " -> " + r.error().code);
    }
    // Invalid UTF-8 inside a string: rejected, no exception.
    std::string invalid_utf8 = R"({"protocol_version":1,"message_id":"a","type":"assistant.submit","payload":{"text":")";
    invalid_utf8 += "\xff\xfe";
    invalid_utf8 += R"("}})";
    expect_code(invalid_utf8, "malformed_json", "invalid UTF-8");
}

void test_serialization_roundtrip() {
    const std::string out = make_event("assistant.message_delta", {{"turn_id", 3}, {"text", "Привіт"}}, "b-1", "f-9");
    const json j = json::parse(out);
    check(j["protocol_version"] == kProtocolVersion, "version in event");
    check(j["message_id"] == "b-1" && j["type"] == "assistant.message_delta", "id/type in event");
    check(j["in_reply_to"] == "f-9", "in_reply_to");
    check(j["payload"]["turn_id"] == 3 && j["payload"]["text"] == "Привіт", "payload round trip");
    check(!json::parse(make_event("x", json::object(), "b-2")).contains("in_reply_to"), "no in_reply_to by default");
    // Invalid UTF-8 from a provider message is replaced, never throws.
    std::string bad = "ok";
    bad += "\xc3";
    const std::string safe = make_event("assistant.error", {{"message", bad}}, "b-3");
    check(!safe.empty() && json::parse(safe, nullptr, false).is_object(), "invalid UTF-8 replaced");
}

void test_m3_commands() {
    check(std::holds_alternative<ConversationSync>(parse_command(msg("conversation.sync", json::object()))->payload),
          "conversation.sync");
    expect_code(msg("conversation.sync", {{"since", 3}}), "invalid_payload", "sync takes no fields");

    const std::string key = "sk-or-v1-0123456789abcdefABCDEF_-.~!";
    auto set = parse_command(msg("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", key}}));
    check(set.has_value(), "set_api_key accepted");
    auto& sk = std::get<SecretsSetApiKey>(set->payload);
    check(sk.provider == "openrouter" && sk.api_key.view() == key, "provider and exact key");
    SecretText moved = std::move(sk.api_key);
    check(sk.api_key.empty() && moved.view() == key, "moving a SecretText leaves nothing behind");
    moved.wipe();
    check(moved.empty(), "wipe empties it");
    static_assert(!std::is_copy_constructible_v<SecretText>, "a credential is never copied");
    static_assert(!std::is_copy_constructible_v<SecretsSetApiKey>, "the command is move-only");

    // A short key (SSO) is wiped from the source string too.
    std::string shortk = "abc123";
    SecretText s2(std::move(shortk));
    check(shortk.empty() && s2.view() == "abc123", "SSO source handled");

    auto clr = parse_command(msg("secrets.clear_api_key", {{"provider", "gemini"}}));
    check(clr && std::get<SecretsClearApiKey>(clr->payload).provider == "gemini", "clear_api_key");

    // Invalid keys: refused with invalid_api_key, the value never echoed.
    for (const std::string bad : {std::string("has space-in-it-123"), std::string("tab\there"),
                                  std::string("quote\"inside"), std::string("\xd0\x9a\xd0\xbb\xd1\x8e\xd1\x87-key"),
                                  std::string(kMaxApiKeyBytes + 1, 'k'), std::string("")}) {
        auto r = parse_command(msg("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", bad}}));
        check(!r && r.error().code == "invalid_api_key", "bad key refused");
        check(bad.empty() || r.error().message.find(bad.substr(0, 8)) == std::string::npos, "message never echoes the key");
    }
    expect_code(msg("secrets.set_api_key", {{"provider", "openrouter"}}), "invalid_payload", "missing key");
    expect_code(msg("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", 42}}), "invalid_payload", "key type");
    expect_code(msg("secrets.set_api_key", {{"provider", "../x"}, {"api_key", key}}), "invalid_payload", "provider syntax");
    expect_code(msg("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", key}, {"persist", "file"}}),
                "invalid_payload", "unknown field next to a key");
    expect_code(msg("secrets.clear_api_key", {{"provider", "openrouter"}, {"api_key", key}}), "invalid_payload",
                "clear takes no key");
    // A rejected message with a key in it still never mentions the key.
    auto extra = parse_command(msg("secrets.set_api_key", {{"provider", "openrouter"}, {"api_key", key}, {"x", 1}}));
    check(!extra && extra.error().message.find("sk-or") == std::string::npos, "no echo on extra-field rejection");

    // seq on events.
    const json e = json::parse(make_event("assistant.done", {{"turn_id", 1}, {"status", "completed"}}, "b-5", std::nullopt, 5));
    check(e["seq"] == 5, "seq serialized");
    check(!json::parse(make_event("x", json::object(), "b-6")).contains("seq"), "seq 0 omitted");
    bool snapshot_declared = false;
    for (auto t : kEventTypes) snapshot_declared = snapshot_declared || t == "conversation.snapshot";
    check(snapshot_declared, "conversation.snapshot is a declared event");
    int m3_commands = 0;
    for (auto t : kCommandTypes) m3_commands += t == "conversation.sync" || t == "secrets.set_api_key" || t == "secrets.clear_api_key";
    check(m3_commands == 3, "M3 commands declared");
}

} // namespace

int main() {
    try {
        test_valid_commands();
        test_version_and_envelope();
        test_message_ids();
        test_unknown_types();
        test_missing_and_invalid_fields();
        test_size_depth_and_malformed();
        test_serialization_roundtrip();
        test_m3_commands();
        std::cout << "Shell protocol tests passed (" << g_checks << " checks).\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Shell protocol test failed: " << ex.what() << '\n';
        return 1;
    }
}
