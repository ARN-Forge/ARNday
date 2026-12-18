// SPDX-License-Identifier: MIT
//
// protocol.hpp — ShellBridge v1: the JSON protocol between the ARNday C++
// backend and the TypeScript frontend (M2).
//
// Every message, in both directions, is one JSON object with exactly these
// envelope fields:
//
//   {
//     "protocol_version": 1,
//     "message_id": "f-17",            // [A-Za-z0-9_.:-]{1,64}, unique per sender
//     "type": "assistant.submit",      // namespaced, from the allow-lists below
//     "payload": { ... }               // object, schema depends on `type`
//   }
//
// Backend -> frontend messages may add "in_reply_to": "<frontend message_id>"
// to name the command they answer, and always carry "seq" (M3, additive): a
// per-process counter that grows by exactly 1 for every message the backend
// actually posts to the page. The page uses it to detect a lost or dropped
// message and then re-synchronises with "conversation.sync". Turn-scoped
// payloads carry "turn_id".
//
// Commands (frontend -> backend) and events (backend -> frontend) are
// separate vocabularies: the backend never accepts an event type as a
// command and vice versa. Commands are DATA: none of them names a file, a
// URL, a script, a native function or a credential.
//
// Validation (parse_command) is a strict allow-list:
//   * size limit (kMaxInboundBytes) and nesting-depth limit checked BEFORE
//     parsing; malformed JSON and invalid UTF-8 are rejected without throwing;
//   * envelope: exactly the four fields, right types, protocol_version == 1,
//     message_id syntax;
//   * payload: exactly the fields of the command's schema, right types and
//     bounds; unknown fields are rejected, not ignored.
// Semantic checks (is there a turn, is this the pending confirmation, is the
// engine ready, duplicate message ids, allowed origin) happen in ShellBridge.

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <nlohmann/json.hpp>

namespace arnday::shell {

inline constexpr int kProtocolVersion = 1;
/// Largest accepted inbound message (UTF-8 bytes of the JSON text).
inline constexpr std::size_t kMaxInboundBytes = 64 * 1024;
/// Largest accepted prompt text (UTF-8 bytes).
inline constexpr std::size_t kMaxPromptBytes = 32 * 1024;
/// Deepest accepted JSON nesting (objects + arrays).
inline constexpr std::size_t kMaxJsonDepth = 8;
/// Largest JavaScript-safe integer; turn ids never exceed it.
inline constexpr std::uint64_t kMaxSafeInteger = (1ULL << 53) - 1;
/// Largest accepted API key (bytes). Keys are printable ASCII without spaces.
inline constexpr std::size_t kMaxApiKeyBytes = 1024;

/// Overwrites the whole buffer of `s` (up to its capacity) with zeros, then
/// empties it. Unlike clear_secret_value() it also wipes the bytes a moved-from
/// or shrunk string still owns. Never optimised away (volatile writes).
void secure_scrub(std::string& s) noexcept;

/// A credential in transit (secrets.set_api_key). Move-only; the buffer is
/// wiped on destruction and when moved from, so no copy outlives the command.
class SecretText {
public:
    SecretText() = default;
    /// Takes over `s` and wipes whatever `s` still holds afterwards.
    explicit SecretText(std::string&& s) noexcept;
    SecretText(SecretText&& other) noexcept;
    SecretText& operator=(SecretText&& other) noexcept;
    SecretText(const SecretText&) = delete;
    SecretText& operator=(const SecretText&) = delete;
    ~SecretText();

    [[nodiscard]] std::string_view view() const noexcept { return value_; }
    [[nodiscard]] std::size_t size() const noexcept { return value_.size(); }
    [[nodiscard]] bool empty() const noexcept { return value_.empty(); }
    void wipe() noexcept { secure_scrub(value_); }

private:
    std::string value_;
};

// ---------------------------------------------------------------- commands
struct AppReady {};
struct AssistantSubmit { std::string text; };
struct AssistantCancel { std::optional<std::uint64_t> turn_id; };
struct ConfirmationRespond {
    std::string confirmation_id;
    std::uint64_t turn_id{0};
    bool approved{false};
};
struct ConversationNew {};
struct SettingsGet {};
struct SettingsUpdate {
    std::optional<std::string> selected_provider;
    std::optional<std::string> selected_model;
};
/// M3: ask for a fresh conversation.snapshot (after a detected seq gap).
struct ConversationSync {};
/// M3: store an API key for a provider in the OS secret store. The key goes
/// straight to ISecretStore; it is never echoed, logged or stored elsewhere.
struct SecretsSetApiKey {
    std::string provider;
    SecretText api_key;
};
/// M3: delete a provider's stored API key.
struct SecretsClearApiKey { std::string provider; };
/// Only accepted when ParseOptions::allow_test_messages (the e2e test host).
struct SelftestReport {
    bool ok{false};
    std::string summary;
    nlohmann::json details;
};

using CommandPayload = std::variant<AppReady, AssistantSubmit, AssistantCancel, ConfirmationRespond,
                                    ConversationNew, SettingsGet, SettingsUpdate, SelftestReport,
                                    ConversationSync, SecretsSetApiKey, SecretsClearApiKey>;

struct Command {
    std::string message_id;
    std::string type;
    CommandPayload payload;
};

/// Why an inbound message was refused. `code` is stable (see rejection codes
/// in protocol.cpp); `message_id` / `type` are filled when they could be read.
struct Rejection {
    std::string code;
    std::string message;
    std::string message_id;
    std::string type;
};

struct ParseOptions {
    bool allow_test_messages{false};
};

/// Validates one inbound message. Never throws (except std::bad_alloc).
[[nodiscard]] std::expected<Command, Rejection> parse_command(std::string_view json_utf8,
                                                              const ParseOptions& options = {});

/// True when `id` is a syntactically valid message id.
[[nodiscard]] bool valid_message_id(std::string_view id) noexcept;

/// Maximum nesting depth of a JSON text (strings and escapes respected).
/// Returns kMaxJsonDepth + 1 as soon as the limit is exceeded.
[[nodiscard]] std::size_t json_depth(std::string_view text) noexcept;

// ------------------------------------------------------------------ events
/// The complete list of backend -> frontend message types.
inline constexpr std::string_view kEventTypes[] = {
    "app.initialized", "engine.status", "command.result",
    "assistant.started", "assistant.progress", "assistant.message_delta",
    "assistant.message_completed", "assistant.error", "assistant.done",
    "tool.started", "tool.finished",
    "confirmation.requested", "confirmation.resolved",
    "conversation.updated", "settings.updated",
    "conversation.snapshot", "conversation.notice",   // M3
};

/// The complete list of frontend -> backend command types (test type excluded).
inline constexpr std::string_view kCommandTypes[] = {
    "app.ready", "assistant.submit", "assistant.cancel", "confirmation.respond",
    "conversation.new", "settings.get", "settings.update",
    "conversation.sync", "secrets.set_api_key", "secrets.clear_api_key",   // M3
};

/// Serializes one backend -> frontend message. `seq` 0 = no seq field.
[[nodiscard]] std::string make_event(std::string_view type, nlohmann::json payload,
                                     std::string_view message_id,
                                     std::optional<std::string_view> in_reply_to = std::nullopt,
                                     std::uint64_t seq = 0);

} // namespace arnday::shell
