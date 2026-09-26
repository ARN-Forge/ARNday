// SPDX-License-Identifier: MIT
//
// tests/version_test.cpp — verifies ARNday version + ARN Core version linkage.

#include <iostream>
#include <string_view>

#include "arnday/version.hpp"
#include <arn/core/version.hpp>

namespace {
void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}
} // namespace

int main() try {
    // -----------------------------------------------------------------
    // 1. ARNday version is 0.1.0 with integer components 0/1/0.
    // -----------------------------------------------------------------
    check(std::string_view(arnday::version()) == "0.1.0",
          "arnday::version() == \"0.1.0\"");
    check(arnday::version_major == 0, "arnday major == 0");
    check(arnday::version_minor == 1, "arnday minor == 1");
    check(arnday::version_patch == 0, "arnday patch == 0");

    // -----------------------------------------------------------------
    // 2. ARN Core version is reachable through the public header.
    // -----------------------------------------------------------------
    auto core = std::string(arn::core::version());
    check(!core.empty(), "arn::core::version() returns non-empty string");
    std::cout << "Linked ARN Core version: " << core << '\n';

    std::cout << "Version tests passed.\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << "version test failed: " << ex.what() << '\n';
    return 1;
}
