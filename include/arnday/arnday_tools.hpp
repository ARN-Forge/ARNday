// SPDX-License-Identifier: MIT
//
// arnday_tools.hpp — declarations for the tiny demo tools shipped with
// ARNday. The implementations live in src/tools/.

#pragma once

#include <memory>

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

/// Construct a fresh ToolRegistry preloaded with the two demonstration
/// tools. The scratchpad is owned by the caller; the returned ToolRegistry
/// holds shared_ptrs to two MemoryNoteTool/CurrentDateTimeTool that share
/// ownership semantics with the caller's scratchpad pointer.
[[nodiscard]] std::shared_ptr<arn::core::ToolRegistry>
make_default_tool_registry(std::vector<std::string>* scratchpad);

} // namespace arnday
