// SPDX-License-Identifier: MIT
//
// current_datetime_tool.cpp — read-only datetime tool for the engine smoke
// test path. UTC from std::chrono::system_clock; local time from std::chrono
// converted via std::localtime (thread-safe where supported; we serialize).

#include "arnday/arnday_tools.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace arnday {

namespace {

std::mutex g_localtime_mtx;
std::string format_iso_utc(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    const auto secs = time_point_cast<seconds>(tp);
    const std::time_t t = system_clock::to_time_t(secs);
    std::tm tm_utc{};
#if defined(_WIN32)
    gmtime_s(&tm_utc, &t);
#else
    gmtime_r(&t, &tm_utc);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_utc, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

std::string format_iso_local(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    const auto secs = time_point_cast<seconds>(tp);
    const std::time_t t = system_clock::to_time_t(secs);
    std::tm tm_local{};
    // localtime is not thread-safe on POSIX in older libcs; serialize.
    {
        std::lock_guard lock(g_localtime_mtx);
#if defined(_WIN32)
        localtime_s(&tm_local, &t);
#else
        localtime_r(&t, &tm_local);
#endif
    }
    std::ostringstream oss;
    oss << std::put_time(&tm_local, "%Y-%m-%dT%H:%M:%S");
    return oss.str();
}

} // namespace

const arn::core::ToolDefinition& CurrentDateTimeTool::definition() const noexcept {
    static const arn::core::ToolDefinition def{
        "current_datetime",
        "Returns the current UTC and local time as ISO-8601 strings. "
        "Read-only; never modifies state.",
        {
            {"type", "object"},
            {"properties", nlohmann::json::object()},
            {"additionalProperties", false}
        },
        // ARN Core 2.0 (Stage 5): declared effects. Reading the clock touches
        // no application state, so the tool declares no permissions at all and
        // the policy allows it without confirmation.
        arn::core::ToolPermissions{}
    };
    return def;
}

arn::core::ToolResult CurrentDateTimeTool::execute(const nlohmann::json& /*args*/,
                                                  const arn::core::ToolContext& /*ctx*/) {
    (void)0;
    const auto now = std::chrono::system_clock::now();
    nlohmann::json out = {
        {"utc",   format_iso_utc(now)},
        {"local", format_iso_local(now)}
    };
    return arn::core::ToolResult::success(std::move(out));
}

} // namespace arnday
