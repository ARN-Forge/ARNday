// SPDX-License-Identifier: MIT
//
// engine_bridge.cpp — see header for full architectural contract.

#include "arnday/qt/engine_bridge.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace arnday {

namespace {

// Mock script used when the GUI is launched without a real provider.
// Kept in an anonymous namespace so it cannot be referenced from elsewhere.
testing::MockConfig build_gui_mock_config() {
    testing::MockConfig cfg;
    cfg.provider_name = "MockProvider";
    cfg.model_list    = {"mock-chat", "mock-note"};
    cfg.preferred     = "mock-chat";
    cfg.script = {
        // Default reply for ordinary prompts.
        testing::MockTurnStep{
            testing::MockTurnStep::Kind::ReplyText,
            "Hello from the offline mock provider. Try asking me to remember something."
        }
    };
    return cfg;
}

} // namespace

EngineBridge::EngineBridge(QObject* parent) : QObject(parent) {
    messages_ = new ChatMessageModel(this);

    drain_timer_.setInterval(50); // ~20 fps drain; low CPU, low latency.
    drain_timer_.setSingleShot(false);
    connect(&drain_timer_, &QTimer::timeout, this, &EngineBridge::drainEvents);

    // Slice 3 GUI always uses Gemini's ARNday secret id as the active secret
    // reference for the "API key configured?" indicator. We do NOT load any
    // secret material into the GUI; we only call has_secret() to know
    // whether the user has previously stored one. The mock provider makes the
    // engine never actually consult this id.
    active_secret_id_ = QString::fromStdString(secret_id_for(ProviderId::gemini));
}

EngineBridge::~EngineBridge() {
    shutdownEngine();
}

bool EngineBridge::startWithMockProvider() {
    if (engine_) return true; // idempotent

    EngineConfig cfg;
    cfg.provider_override = std::make_shared<testing::MockModelProvider>(
        build_gui_mock_config());

    engine_ = std::make_unique<AssistantEngine>(std::move(cfg));
    if (!engine_->start()) {
        engine_.reset();
        last_error_ = QStringLiteral("Failed to start engine worker thread.");
        emit lastErrorChanged();
        return false;
    }

    drain_timer_.start();
    return true;
}

void EngineBridge::shutdownEngine() {
    if (!engine_) return;
    drain_timer_.stop();
    engine_->shutdown();
    engine_.reset();

    ready_ = false;
    busy_ = false;
    emit readyChanged(ready_);
    emit busyChanged(busy_);
}

void EngineBridge::drainEvents() {
    if (!engine_) return;
    std::vector<EngineEvent> batch;
    engine_->drain_events(batch);
    for (const auto& e : batch) {
        handleEvent(e);
    }
}

void EngineBridge::handleEvent(const EngineEvent& e) {
    switch (e.kind) {
    case EngineEventKind::Ready: {
        provider_name_ = QString::fromStdString(e.provider_name);
        model_name_    = QString::fromStdString(e.active_model);
        ready_         = true;
        emit providerNameChanged();
        emit modelNameChanged();
        emit readyChanged(true);
        break;
    }
    case EngineEventKind::Token: {
        current_assistant_text_.append(QString::fromStdString(e.text));
        messages_->appendAssistantToken(QString::fromStdString(e.text));
        emit currentAssistantTextChanged();
        emit assistantToken(QString::fromStdString(e.text));
        break;
    }
    case EngineEventKind::Progress: {
        activity_text_ = QString::fromStdString(e.text);
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break;
    }
    case EngineEventKind::ToolStarted: {
        activity_text_ = QStringLiteral("Running tool: %1")
                             .arg(QString::fromStdString(e.tool_name));
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break;
    }
    case EngineEventKind::ToolFinished: {
        activity_text_ = e.ok
            ? QStringLiteral("Tool finished: %1")
                  .arg(QString::fromStdString(e.tool_name))
            : QStringLiteral("Tool failed: %1 (%2)")
                  .arg(QString::fromStdString(e.tool_name))
                  .arg(QString::fromStdString(e.text));
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break;
    }
    case EngineEventKind::ConfirmationRequested: {
        confirmation_pending_        = true;
        confirmation_summary_        = QString::fromStdString(e.text);
        confirmation_tool_           = QString::fromStdString(e.tool_name);
        confirmation_changes_state_  = e.changes_state;
        latest_pending_token_        = QString::fromStdString(e.confirmation_token);
        activity_text_               = QStringLiteral("Confirmation required: %1")
                                          .arg(confirmation_tool_);
        emit confirmationPendingChanged();
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        emit confirmationRequested();
        break;
    }
    case EngineEventKind::Cancelled: {
        busy_ = false;
        messages_->failAssistantMessage();
        current_assistant_text_.clear();
        emit busyChanged(false);
        emit currentAssistantTextChanged();
        emit assistantMessageFinished();
        break;
    }
    case EngineEventKind::Error: {
        last_error_ = QStringLiteral("[%1] %2")
            .arg(QString::fromStdString(to_string(e.error_stage)))
            .arg(QString::fromStdString(e.text));
        busy_ = false;
        messages_->failAssistantMessage();
        current_assistant_text_.clear();
        emit lastErrorChanged();
        emit busyChanged(false);
        emit currentAssistantTextChanged();
        emit errorOccurred(last_error_);
        emit assistantMessageFinished();
        break;
    }
    case EngineEventKind::Done: {
        busy_ = false;
        if (!e.was_cancelled && e.ok) {
            // Done message text replaces current_assistant_text_ for clarity.
            current_assistant_text_ = QString::fromStdString(e.text);
            emit currentAssistantTextChanged();
        }
        messages_->finalizeAssistantMessage();
        emit busyChanged(false);
        emit assistantMessageFinished();
        break;
    }
    }
}

// ---------- command surface ----------------------------------------------------

void EngineBridge::sendPrompt(const QString& text) {
    if (!engine_ || !ready_) {
        last_error_ = QStringLiteral("Engine is not ready yet.");
        emit lastErrorChanged();
        return;
    }
    const std::string trimmed = text.toStdString();
    if (trimmed.find_first_not_of(" \t\r\n") == std::string::npos) {
        // Empty / whitespace-only: ignore.
        return;
    }
    if (busy_) {
        last_error_ = QStringLiteral("A response is already in progress; "
                                     "use Cancel first.");
        emit lastErrorChanged();
        return;
    }

    messages_->appendUserMessage(text);
    emit userMessageAccepted(text);

    messages_->beginAssistantMessage();
    current_assistant_text_.clear();
    busy_ = true;
    emit currentAssistantTextChanged();
    emit assistantMessageStarted();
    emit busyChanged(true);

    engine_->submit_prompt(trimmed);
}

void EngineBridge::cancel() {
    if (!engine_) return;
    engine_->request_cancel();
}

void EngineBridge::resetConversation() {
    if (!engine_) return;
    engine_->submit_reset();
    messages_->clearAll();
    current_assistant_text_.clear();
    last_error_.clear();
    confirmation_pending_ = false;
    confirmation_summary_.clear();
    confirmation_tool_.clear();
    confirmation_changes_state_ = false;
    emit currentAssistantTextChanged();
    emit lastErrorChanged();
    emit confirmationPendingChanged();
    emit conversationReset();
}

void EngineBridge::answerConfirmation(bool approved) {
    if (!engine_ || !confirmation_pending_) return;
    // The pending token is tracked on the C++ side through the gate; we
    // forward the answer via the engine's submit_answer_confirmation which
    // already handles the cross-thread answer path (see Slice 2).
    // We deliberately do NOT keep the token on the QML side. The bridge
    // tracks only the bool "pending" state and re-asks the engine to
    // resolve. The engine uses the latest pending token internally.
    //
    // For Slice 3 we instead forward the latest pending token by recording
    // it at the moment of request and replaying on answer. To stay
    // deterministic we expose the token indirectly via a private field —
    // but since the engine's stale-token guard will reject mismatched
    // tokens anyway, the simplest correct path is to just call
    // answer_confirmation with the LATEST token we observed.

    if (latest_pending_token_.isEmpty()) {
        // Should not happen if confirmation_pending_ is true, but guard
        // defensively.
        return;
    }
    engine_->submit_answer_confirmation(latest_pending_token_.toStdString(),
                                       approved);
    confirmation_pending_ = false;
    confirmation_summary_.clear();
    confirmation_tool_.clear();
    confirmation_changes_state_ = false;
    latest_pending_token_.clear();
    emit confirmationPendingChanged();
    emit confirmationResolved();
}

QString EngineBridge::activeSecretId() const {
    return active_secret_id_;
}

void EngineBridge::refreshApiKeyConfigured() {
    if (!secret_store_) {
        api_key_configured_ = false;
    } else {
        api_key_configured_ = secret_store_->has_secret(active_secret_id_.toStdString());
    }
    emit apiKeyConfiguredChanged();
}

void EngineBridge::saveApiKey(const QString& text) {
    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }
    if (!secret_store_) {
        last_error_ = QStringLiteral("No secure secret store is available on "
                                     "this platform.");
        emit lastErrorChanged();
        return;
    }
    std::string value = text.toStdString();
    const auto status = secret_store_->store_secret(
        active_secret_id_.toStdString(), value);
    // Scrub local copy immediately. The string inside the backend's DPAPI
    // envelope is its own concern; we never log it, never echo it, never
    // return it to QML.
    clear_secret_value(value);
    if (status != SecretStoreStatus::Ok) {
        last_error_ = QStringLiteral("Failed to store API key: %1")
            .arg(QString::fromStdString(secret_store_->last_error()));
        emit lastErrorChanged();
        return;
    }
    refreshApiKeyConfigured();
    emit apiKeySaved();
}

void EngineBridge::removeApiKey() {
    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }
    if (!secret_store_) {
        refreshApiKeyConfigured();
        return;
    }
    const auto status = secret_store_->delete_secret(active_secret_id_.toStdString());
    if (status != SecretStoreStatus::Ok) {
        last_error_ = QStringLiteral("Failed to remove API key: %1")
            .arg(QString::fromStdString(secret_store_->last_error()));
        emit lastErrorChanged();
        return;
    }
    refreshApiKeyConfigured();
    emit apiKeyRemoved();
}

} // namespace arnday
