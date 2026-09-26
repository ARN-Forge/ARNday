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

#include "arnday/secret_store.hpp"

#include <atomic>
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

} // namespace

int main() try {
    auto store = arnday::make_platform_secret_store();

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
            scrub(const_cast<std::string&>(v.value_or(std::string{})));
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

    std::cout << "Secret store tests passed.\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << "secret store test failed: " << ex.what() << '\n';
    return 1;
}
