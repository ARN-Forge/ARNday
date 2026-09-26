// SPDX-License-Identifier: MIT
//
// memory_note_tool.cpp — Demonstration confirmation-required tool.
//
// IMPORTANT:
// This is NOT long-term memory. It stores notes into an in-process
// std::vector<std::string> passed in by the engine. Nothing is persisted to
// disk. It exists purely to exercise the ConfirmationGate round-trip on
// top of ARN Core's tool-calling loop. Do not mistake this for the future
// ARNday memory subsystem.

#include "arnday/arnday_tools.hpp"

#include <utility>

namespace arnday {

MemoryNoteTool::MemoryNoteTool(std::vector<std::string>* scratchpad) noexcept
    : scratchpad_(scratchpad) {}

const arn::core::ToolDefinition& MemoryNoteTool::definition() const noexcept {
    static const arn::core::ToolDefinition def{
        "memory_note",
        "Stores a short note in a process-local demonstration buffer. "
        "This is NOT persistent memory; it disappears when ARNday exits. "
        "Always requires explicit user approval.",
        {
            {"type", "object"},
            {"properties", {
                {"note", {
                    {"type", "string"},
                    {"description", "The note text to remember for this run."}
                }}
            }},
            {"required", {"note"}}
        }
    };
    return def;
}

arn::core::ToolResult MemoryNoteTool::execute(const nlohmann::json& arguments,
                                              const arn::core::ToolContext& context) {
    if (!arguments.is_object() || !arguments.contains("note") || !arguments["note"].is_string()) {
        return arn::core::ToolResult::failure("memory_note requires a string 'note' argument.");
    }
    const std::string note = arguments["note"].get<std::string>();
    if (note.empty()) {
        return arn::core::ToolResult::failure("memory_note refuses empty notes.");
    }

    // Build the confirmation request. The engine's ConfirmationFn will
    // publish this on the bus and block the worker until the user answers.
    nlohmann::json preview = {{"note_preview", note}};
    arn::core::ConfirmationRequest req(
        "memory_note",
        arguments,
        "Store a process-local demonstration note: \"" + note + "\"",
        /*changes_state=*/true,
        /*changes_files=*/false,
        std::move(preview)
    );

    if (context.confirm && !context.confirm(req)) {
        return arn::core::ToolResult::failure("memory_note was rejected by the user.");
    }

    if (scratchpad_) scratchpad_->push_back(note);
    return arn::core::ToolResult::success({{"stored", true}, {"length", note.size()}});
}

std::shared_ptr<arn::core::ToolRegistry>
make_default_tool_registry(std::vector<std::string>* scratchpad) {
    auto reg = std::make_shared<arn::core::ToolRegistry>();
    reg->register_tool(std::make_shared<CurrentDateTimeTool>());
    if (scratchpad) {
        reg->register_tool(std::make_shared<MemoryNoteTool>(scratchpad));
    }
    return reg;
}

} // namespace arnday
