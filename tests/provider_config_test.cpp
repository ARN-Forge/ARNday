// SPDX-License-Identifier: MIT
//
// tests/provider_config_test.cpp — Slice 4 provider configuration tests.
//
// Verifies the central mapping layer (ARNday ProviderId <-> string,
// ARNday ProviderId <-> ARN Core ProviderType, ARNday ProviderId ->
// requires API key) and that the mock provider is the only ARNday
// provider that does NOT require a secret.

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "arnday/platform_services.hpp"
#include "arnday/provider_kind.hpp"
#include "arnday/secret_store.hpp"

namespace arnday_provider_test {

using arnday::ProviderId;
using arnday::provider_id_from_string;
using arnday::provider_id_to_string;
using arnday::provider_requires_api_key;
using arnday::secret_id_for;
using arnday::selectable_providers;
using arnday::to_core_provider_type;

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

void test_provider_id_round_trip() {
    for (auto pid : selectable_providers()) {
        const std::string s{provider_id_to_string(pid)};
        check(!s.empty(), "provider_id_to_string must not be empty");
        const ProviderId back = provider_id_from_string(s);
        check(back == pid, "round-trip mismatch");
    }
}

void test_unknown_provider_defaults_to_mock() {
    check(provider_id_from_string("") == ProviderId::mock,
          "empty string defaults to mock");
    check(provider_id_from_string("garbage") == ProviderId::mock,
          "unknown name defaults to mock");
}

void test_to_core_provider_type() {
    // Mock maps to `custom` so the ARN Core enum never thinks we are a
    // built-in network-backed provider. Production IDs map 1:1.
    check(to_core_provider_type(ProviderId::mock) ==
              arn::core::ProviderType::custom,
          "mock -> custom");
    check(to_core_provider_type(ProviderId::gemini) ==
              arn::core::ProviderType::gemini,
          "gemini -> gemini");
    check(to_core_provider_type(ProviderId::deepseek) ==
              arn::core::ProviderType::deepseek,
          "deepseek -> deepseek");
    check(to_core_provider_type(ProviderId::openrouter) ==
              arn::core::ProviderType::openrouter,
          "openrouter -> openrouter");
}

void test_mock_does_not_require_api_key() {
    check(provider_requires_api_key(ProviderId::mock) == false,
          "mock must NOT require an API key");
}

void test_production_providers_require_api_keys() {
    check(provider_requires_api_key(ProviderId::gemini),
          "gemini must require an API key");
    check(provider_requires_api_key(ProviderId::deepseek),
          "deepseek must require an API key");
    check(provider_requires_api_key(ProviderId::openrouter),
          "openrouter must require an API key");
}

void test_mock_secret_id_is_empty() {
    // The mock provider is in-process. There is no secret; the engine
    // configuration code path relies on secret_id_for(mock) being empty
    // so that fetch_api_key() does not consult the secret store.
    check(secret_id_for(ProviderId::mock).empty(),
          "secret_id_for(mock) must be empty");
    check(!secret_id_for(ProviderId::gemini).empty(),
          "secret_id_for(gemini) must be non-empty");
    check(!secret_id_for(ProviderId::deepseek).empty(),
          "secret_id_for(deepseek) must be non-empty");
    check(!secret_id_for(ProviderId::openrouter).empty(),
          "secret_id_for(openrouter) must be non-empty");
}

void test_secret_id_uniqueness() {
    // Each production provider MUST map to a distinct stable secret id;
    // otherwise the secret store would collapse multiple providers into
    // one credential slot.
    std::vector<std::string> ids;
    ids.push_back(secret_id_for(ProviderId::gemini));
    ids.push_back(secret_id_for(ProviderId::deepseek));
    ids.push_back(secret_id_for(ProviderId::openrouter));
    for (std::size_t i = 0; i < ids.size(); ++i) {
        for (std::size_t j = i + 1; j < ids.size(); ++j) {
            check(ids[i] != ids[j], "two production providers share a secret id");
        }
    }
}

void test_selectable_providers_includes_mock() {
    const auto sp = selectable_providers();
    bool found_mock = false;
    for (auto p : sp) {
        if (p == ProviderId::mock) {
            found_mock = true;
            break;
        }
    }
    check(found_mock, "Mock must be a selectable provider");
}

void test_mock_factory_returns_independent_instances() {
    const auto first = arnday::produce_mock_provider();
    const auto second = arnday::produce_mock_provider();
    check(first != nullptr && second != nullptr, "mock factory returned null");
    check(first.get() != second.get(), "mock factory shared mutable provider state");
}

} // namespace arnday_provider_test

int main() {
    try {
        arnday_provider_test::test_provider_id_round_trip();
        arnday_provider_test::test_unknown_provider_defaults_to_mock();
        arnday_provider_test::test_to_core_provider_type();
        arnday_provider_test::test_mock_does_not_require_api_key();
        arnday_provider_test::test_production_providers_require_api_keys();
        arnday_provider_test::test_mock_secret_id_is_empty();
        arnday_provider_test::test_secret_id_uniqueness();
        arnday_provider_test::test_selectable_providers_includes_mock();
        arnday_provider_test::test_mock_factory_returns_independent_instances();
        std::cout << "Provider configuration tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Provider config test failed: " << ex.what() << '\n';
        return 1;
    }
}
