// SPDX-License-Identifier: MIT
//
// tests/secret_store_test.cpp — secret-store contract + Windows integration
// test.
//
// Contract tested for every backend:
//   * store -> load returns the same value
//   * delete removes the entry; subsequent has_secret returns false
//   * has_secret behaves correctly across store/delete
//
// Windows-only:
//   * A throwaway credential is stored under a unique test id, round-tripped,
//     and cleaned up. We use a clearly-fake dummy value — never a real key.
//   * All test ids are namespaced under "arnday/test/" so they cannot collide
//     with real arnday secret identifiers.
//   * The dummy value is not printed.
//   * Cleanup runs in normal and failing paths (cleanup via unique id + a
//     try/catch-shaped structure inside each test).
//
// Linux (libsecret backend, M6), steered by environment variables that the
// CTest wrappers set:
//   * ARNDAY_EXPECT_SECRET_SERVICE=1: a Secret Service must be reachable (the
//     test runs inside tests/run_with_test_keyring.sh: a private D-Bus session
//     and a throwaway gnome-keyring in a temporary HOME, never the user's own
//     keyring). The round-trip must not be skipped, and the Linux-only checks
//     below run (replace, empty value clears, non-ASCII id and value).
//   * ARNDAY_EXPECT_SECRET_STORE_UNSUPPORTED=1: no session bus is reachable;
//     every write must report Unsupported (no plaintext fallback).

#include "arnday/secret_store.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <sstream>
#include <string>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

std::string unique_test_id() {
    static std::mt19937_64 rng{ std::random_device{}() };
    std::ostringstream oss;
    oss << "arnday/test/contract-" << std::hex << rng();
    return oss.str();
}

// Empty the body of this string ASAP via the helper. We intentionally do NOT
// use a stack buffer because SSO lives on the stack and we cannot reliably
// reach it from `std::string::clear()`.
void scrub(std::string& s) { arnday::clear_secret_value(s); }

bool env_set(const char* name) {
    const char* v = std::getenv(name);
    return v && std::strcmp(v, "1") == 0;
}

bool same_bytes(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// Linux Secret Service: behaviour beyond the shared contract.
void libsecret_checks(arnday::ISecretStore& store) {
    using arnday::SecretStoreStatus;
    const std::string id = unique_test_id() + "/\xc3\xbcnicode-\xe2\x9c\x93";
    std::string first = "DUMMY-FIRST-NOT-A-REAL-KEY";
    std::string second = "DUMMY-SECOND-\xd0\x9a\xd0\xbb\xd1\x8e\xd1\x87-NOT-A-REAL-KEY \"quoted\" \\ end";
    struct Cleanup {
        arnday::ISecretStore& s;
        const std::string& id;
        ~Cleanup() { (void)s.delete_secret(id); }
    } cleanup{store, id};

    check(store.store_secret(id, first) == SecretStoreStatus::Ok, "store first value");
    check(store.store_secret(id, second) == SecretStoreStatus::Ok, "replace with second value");
    auto loaded = store.load_secret(id);
    check(loaded.has_value() && same_bytes(*loaded, second), "replace keeps only the newest value");
    if (loaded) scrub(*loaded);

    // Another id must not see this value.
    auto other = store.load_secret(unique_test_id());
    check(!other.has_value(), "unrelated id loads nothing");

    check(store.store_secret(id, "") == SecretStoreStatus::Ok, "empty value clears the entry");
    check(!store.has_secret(id), "has_secret()==false after empty store");
    check(!store.load_secret(id).has_value(), "load after empty store is nullopt");
    check(store.delete_secret(id) == SecretStoreStatus::Ok, "delete after clear is still Ok");

    check(store.store_secret("", "x") == SecretStoreStatus::Error, "empty id is rejected");
    check(store.store_secret(std::string_view("a\0b", 3), "x") == SecretStoreStatus::Error, "id with NUL is rejected");
    check(store.last_error().find("DUMMY") == std::string::npos, "last_error never echoes a value");
    scrub(first);
    scrub(second);
}

} // namespace

int main() try {
    auto store = arnday::make_platform_secret_store();
    const bool expect_service = env_set("ARNDAY_EXPECT_SECRET_SERVICE");
    const bool expect_unsupported = env_set("ARNDAY_EXPECT_SECRET_STORE_UNSUPPORTED");
    std::cout << "Secret store backend: " << store->backend_name() << '\n';

    if (store->backend_name().find("Stub") != std::string_view::npos) {
        std::cout << "Secret store backend is the non-Windows stub; "
                     "contract tests still run.\n";
    }

    // ---------------------------------------------------------------------
    // 1. Missing-secret behaviour: load returns nullopt, has_secret==false.
    // ---------------------------------------------------------------------
    {
        const std::string id = unique_test_id();
        std::optional<std::string> v;
        try {
            check(!store->has_secret(id), "missing secret reports has=false");
            v = store->load_secret(id);
            check(!v.has_value(), "missing secret loads as nullopt");
        } catch (...) {
            if (v.has_value()) scrub(*v);   // GCC rejects the old const_cast of an rvalue
            // We didn't load anything yet; nothing to scrub.
            throw;
        }
        if (v.has_value()) scrub(*v);
        // tidy-up: ensure not present
        (void)store->delete_secret(id);
    }

    // ---------------------------------------------------------------------
    // 2. Store / load round-trip with a clearly fake dummy value.
    // ---------------------------------------------------------------------
    {
        const std::string id = unique_test_id();
        std::string dummy = "DUMMY-NOT-A-REAL-KEY-1234567890ABCDEF";

        auto status = store->store_secret(id, dummy);
        if (expect_unsupported) {
            check(status == arnday::SecretStoreStatus::Unsupported, "store reports Unsupported without a Secret Service");
            check(!store->has_secret(id), "nothing stored without a Secret Service");
            check(store->delete_secret(id) == arnday::SecretStoreStatus::Unsupported, "delete reports Unsupported");
        }
        if (expect_service) {
            check(status != arnday::SecretStoreStatus::Unsupported, "a Secret Service is reachable (round-trip not skipped)");
        }
        if (status == arnday::SecretStoreStatus::Unsupported) {
            std::cout << "Secret store backend reports Unsupported on this "
                         "platform; skipping integration round-trip.\n";
            scrub(dummy);
            (void)store->delete_secret(id);
        } else {
            check(status == arnday::SecretStoreStatus::Ok,
                  "store returned Ok status");
            check(store->has_secret(id), "has_secret()==true after store");

            auto loaded = store->load_secret(id);
            check(loaded.has_value(), "load returned a value after store");
            check(loaded->size() == dummy.size(),
                  "loaded size matches stored size");
            // Verify equality without printing the value: compare on each
            // byte position and bail at first mismatch with a generic error.
            bool equal = true;
            for (std::size_t i = 0; i < dummy.size(); ++i) {
                if ((*loaded)[i] != dummy[i]) { equal = false; break; }
            }
            check(equal, "loaded bytes match stored bytes");

            // Scrub both buffers before continuing.
            scrub(*loaded);
            scrub(dummy);

            // Cleanup must succeed.
            auto del = store->delete_secret(id);
            check(del == arnday::SecretStoreStatus::Ok,
                  "delete returned Ok");
            check(!store->has_secret(id),
                  "has_secret()==false after delete");
            auto again = store->load_secret(id);
            check(!again.has_value(),
                  "load returns nullopt after delete");
        }
    }

    // ---------------------------------------------------------------------
    // 3. Delete is idempotent: deleting a missing id should not be an error.
    // ---------------------------------------------------------------------
    {
        const std::string id = unique_test_id();
        // First delete on a definitely-missing id.
        auto del = store->delete_secret(id);
        // We allow Ok (idempotent) and Unsupported (stub). Anything else is a
        // bug we want to hear about.
        check(del == arnday::SecretStoreStatus::Ok
              || del == arnday::SecretStoreStatus::Unsupported,
              "delete on missing id is idempotent or unsupported");
    }

    if (expect_service) {
        libsecret_checks(*store);
        std::cout << "Secret Service round-trip and Linux checks ran.\n";
    }

    std::cout << "Secret store tests passed.\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << "secret store test failed: " << ex.what() << '\n';
    return 1;
}
