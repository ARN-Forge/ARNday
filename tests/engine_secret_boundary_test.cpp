// SPDX-License-Identifier: MIT
//
// tests/engine_secret_boundary_test.cpp — verifies the engine's secret
// boundary:
//   * No API key ever appears in EngineEvent text or provider_name strings.
//   * Settings serialization never contains a literal api_key field.
//   * The test does not print or assert against any concrete provider secret.
//   * The path through the engine with provider_override does NOT consult the
//     secret store (it must remain untouched, so we inject a separate store
//     whose load counter we can verify).

#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/mock_model_provider.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/secret_store.hpp"
#include "arnday/settings.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

#include <nlohmann/json.hpp>

using namespace std::chrono_literals;
namespace arnday_boundary_test {

void check(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

// RecordingSecretStore counts load_secret invocations so we can assert that
// the override path does NOT touch the secret store.
class RecordingSecretStore final : public arnday::ISecretStore {
public:
    std::atomic<int> load_count{0};
    std::atomic<int> store_count{0};
    std::atomic<int> delete_count{0};

    arnday::SecretStoreStatus store_secret(std::string_view, std::string_view) noexcept override {
        store_count.fetch_add(1);
        return arnday::SecretStoreStatus::Ok;
    }
    std::optional<std::string> load_secret(std::string_view) noexcept override {
        load_count.fetch_add(1);
        return std::nullopt;
    }
    arnday::SecretStoreStatus delete_secret(std::string_view) noexcept override {
        delete_count.fetch_add(1);
        return arnday::SecretStoreStatus::Ok;
    }
    bool has_secret(std::string_view) noexcept override { return false; }
    std::string_view backend_name() const noexcept override { return "Recording"; }
    std::string last_error() const noexcept override { return {}; }
};

class ValueSecretStore final : public arnday::ISecretStore {
public:
    explicit ValueSecretStore(std::string value) : value_(std::move(value)) {}
    ~ValueSecretStore() override { arnday::clear_secret_value(value_); }

    arnday::SecretStoreStatus store_secret(std::string_view, std::string_view) noexcept override {
        return arnday::SecretStoreStatus::Error;
    }
    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        if (id == arnday::secret_id_for(arnday::ProviderId::gemini)) return value_;
        return std::nullopt;
    }
    arnday::SecretStoreStatus delete_secret(std::string_view) noexcept override {
        return arnday::SecretStoreStatus::Error;
    }
    bool has_secret(std::string_view id) noexcept override {
        return id == arnday::secret_id_for(arnday::ProviderId::gemini);
    }
    std::string_view backend_name() const noexcept override { return "Test"; }
    std::string last_error() const noexcept override { return {}; }

private:
    std::string value_;
};

class CredentialRecordingProvider final : public arn::core::IModelProvider {
public:
    explicit CredentialRecordingProvider(std::string expected)
        : expected_(std::move(expected)) {}
    ~CredentialRecordingProvider() override { arnday::clear_secret_value(expected_); }

    arn::core::ProviderType type() const noexcept override {
        return arn::core::ProviderType::gemini;
    }
    std::string_view name() const noexcept override { return "OfflineRecordingProvider"; }
    std::string preferred_model(const std::vector<std::string>& models) const override {
        return models.empty() ? std::string{} : models.front();
    }
    arn::core::ApiResult list_models(const std::string& key,
                                     const std::atomic_bool*) override {
        credential_matched.store(key == expected_);
        return {true, "offline", {"offline-model"}};
    }
    arn::core::ModelTurn start_turn(const std::string&, const std::string&,
        const std::string&, const std::string&, const arn::core::ToolRegistry&,
        const arn::core::StreamCallbacks&, const std::atomic_bool*) override {
        return {.ok = true, .text = "offline"};
    }
    arn::core::ModelTurn continue_turn(const std::string&, const std::string&,
        const std::string&, const std::vector<arn::core::ToolResponse>&,
        const arn::core::ToolRegistry&, const arn::core::StreamCallbacks&,
        const std::atomic_bool*) override {
        return {.ok = true, .text = "offline"};
    }
    void trim_history(std::size_t) override {}
    void cancel_active_request() override {}
    void reset_session() override {}
    std::size_t session_entries() const noexcept override { return 0; }

    std::atomic<bool> credential_matched{false};

private:
    std::string expected_;
};

// Drawn from the Slice 1 settings test pattern; ensure a settings.json
// saved by the engine never contains an api_key field.
void test_settings_json_never_contains_api_key() {
    static std::mt19937_64 rng{ std::random_device{}() };
    const std::filesystem::path tmp =
        std::filesystem::temp_directory_path() /
        ("arnday-boundary-settings-"
         + std::to_string(rng()) + ".json");

    arnday::Settings s = arnday::Settings::defaults();
    s.selected_provider = "gemini";
    s.selected_model    = "gemini-2.0-flash";
    s.active_secret_id  = "arnday/provider/gemini/api-key";
    std::string err;
    check(arnday::save(s, tmp, &err), "settings.save failed: " + err);

    std::ifstream in(tmp, std::ios::binary);
    nlohmann::json j;
    in >> j;
    in.close();
    check(!j.contains("api_key"), "saved settings.json must not contain an api_key field");

    std::error_code ec;
    std::filesystem::remove(tmp, ec);
}

void test_engine_override_does_not_touch_secret_store() {
    auto rec_store = std::make_shared<RecordingSecretStore>();

    arnday::EngineConfig ec;
    ec.provider_override = std::make_shared<arnday::testing::MockModelProvider>();
    ec.secret_store = rec_store; // injected but must remain untouched

    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");

    // Give the worker a moment to call configure_provider.
    std::this_thread::sleep_for(200ms);

    // The override path must NOT have called load_secret or store_secret.
    check(rec_store->load_count.load() == 0,
          "secret_store.load_secret was called despite provider_override being set");
    check(rec_store->store_count.load() == 0,
          "secret_store.store_secret was called despite provider_override being set");
    check(rec_store->delete_count.load() == 0,
          "secret_store.delete_secret was called despite provider_override being set");

    // No EngineEvent must contain a recognizable api-key-shaped token.
    bool found_forbidden_token = false;
    while (auto e = engine.events()->try_pop()) {
        for (const std::string& haystack : {e->text, e->tool_name, e->confirmation_token,
                                            e->provider_name, e->active_model}) {
            if (haystack.find("sk-") != std::string::npos
                || haystack.find("AIza") != std::string::npos) {
                found_forbidden_token = true;
            }
        }
    }
    check(!found_forbidden_token,
          "an EngineEvent payload contained a recognizable API-key prefix");

    engine.shutdown();
}

void test_production_path_with_real_store_calls_load() {
    // Sanity: when provider_override is null, the engine must actually
    // attempt a secret-store lookup (and gracefully report failure because
    // the Recording store returns std::nullopt).
    auto rec_store = std::make_shared<RecordingSecretStore>();

    arnday::EngineConfig ec;
    ec.provider_id = arnday::ProviderId::gemini;
    ec.core_provider_type = arn::core::ProviderType::gemini;
    ec.secret_store = rec_store;
    // provider_override left null on purpose.

    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "engine.start()");

    // Wait briefly for the worker to attempt load_secret and emit Error.
    bool saw_error = false;
    for (int i = 0; i < 50 && !saw_error; ++i) {
        while (auto e = engine.events()->try_pop()) {
            if (e->kind == arnday::EngineEventKind::Error
                && e->error_stage == arnday::EngineErrorStage::ProviderConfiguration) {
                saw_error = true;
            }
        }
        std::this_thread::sleep_for(20ms);
    }
    check(saw_error, "expected ProviderConfiguration Error when key missing");
    check(rec_store->load_count.load() >= 1,
          "secret_store.load_secret was not called when no provider_override was set");

    // Crucially: the error message must not contain any secret material. Our
    // dummy store returns nullopt so there is no plaintext on the wire, but
    // we also assert the message does not look like a leaked credential.
    while (auto e = engine.events()->try_pop()) {
        if (e->kind == arnday::EngineEventKind::Error) {
            check(e->text.find("sk-") == std::string::npos,
                  "Error text contained \"sk-\" — possible credential leak");
            check(e->text.find("AIza") == std::string::npos,
                  "Error text contained \"AIza\" — possible credential leak");
        }
    }

    engine.shutdown();
}

void test_production_credential_reaches_provider_configuration() {
    const std::string test_credential = "offline-test-credential";
    auto store = std::make_shared<ValueSecretStore>(test_credential);
    auto provider = std::make_shared<CredentialRecordingProvider>(test_credential);

    arnday::EngineConfig ec;
    ec.provider_id = arnday::ProviderId::gemini;
    ec.core_provider_type = arn::core::ProviderType::gemini;
    ec.secret_id = arnday::secret_id_for(arnday::ProviderId::gemini);
    ec.secret_store = store;
    ec.provider_override = provider;

    arnday::AssistantEngine engine(std::move(ec));
    check(engine.start(), "production credential test engine.start()");

    bool ready = false;
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!ready && std::chrono::steady_clock::now() < deadline) {
        while (auto e = engine.events()->try_pop()) {
            check(e->text.find(test_credential) == std::string::npos,
                  "credential leaked through an EngineEvent");
            ready = e->kind == arnday::EngineEventKind::Ready;
        }
        std::this_thread::sleep_for(5ms);
    }
    check(ready, "production override did not become ready");
    check(provider->credential_matched.load(),
          "production credential did not survive through configure_provider");
    engine.shutdown();
}

} // namespace arnday_boundary_test

int main() {
    try {
        arnday_boundary_test::test_settings_json_never_contains_api_key();
        arnday_boundary_test::test_engine_override_does_not_touch_secret_store();
        arnday_boundary_test::test_production_path_with_real_store_calls_load();
        arnday_boundary_test::test_production_credential_reaches_provider_configuration();
        std::cout << "Engine secret-boundary tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Engine secret-boundary test failed: " << ex.what() << '\n';
        return 1;
    }
}
