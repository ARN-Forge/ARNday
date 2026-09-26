// SPDX-License-Identifier: MIT
//
// version.cpp — translation unit anchor for arnday::version().

#include "arnday/version.hpp"

// All values are constexpr/inline in the header; this TU exists so the
// library always has at least one translation unit and so the linker never
// strips an "empty" .lib on Windows toolchains.
namespace arnday {
namespace {
// Reserved for any future non-inline state.
inline constexpr int sentinel_ = 0;
} // namespace
} // namespace arnday
