// SPDX-License-Identifier: MIT
//
// engine_event.cpp — EngineEvent factory helpers + to_string.

#include "arnday/engine_event.hpp"

#include <utility>

namespace arnday {

const char* to_string(EngineEventKind k) noexcept {
    switch (k) {
    case EngineEventKind::Ready:                  return "Ready";
    case EngineEventKind::Token:                  return "Token";
    case EngineEventKind::Progress:               return "Progress";
    case EngineEventKind::ToolStarted:            return "ToolStarted";
    case EngineEventKind::ToolFinished:           return "ToolFinished";
    case EngineEventKind::ConfirmationRequested:  return "ConfirmationRequested";
    case EngineEventKind::Cancelled:              return "Cancelled";
    case EngineEventKind::Error:                  return "Error";
    case EngineEventKind::Done:                   return "Done";
    case EngineEventKind::ConfirmationResolved:   return "ConfirmationResolved";
    }
    return "Unknown";
}

const char* to_string(EngineErrorStage s) noexcept {
    switch (s) {
    case EngineErrorStage::Startup:                return "Startup";
    case EngineErrorStage::ProviderConfiguration:  return "ProviderConfiguration";
    case EngineErrorStage::Prompt:                 return "Prompt";
    case EngineErrorStage::Tool:                   return "Tool";
    case EngineErrorStage::Confirmation:           return "Confirmation";
    case EngineErrorStage::Shutdown:               return "Shutdown";
    case EngineErrorStage::Other:                  return "Other";
    case EngineErrorStage::Conversation:           return "Conversation";
    }
    return "Other";
}

EngineEvent EngineEvent::ready(std::string provider_name_,
                               std::string active_model_,
                               std::vector<std::string> available_models_) {
    EngineEvent e;
    e.kind = EngineEventKind::Ready;
    e.provider_name = std::move(provider_name_);
    e.active_model  = std::move(active_model_);
    e.available_models = std::move(available_models_);
    return e;
}

EngineEvent EngineEvent::token(std::string delta) {
    EngineEvent e;
    e.kind = EngineEventKind::Token;
    e.text = std::move(delta);
    return e;
}

EngineEvent EngineEvent::progress(std::string message) {
    EngineEvent e;
    e.kind = EngineEventKind::Progress;
    e.text = std::move(message);
    return e;
}

EngineEvent EngineEvent::tool_started(std::string call_id, std::string name) {
    EngineEvent e;
    e.kind = EngineEventKind::ToolStarted;
    e.tool_call_id = std::move(call_id);
    e.tool_name    = std::move(name);
    return e;
}

EngineEvent EngineEvent::tool_finished(std::string call_id, std::string name,
                                       bool ok_, std::string error, std::string status) {
    EngineEvent e;
    e.kind = EngineEventKind::ToolFinished;
    e.tool_call_id = std::move(call_id);
    e.tool_name    = std::move(name);
    e.ok           = ok_;
    e.tool_status  = status.empty() ? std::string(ok_ ? "completed" : "failed") : std::move(status);
    if (!ok_) e.text = std::move(error);
    return e;
}

EngineEvent EngineEvent::confirmation_resolved(std::string confirmation_token_,
                                               std::string tool_name_,
                                               std::string outcome) {
    EngineEvent e;
    e.kind = EngineEventKind::ConfirmationResolved;
    e.confirmation_token   = std::move(confirmation_token_);
    e.tool_name            = std::move(tool_name_);
    e.confirmation_outcome = std::move(outcome);
    return e;
}

EngineEvent EngineEvent::confirmation_requested(std::string confirmation_token_,
                                                std::string tool_name_,
                                                std::string summary,
                                                bool changes_state_,
                                                std::string preview_json_) {
    EngineEvent e;
    e.kind = EngineEventKind::ConfirmationRequested;
    e.confirmation_token = std::move(confirmation_token_);
    e.tool_name     = std::move(tool_name_);
    e.text          = std::move(summary);
    e.changes_state = changes_state_;
    e.preview_json  = std::move(preview_json_);
    return e;
}

EngineEvent EngineEvent::cancelled() {
    EngineEvent e;
    e.kind = EngineEventKind::Cancelled;
    return e;
}

EngineEvent EngineEvent::error(EngineErrorStage stage, std::string message) {
    EngineEvent e;
    e.kind = EngineEventKind::Error;
    e.error_stage = stage;
    e.text = std::move(message);
    return e;
}

EngineEvent EngineEvent::done(std::string final_message, bool ok_, bool was_cancelled_) {
    EngineEvent e;
    e.kind = EngineEventKind::Done;
    e.text = std::move(final_message);
    e.ok = ok_;
    e.was_cancelled = was_cancelled_;
    return e;
}

} // namespace arnday
