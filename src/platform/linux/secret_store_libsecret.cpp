// SPDX-License-Identifier: MIT
//
// secret_store_libsecret.cpp — Linux implementation of arnday::ISecretStore on
// the freedesktop Secret Service (GNOME Keyring, KWallet's Secret Service
// bridge, KeePassXC, ...) through libsecret.
//
// Design summary:
//   * One item per ARNday secret id, in the user's default collection, found
//     by a single attribute "arnday-id" = the id under the schema kSchema.
//     The id is passed verbatim; the store never inspects its format.
//   * The value is stored with the binary API as UTF-8 bytes ("text/plain").
//     Encryption at rest is done by the Secret Service with the user's login
//     keyring; ARNday creates, derives or hard-codes no key.
//   * No plaintext fallback, ever. When there is no D-Bus session bus, or no
//     service owns or can be started for org.freedesktop.secrets, every call
//     reports SecretStoreStatus::Unsupported (the shell then refuses the key
//     with secret_store_unsupported).
//   * An empty value means "clear this entry" (see ISecretStore::store_secret).
//   * The value is never logged or put into last_error(); libsecret's own
//     error text describes the service, not the value. Copies we make are
//     scrubbed; libsecret keeps its own copies in non-pageable memory.
//   * A locked keyring makes the Secret Service ask the user to unlock it
//     (its own prompt). If that is refused or impossible (headless), the call
//     fails with Error.
//
// References:
//   * Secret Service API  https://specifications.freedesktop.org/secret-service/
//   * libsecret           https://gnome.pages.gitlab.gnome.org/libsecret/

#include "arnday/secret_store.hpp"

#include <libsecret/secret.h>

#include <cstring>
#include <string>

namespace arnday {

namespace {

constexpr std::string_view kBackendName = "Secret Service (libsecret)";
constexpr const char* kAttrId = "arnday-id";
constexpr const char* kSecretsBusName = "org.freedesktop.secrets";

// SECRET_SCHEMA_NONE: items must carry exactly our attributes, and lookups are
// not widened to items written by other applications under other schemas.
const SecretSchema kSchema = {
    "org.arnforge.ARNday.Secret",
    SECRET_SCHEMA_NONE,
    {
        {kAttrId, SECRET_SCHEMA_ATTRIBUTE_STRING},
        {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING},
    },
    0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
};

struct ErrorGuard {
    GError* e = nullptr;
    ~ErrorGuard() {
        if (e) g_error_free(e);
    }
};

// True when a Secret Service can be reached right now: a session bus exists
// and org.freedesktop.secrets has an owner or is D-Bus activatable. Asked on
// every call because the service may start or stop while ARNday runs.
bool service_available(std::string& why) noexcept {
    ErrorGuard err;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err.e);
    if (!bus) {
        why = "No D-Bus session bus, so no Secret Service is reachable.";
        return false;
    }
    bool available = false;
    if (GVariant* r = g_dbus_connection_call_sync(
            bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
            g_variant_new("(s)", kSecretsBusName), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
            nullptr)) {
        gboolean owned = FALSE;
        g_variant_get(r, "(b)", &owned);
        g_variant_unref(r);
        available = owned;
    }
    if (!available) {
        if (GVariant* r = g_dbus_connection_call_sync(
                bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "ListActivatableNames", nullptr, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
                nullptr)) {
            GVariantIter* it = nullptr;
            const gchar* name = nullptr;
            g_variant_get(r, "(as)", &it);
            while (!available && g_variant_iter_next(it, "&s", &name)) {
                if (std::strcmp(name, kSecretsBusName) == 0) available = true;
            }
            g_variant_iter_free(it);
            g_variant_unref(r);
        }
    }
    g_object_unref(bus);
    if (!available) why = "No Secret Service (org.freedesktop.secrets) is running or installed.";
    return available;
}

bool valid_id(std::string_view id) noexcept {
    // GLib attribute values are NUL-terminated UTF-8 strings.
    return !id.empty() && id.find('\0') == std::string_view::npos &&
           g_utf8_validate(id.data(), static_cast<gssize>(id.size()), nullptr);
}

class LibsecretStore final : public ISecretStore {
public:
    std::string_view backend_name() const noexcept override { return kBackendName; }

    SecretStoreStatus store_secret(std::string_view id_view, std::string_view value) noexcept override {
        try {
            if (!valid_id(id_view)) return fail("Secret id must be non-empty UTF-8 without NUL.");
            if (value.empty()) return delete_secret(id_view);
            if (!service_available(last_error_)) return SecretStoreStatus::Unsupported;
            const std::string id(id_view);
            const std::string label = "ARNday: " + id;
            SecretValue* sv = secret_value_new(value.data(), static_cast<gssize>(value.size()), "text/plain");
            ErrorGuard err;
            const gboolean ok = secret_password_store_binary_sync(&kSchema, SECRET_COLLECTION_DEFAULT, label.c_str(),
                                                                  sv, nullptr, &err.e, kAttrId, id.c_str(), nullptr);
            secret_value_unref(sv);
            if (!ok) return fail("Secret Service could not store the secret: ", err.e);
            last_error_.clear();
            return SecretStoreStatus::Ok;
        } catch (...) {
            return fail_noalloc();
        }
    }

    std::optional<std::string> load_secret(std::string_view id_view) noexcept override {
        try {
            if (!valid_id(id_view)) {
                fail("Secret id must be non-empty UTF-8 without NUL.");
                return std::nullopt;
            }
            if (!service_available(last_error_)) return std::nullopt;
            const std::string id(id_view);
            ErrorGuard err;
            SecretValue* sv = secret_password_lookup_binary_sync(&kSchema, nullptr, &err.e, kAttrId, id.c_str(), nullptr);
            if (!sv) {
                if (err.e) fail("Secret Service could not read the secret: ", err.e);
                else last_error_.clear();   // NotFound is not an error
                return std::nullopt;
            }
            gsize len = 0;
            const gchar* bytes = secret_value_get(sv, &len);
            std::optional<std::string> out;
            if (len > 0) {
                try {
                    out.emplace(bytes, len);
                } catch (...) {
                    secret_value_unref(sv);
                    throw;
                }
            }
            secret_value_unref(sv);
            last_error_.clear();
            return out;   // an empty stored value reads as absent, like on Windows
        } catch (...) {
            fail_noalloc();
            return std::nullopt;
        }
    }

    SecretStoreStatus delete_secret(std::string_view id_view) noexcept override {
        try {
            if (!valid_id(id_view)) return fail("Secret id must be non-empty UTF-8 without NUL.");
            if (!service_available(last_error_)) return SecretStoreStatus::Unsupported;
            const std::string id(id_view);
            ErrorGuard err;
            // FALSE without an error just means there was nothing to delete.
            (void)secret_password_clear_sync(&kSchema, nullptr, &err.e, kAttrId, id.c_str(), nullptr);
            if (err.e) return fail("Secret Service could not delete the secret: ", err.e);
            last_error_.clear();
            return SecretStoreStatus::Ok;
        } catch (...) {
            return fail_noalloc();
        }
    }

    bool has_secret(std::string_view id_view) noexcept override {
        try {
            if (!valid_id(id_view)) return false;
            if (!service_available(last_error_)) return false;
            const std::string id(id_view);
            ErrorGuard err;
            // SECRET_SEARCH_ALL: also items in a locked collection, without
            // asking to unlock it (existence only, no value is read).
            GList* items = secret_password_search_sync(&kSchema, SECRET_SEARCH_ALL, nullptr, &err.e, kAttrId,
                                                       id.c_str(), nullptr);
            const bool found = items != nullptr;
            g_list_free_full(items, g_object_unref);
            if (err.e) {
                fail("Secret Service search failed: ", err.e);
                return false;
            }
            last_error_.clear();
            return found;
        } catch (...) {
            fail_noalloc();
            return false;
        }
    }

    std::string last_error() const noexcept override {
        try {
            return last_error_;
        } catch (...) {
            return {};
        }
    }

private:
    SecretStoreStatus fail(const char* what, const GError* e = nullptr) {
        last_error_ = what;
        if (e && e->message) last_error_ += e->message;
        return SecretStoreStatus::Error;
    }

    SecretStoreStatus fail_noalloc() noexcept {
        try {
            last_error_ = "Out of memory in the secret store.";
        } catch (...) {
        }
        return SecretStoreStatus::Error;
    }

    std::string last_error_;
};

} // namespace

std::unique_ptr<ISecretStore> make_platform_secret_store() {
    return std::unique_ptr<ISecretStore>(new LibsecretStore());
}

} // namespace arnday
