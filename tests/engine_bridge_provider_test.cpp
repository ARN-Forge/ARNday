// SPDX-License-Identifier: MIT

#include <QCoreApplication>
#include <QMetaProperty>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#include "arnday/qt/engine_bridge.hpp"

using namespace std::chrono_literals;

namespace {

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class MemorySecretStore final : public arnday::ISecretStore {
public:
    ~MemorySecretStore() override {
        for (auto& [_, value] : values_) arnday::clear_secret_value(value);
    }

    arnday::SecretStoreStatus store_secret(std::string_view id,
                                           std::string_view value) noexcept override {
        std::lock_guard lock(mutex_);
        values_[std::string(id)] = std::string(value);
        return arnday::SecretStoreStatus::Ok;
    }
    std::optional<std::string> load_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        const auto it = values_.find(std::string(id));
        return it == values_.end() ? std::nullopt
                                   : std::optional<std::string>{it->second};
    }
    arnday::SecretStoreStatus delete_secret(std::string_view id) noexcept override {
        std::lock_guard lock(mutex_);
        const auto it = values_.find(std::string(id));
        if (it != values_.end()) {
            arnday::clear_secret_value(it->second);
            values_.erase(it);
        }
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

class OfflineProvider final : public arn::core::IModelProvider {
public:
    explicit OfflineProvider(arnday::ProviderId id) : id_(id) {}

    arn::core::ProviderType type() const noexcept override {
        return arnday::to_core_provider_type(id_);
    }
    std::string_view name() const noexcept override { return "OfflineProvider"; }
    std::string preferred_model(const std::vector<std::string>& models) const override {
        return models.empty() ? std::string{} : models.front();
    }
    arn::core::ApiResult list_models(const std::string&,
                                     const std::atomic_bool*) override {
        return {true, "offline", {"offline-model"}};
    }
    arn::core::ModelTurn start_turn(const std::string&, const std::string&,
        const std::string&, const std::string&, const arn::core::ToolRegistry&,
        const arn::core::StreamCallbacks& callbacks, const std::atomic_bool*) override {
        if (callbacks.on_text) callbacks.on_text("offline reply");
        return {.ok = true, .text = "offline reply"};
    }
    arn::core::ModelTurn continue_turn(const std::string&, const std::string&,
        const std::string&, const std::vector<arn::core::ToolResponse>&,
        const arn::core::ToolRegistry&, const arn::core::StreamCallbacks&,
        const std::atomic_bool*) override {
        return {.ok = true, .text = "offline reply"};
    }
    void trim_history(std::size_t) override {}
    void cancel_active_request() override {}
    void reset_session() override {}
    std::size_t session_entries() const noexcept override { return 0; }

private:
    arnday::ProviderId id_;
};

std::filesystem::path make_temp_settings() {
    static std::mt19937_64 rng{std::random_device{}()};
    const auto dir = std::filesystem::temp_directory_path()
        / ("arnday-bridge-test-" + std::to_string(rng()));
    std::filesystem::create_directories(dir);
    return dir / "settings.json";
}

bool wait_until(const std::function<bool()>& predicate,
                std::chrono::milliseconds timeout = 1s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        if (predicate()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return predicate();
}

arnday::EngineBridge::ProviderFactory offline_factory() {
    return [](arnday::ProviderId id) {
        return std::make_shared<OfflineProvider>(id);
    };
}

void test_missing_key_deactivates_old_engine_and_gui_survives() {
    const auto settings_path = make_temp_settings();
    auto store = std::make_shared<MemorySecretStore>();
    arnday::EngineBridge bridge(store, settings_path, offline_factory());

    check(bridge.startWithConfiguredProvider(), "GUI bridge startup failed");
    check(wait_until([&] { return bridge.ready(); }), "Mock engine did not become ready");
    check(bridge.engineAvailableForTests(), "Mock engine missing");

    bridge.setSelectedProvider("gemini");
    check(bridge.selectedProvider() == "gemini", "provider selection did not persist in memory");
    check(!bridge.ready(), "bridge stayed ready after selecting provider without a key");
    check(!bridge.engineAvailableForTests(), "old Mock engine remained active after missing-key selection");

    bridge.shutdownEngine();
    std::filesystem::remove_all(settings_path.parent_path());
}

void test_save_then_remove_active_key_is_recoverable() {
    const auto settings_path = make_temp_settings();
    auto store = std::make_shared<MemorySecretStore>();
    arnday::Settings settings = arnday::Settings::defaults();
    settings.selected_provider = "gemini";
    std::string error;
    check(arnday::save(settings, settings_path, &error), "could not seed settings");

    arnday::EngineBridge bridge(store, settings_path, offline_factory());
    check(bridge.startWithConfiguredProvider(), "missing-key startup terminated GUI");
    check(!bridge.engineAvailableForTests(), "engine exists despite missing active key");

    const QString credential = QStringLiteral("offline-bridge-credential");
    bridge.saveApiKeyFor("gemini", credential);
    check(wait_until([&] { return bridge.ready(); }), "engine did not recover after saving key");
    check(bridge.apiKeyConfigured(), "configured state remained false after save");

    bridge.sendPrompt("hello");
    check(wait_until([&] {
        return !bridge.busy() && bridge.messages()->rowCount() >= 2;
    }), "production-style response did not finish through EngineBridge");
    const QModelIndex assistant = bridge.messages()->index(1);
    check(bridge.messages()->data(assistant, arnday::ChatMessageModel::TextRole).toString()
              == "offline reply",
          "production-style tokens did not reach the QML message model");
    check(!bridge.messages()->data(assistant, arnday::ChatMessageModel::TextRole)
               .toString().contains(credential),
          "credential leaked into message history");

    const QMetaObject* meta = bridge.metaObject();
    for (int i = 0; i < meta->propertyCount(); ++i) {
        const QMetaProperty property = meta->property(i);
        const QString value = property.read(&bridge).toString();
        check(!value.contains(credential), "credential exposed through a Q_PROPERTY");
    }

    bridge.removeApiKeyFor("gemini");
    check(!bridge.ready(), "bridge stayed ready after removing active key");
    check(!bridge.engineAvailableForTests(), "stale provider remained after active key removal");
    check(!bridge.apiKeyConfigured(), "configured state stayed true after removal");

    bridge.shutdownEngine();
    std::filesystem::remove_all(settings_path.parent_path());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        test_missing_key_deactivates_old_engine_and_gui_survives();
        test_save_then_remove_active_key_is_recoverable();
        std::cout << "Engine bridge provider tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Engine bridge provider test failed: " << ex.what() << '\n';
        return 1;
    }
}
