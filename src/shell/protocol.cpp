// SPDX-License-Identifier: MIT
//
// protocol.cpp — ShellBridge v1 validation and serialization (see header).
//
// Rejection codes (stable):
//   too_large, too_deep, malformed_json, not_an_object, bad_envelope,
//   unsupported_version, bad_message_id, unknown_type, invalid_payload,
//   invalid_api_key (M3)
//
// secrets.set_api_key (M3): the key is moved out of the parsed document into
// a SecretText and every string buffer of the document that held it is wiped,
// on success AND on every rejection path. No rejection message ever contains
// a payload value. Known residue outside our reach: nlohmann's lexer frees its
// internal token buffer without wiping it (heap memory of this process only;
// never persisted, logged or sent).

#include "arnday/shell/protocol.hpp"

#include <algorithm>
#include <initializer_list>

namespace arnday::shell {

namespace {

using json = nlohmann::json;

std::unexpected<Rejection> reject(std::string code, std::string message,
                                  std::string message_id = {}, std::string type = {}) {
    return std::unexpected<Rejection>(Rejection{std::move(code), std::move(message),
                                                std::move(message_id), std::move(type)});
}

/// The object has exactly the allowed keys (each at most once by JSON object
/// semantics) and contains every required one.
bool keys_exactly(const json& obj, std::initializer_list<std::string_view> required,
                  std::initializer_list<std::string_view> optional, std::string& why) {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        const std::string& k = it.key();
        const bool known = std::find(required.begin(), required.end(), k) != required.end()
                        || std::find(optional.begin(), optional.end(), k) != optional.end();
        if (!known) {
            why = "unknown field '" + k.substr(0, 32) + "'";
            return false;
        }
    }
    for (auto r : required) {
        if (!obj.contains(std::string(r))) {
            why = "missing field '" + std::string(r) + "'";
            return false;
        }
    }
    return true;
}

bool positive_safe_integer(const json& v, std::uint64_t& out) {
    if (v.is_number_unsigned()) {
        out = v.get<std::uint64_t>();
    } else if (v.is_number_integer()) {
        const auto s = v.get<std::int64_t>();
        if (s <= 0) return false;
        out = static_cast<std::uint64_t>(s);
    } else {
        return false; // floats (1.5, 1e3) and everything else
    }
    return out > 0 && out <= kMaxSafeInteger;
}

bool bounded_string(const json& v, std::size_t max_bytes, std::string& out) {
    if (!v.is_string()) return false;
    const auto& s = v.get_ref<const std::string&>();
    if (s.size() > max_bytes) return false;
    out = s;
    return true;
}

/// Provider ids ("mock", "openrouter", ...): lower-case letters, digits, '-', '_'.
bool provider_chars(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || c == '-' || c == '_';
    });
}

/// Model ids ("meta-llama/llama-3.1-8b-instruct:free", "qwen2.5:3b"): printable,
/// no spaces, quotes, backslashes or control characters.
bool identifier_chars(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')
            || c == '-' || c == '_' || c == '.' || c == ':' || c == '/' || c == '@' || c == '+';
    });
}

/// API keys: printable ASCII, no spaces/quotes/backslashes/control characters.
bool api_key_chars(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u > 0x20 && u < 0x7F && c != '"' && c != '\\';
    });
}

} // namespace

void secure_scrub(std::string& s) noexcept {
    // resize() to the capacity is well-defined and never reallocates, so the
    // loop reaches every byte the string owns (SSO buffer or heap block).
    s.resize(s.capacity());
    volatile char* p = s.data();
    for (std::size_t i = 0; i < s.size(); ++i) p[i] = '\0';
    s.clear();
}

SecretText::SecretText(std::string&& s) noexcept : value_(std::move(s)) {
    secure_scrub(s);   // a short (SSO) source keeps its bytes after a move
}

SecretText::SecretText(SecretText&& other) noexcept : value_(std::move(other.value_)) {
    secure_scrub(other.value_);
}

SecretText& SecretText::operator=(SecretText&& other) noexcept {
    if (this != &other) {
        secure_scrub(value_);
        value_ = std::move(other.value_);
        secure_scrub(other.value_);
    }
    return *this;
}

SecretText::~SecretText() {
    secure_scrub(value_);
}

bool valid_message_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')
            || c == '-' || c == '_' || c == '.' || c == ':';
    });
}

std::size_t json_depth(std::string_view text) noexcept {
    std::size_t depth = 0;
    std::size_t max_depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : text) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth) max_depth = depth;
            if (max_depth > kMaxJsonDepth) return kMaxJsonDepth + 1;
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
        }
    }
    return max_depth;
}

std::expected<Command, Rejection> parse_command(std::string_view text, const ParseOptions& options) {
    if (text.size() > kMaxInboundBytes) {
        return reject("too_large", "message exceeds " + std::to_string(kMaxInboundBytes) + " bytes");
    }
    if (json_depth(text) > kMaxJsonDepth) {
        return reject("too_deep", "JSON nesting deeper than " + std::to_string(kMaxJsonDepth));
    }
    // No exceptions: a malformed document (or invalid UTF-8) is "discarded".
    json doc = json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false);
    // Whatever happens below, a credential in this document is wiped when the
    // function returns (it is moved out first when the command is accepted).
    struct DocScrubber {
        json& d;
        ~DocScrubber() {
            if (!d.is_object()) return;
            auto p = d.find("payload");
            if (p == d.end() || !p->is_object()) return;
            auto k = p->find("api_key");
            if (k != p->end() && k->is_string()) secure_scrub(k->get_ref<std::string&>());
        }
    } scrubber{doc};
    if (doc.is_discarded()) return reject("malformed_json", "not valid JSON");
    if (!doc.is_object()) return reject("not_an_object", "a message must be a JSON object");

    std::string why;
    if (!keys_exactly(doc, {"protocol_version", "message_id", "type", "payload"}, {}, why)) {
        return reject("bad_envelope", why);
    }
    const json& id_v = doc["message_id"];
    if (!id_v.is_string() || !valid_message_id(id_v.get_ref<const std::string&>())) {
        return reject("bad_message_id", "message_id must match [A-Za-z0-9_.:-]{1,64}");
    }
    const std::string message_id = id_v.get<std::string>();

    const json& ver = doc["protocol_version"];
    if (!ver.is_number_integer() || ver.get<std::int64_t>() != kProtocolVersion) {
        return reject("unsupported_version",
                      "protocol_version must be " + std::to_string(kProtocolVersion), message_id);
    }
    const json& type_v = doc["type"];
    if (!type_v.is_string() || type_v.get_ref<const std::string&>().size() > 64) {
        return reject("bad_envelope", "type must be a short string", message_id);
    }
    const std::string type = type_v.get<std::string>();
    json& p = doc["payload"];
    if (!p.is_object()) return reject("bad_envelope", "payload must be an object", message_id, type);

    auto invalid = [&](std::string msg) { return reject("invalid_payload", std::move(msg), message_id, type); };
    Command cmd{message_id, type, AppReady{}};

    if (type == "app.ready" || type == "conversation.new" || type == "settings.get"
        || type == "conversation.sync") {
        if (!keys_exactly(p, {}, {}, why)) return invalid(why);
        if (type == "conversation.new") cmd.payload = ConversationNew{};
        else if (type == "settings.get") cmd.payload = SettingsGet{};
        else if (type == "conversation.sync") cmd.payload = ConversationSync{};
        return cmd;
    }
    if (type == "secrets.set_api_key" || type == "secrets.clear_api_key") {
        const bool set = type == "secrets.set_api_key";
        if (set ? !keys_exactly(p, {"provider", "api_key"}, {}, why)
                : !keys_exactly(p, {"provider"}, {}, why)) return invalid(why);
        std::string provider;
        if (!bounded_string(p["provider"], 32, provider) || provider.empty() || !provider_chars(provider)) {
            return invalid("provider must be a provider id");
        }
        if (!set) {
            cmd.payload = SecretsClearApiKey{std::move(provider)};
            return cmd;
        }
        json& k = p["api_key"];
        if (!k.is_string()) return invalid("api_key must be a string");
        std::string& key = k.get_ref<std::string&>();
        if (key.empty() || key.size() > kMaxApiKeyBytes || !api_key_chars(key)) {
            // Never echo the value; only say what is wrong with it.
            return reject("invalid_api_key",
                          key.empty() ? std::string("the API key is empty")
                                      : "an API key is 1-" + std::to_string(kMaxApiKeyBytes)
                                        + " printable ASCII characters without spaces",
                          message_id, type);
        }
        cmd.payload = SecretsSetApiKey{std::move(provider), SecretText(std::move(key))};
        return cmd;
    }
    if (type == "assistant.submit") {
        if (!keys_exactly(p, {"text"}, {}, why)) return invalid(why);
        AssistantSubmit s;
        if (!bounded_string(p["text"], kMaxPromptBytes, s.text)) {
            return invalid("text must be a string of at most " + std::to_string(kMaxPromptBytes) + " bytes");
        }
        if (s.text.find_first_not_of(" \t\r\n") == std::string::npos) return invalid("text is empty");
        cmd.payload = std::move(s);
        return cmd;
    }
    if (type == "assistant.cancel") {
        if (!keys_exactly(p, {}, {"turn_id"}, why)) return invalid(why);
        AssistantCancel c;
        if (p.contains("turn_id")) {
            std::uint64_t t = 0;
            if (!positive_safe_integer(p["turn_id"], t)) return invalid("turn_id must be a positive integer");
            c.turn_id = t;
        }
        cmd.payload = c;
        return cmd;
    }
    if (type == "confirmation.respond") {
        if (!keys_exactly(p, {"confirmation_id", "turn_id", "approved"}, {}, why)) return invalid(why);
        ConfirmationRespond r;
        if (!bounded_string(p["confirmation_id"], 128, r.confirmation_id) || r.confirmation_id.empty()) {
            return invalid("confirmation_id must be a non-empty string");
        }
        if (!positive_safe_integer(p["turn_id"], r.turn_id)) return invalid("turn_id must be a positive integer");
        if (!p["approved"].is_boolean()) return invalid("approved must be a boolean");
        r.approved = p["approved"].get<bool>();
        cmd.payload = std::move(r);
        return cmd;
    }
    if (type == "settings.update") {
        if (!keys_exactly(p, {}, {"selected_provider", "selected_model"}, why)) return invalid(why);
        if (p.empty()) return invalid("nothing to update");
        SettingsUpdate u;
        if (p.contains("selected_provider")) {
            std::string v;
            if (!bounded_string(p["selected_provider"], 32, v) || v.empty() || !provider_chars(v)) {
                return invalid("selected_provider must be a provider id");
            }
            u.selected_provider = std::move(v);
        }
        if (p.contains("selected_model")) {
            std::string v;
            if (!bounded_string(p["selected_model"], 200, v) || !identifier_chars(v)) {
                return invalid("selected_model must be a model id (or empty for the provider default)");
            }
            u.selected_model = std::move(v);
        }
        cmd.payload = std::move(u);
        return cmd;
    }
    if (type == "selftest.report" && options.allow_test_messages) {
        if (!keys_exactly(p, {"ok", "summary"}, {"details"}, why)) return invalid(why);
        SelftestReport r;
        if (!p["ok"].is_boolean()) return invalid("ok must be a boolean");
        r.ok = p["ok"].get<bool>();
        if (!bounded_string(p["summary"], 4096, r.summary)) return invalid("summary must be a string");
        if (p.contains("details")) r.details = p["details"];
        cmd.payload = std::move(r);
        return cmd;
    }
    return reject("unknown_type", "unknown command type", message_id, type.substr(0, 64));
}

std::string make_event(std::string_view type, nlohmann::json payload, std::string_view message_id,
                       std::optional<std::string_view> in_reply_to, std::uint64_t seq) {
    json msg = {
        {"protocol_version", kProtocolVersion},
        {"message_id", std::string(message_id)},
        {"type", std::string(type)},
        {"payload", std::move(payload)},
    };
    if (in_reply_to) msg["in_reply_to"] = std::string(*in_reply_to);
    if (seq != 0) msg["seq"] = seq;
    // Replace invalid UTF-8 (e.g. a provider error message) instead of throwing.
    return msg.dump(-1, ' ', false, json::error_handler_t::replace);
}

} // namespace arnday::shell
