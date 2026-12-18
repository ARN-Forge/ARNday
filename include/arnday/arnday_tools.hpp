// SPDX-License-Identifier: MIT
//
// arnday_tools.hpp — declarations for the tiny demo tools shipped with
// ARNday. The implementations live in src/tools/.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <arn/core/tool/tool.hpp>
#include <arn/core/tool/tool_registry.hpp>

namespace arnday {

/// Read-only tool returning the current UTC and local time as a JSON object.
/// No confirmation required. Pure std::chrono, no extra dependencies.
class CurrentDateTimeTool final : public arn::core::ITool {
public:
    const arn::core::ToolDefinition& definition() const noexcept override;

    /// Read-only, never modifies state.
    bool requires_confirmation() const noexcept override { return false; }

    arn::core::ToolResult execute(const nlohmann::json& arguments,
                                  const arn::core::ToolContext& context) override;
};

/// Demonstration tool that "stores" a note string into an in-process vector.
/// This is NOT ARNday long-term memory. It exists only to drive the
/// ConfirmationGate flow end-to-end. Requires explicit human approval every
/// time. The backing storage is a `std::vector<std::string>` inside the
/// instance; nothing is persisted.
class MemoryNoteTool final : public arn::core::ITool {
public:
    explicit MemoryNoteTool(std::vector<std::string>* scratchpad) noexcept;

    const arn::core::ToolDefinition& definition() const noexcept override;

    /// Mutates a process-local buffer → confirmation is always required.
    bool requires_confirmation() const noexcept override { return true; }

    arn::core::ToolResult execute(const nlohmann::json& arguments,
                                  const arn::core::ToolContext& context) override;

    /// Read-only access for tests / diagnostics. NOT used by the engine.
    [[nodiscard]] const std::vector<std::string>& notes() const noexcept { return *scratchpad_; }

private:
    std::vector<std::string>* scratchpad_;
};

/// Typed tool lifecycle notification (M1/B4). Replaces guessing a tool's
/// state from ARN Core's human-readable progress text.
struct ToolEvent {
    enum class Phase { started, finished };
    Phase phase{Phase::started};
    std::string call_id;   ///< ToolContext::call_id (the model's call id)
    std::string name;
    std::string status;    ///< finished only: "completed" | "failed" | "canceled"
    std::string error;     ///< finished only, when status != "completed"
};
using ToolEventSink = std::function<void(const ToolEvent&)>;

/// Decorator around one of ARNday's own tools. ARN Core calls ITool::execute()
/// only after argument validation, policy and confirmation succeeded, so
/// "started" means the call really runs, and every "started" is followed by
/// exactly one "finished" (also when the tool fails, is cancelled or throws).
/// Calls rejected before execution (denied, unknown, invalid arguments,
/// cancelled during confirmation) produce no tool events at all.
class ObservedTool final : public arn::core::ITool {
public:
    ObservedTool(std::shared_ptr<arn::core::ITool> inner, ToolEventSink sink);
    const arn::core::ToolDefinition& definition() const noexcept override;
    bool requires_confirmation() const noexcept override;
    arn::core::ToolResult execute(const nlohmann::json& arguments,
                                  const arn::core::ToolContext& context) override;
private:
    std::shared_ptr<arn::core::ITool> inner_;
    ToolEventSink sink_;
};

/// Construct a fresh ToolRegistry preloaded with the two demonstration
/// tools. The scratchpad is owned by the caller. With a sink, every tool is
/// wrapped in an ObservedTool that reports started/finished events.
[[nodiscard]] std::shared_ptr<arn::core::ToolRegistry>
make_default_tool_registry(std::vector<std::string>* scratchpad, ToolEventSink sink = {});

} // namespace arnday
