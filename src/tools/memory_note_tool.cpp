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
        },
        // ARN Core 2.0 (Stage 5): the tool changes (process-local) state, so it
        // declares `write`. ARNday's ToolPolicy asks the user before the call
        // runs; the tool's own confirmation request below is then answered by
        // ARN Core without a second prompt (ToolContext::confirmed).
        arn::core::ToolPermissions{arn::core::ToolPermission::write}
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

// ---------------------------------------------------------------------------
// ObservedTool
// ---------------------------------------------------------------------------
ObservedTool::ObservedTool(std::shared_ptr<arn::core::ITool> inner, ToolEventSink sink)
    : inner_(std::move(inner)), sink_(std::move(sink)) {}

const arn::core::ToolDefinition& ObservedTool::definition() const noexcept {
    return inner_->definition();
}

bool ObservedTool::requires_confirmation() const noexcept {
    return inner_->requires_confirmation();
}

arn::core::ToolResult ObservedTool::execute(const nlohmann::json& arguments,
                                            const arn::core::ToolContext& context) {
    const std::string& name = inner_->definition().name;
    const std::string call_id(context.call_id);
    if (sink_) sink_({ToolEvent::Phase::started, call_id, name, {}, {}});
    try {
        arn::core::ToolResult result = inner_->execute(arguments, context);
        std::string status = "completed";
        if (!result.ok) {
            const bool stopped = context.stop_token.stop_requested()
                || (context.cancel_requested && context.cancel_requested->load());
            status = stopped ? "canceled" : "failed";
        }
        if (sink_) sink_({ToolEvent::Phase::finished, call_id, name, status, result.error_message});
        return result;
    } catch (const std::exception& ex) {
        // ARN Core captures the exception (ToolCallStatus::exception); the
        // lifecycle still ends with exactly one "finished" event.
        if (sink_) sink_({ToolEvent::Phase::finished, call_id, name, "failed", ex.what()});
        throw;
    } catch (...) {
        if (sink_) sink_({ToolEvent::Phase::finished, call_id, name, "failed", "unknown exception"});
        throw;
    }
}

std::shared_ptr<arn::core::ToolRegistry>
make_default_tool_registry(std::vector<std::string>* scratchpad, ToolEventSink sink) {
    auto reg = std::make_shared<arn::core::ToolRegistry>();
    auto add = [&](std::shared_ptr<arn::core::ITool> tool) {
        if (sink) tool = std::make_shared<ObservedTool>(std::move(tool), sink);
        reg->register_tool(std::move(tool));
    };
    add(std::make_shared<CurrentDateTimeTool>());
    if (scratchpad) add(std::make_shared<MemoryNoteTool>(scratchpad));
    return reg;
}

} // namespace arnday
