// SPDX-License-Identifier: MIT
//
// secret_store_stub.cpp — non-Windows fallback for the secret store.
//
// CRITICAL design rule: this stub never falls back to a plaintext file.
// Every operation reports SecretStoreStatus::Unsupported. The application is
// expected to check the backend name and refuse to ask the user for a key
// on platforms without a real OS-backed store.

#include "arnday/secret_store.hpp"

namespace arnday {

namespace {
constexpr std::string_view kBackendName = "Stub (unsupported on this platform)";

class StubSecretStore final : public ISecretStore {
public:
    std::string_view backend_name() const noexcept override { return kBackendName; }

    SecretStoreStatus store_secret(std::string_view, std::string_view) noexcept override {
        last_error_.clear();
        last_error_ = "No OS-backed secret store is available on this platform yet.";
        return SecretStoreStatus::Unsupported;
    }

    std::optional<std::string> load_secret(std::string_view) noexcept override {
        last_error_ = "No OS-backed secret store is available on this platform yet.";
        return std::nullopt;
    }

    SecretStoreStatus delete_secret(std::string_view) noexcept override {
        last_error_.clear();
        last_error_ = "No OS-backed secret store is available on this platform yet.";
        return SecretStoreStatus::Unsupported;
    }

    bool has_secret(std::string_view) noexcept override {
        last_error_.clear();
        return false;
    }

    std::string last_error() const noexcept override { return last_error_; }

private:
    std::string last_error_;
};

} // namespace

std::unique_ptr<ISecretStore> make_platform_secret_store() {
    return std::unique_ptr<ISecretStore>(new StubSecretStore());
}

} // namespace arnday
