// SPDX-License-Identifier: MIT
//
// engine_bridge.cpp — see header for full architectural contract.
//
// M1 rules implemented here:
//   * A turn is owned by its id (submit_prompt). Only the engine's Done for
//     that id ends it in the UI. Errors — engine errors and UI-side errors
//     alike — are displayed but never end a turn, unlock the composer or
//     change a message (B6).
//   * A cancelled/failed turn is rolled back by ARN Core; its user message is
//     marked "excluded" so the visible chat matches the model's context (B1).
//   * Replacing the engine (provider / model / key change) carries the
//     conversation into the new engine (B1).
//   * The confirmation card lives exactly as long as the confirmation:
//     ConfirmationRequested .. ConfirmationResolved (or the turn's Done) (B3).
//   * Engine errors are shown with their ARN Core error code (B7).

#include "arnday/qt/engine_bridge.hpp"

#include <algorithm>
#include <utility>
#include <vector>

#include <QByteArray>

#include "arnday/provider_kind.hpp"

namespace arnday {

namespace {

/// Short, user-facing explanation for an ARN Core error code (M1/B7).
QString describe_error_code(const std::string& code) {
    if (code == "authentication")        return QStringLiteral("The API key is missing or was rejected.");
    if (code == "permission_denied")     return QStringLiteral("Not permitted.");
    if (code == "rate_limited")          return QStringLiteral("Too many requests; try again shortly.");
    if (code == "quota_exceeded")        return QStringLiteral("The provider quota or credit is exhausted.");
    if (code == "context_overflow")      return QStringLiteral("The conversation is too long for this model.");
    if (code == "network")               return QStringLiteral("Network problem while contacting the provider.");
    if (code == "timeout")               return QStringLiteral("The provider did not respond in time.");
    if (code == "invalid_request")       return QStringLiteral("The provider rejected the request.");
    if (code == "provider_error")        return QStringLiteral("The provider reported an error.");
    if (code == "invalid_response")      return QStringLiteral("The provider sent an unreadable answer.");
    if (code == "model_unavailable")     return QStringLiteral("The selected model is not available.");
    if (code == "invalid_configuration") return QStringLiteral("The provider is not configured correctly.");
    if (code == "resource_exhausted")    return QStringLiteral("A limit was reached.");
    if (code == "invalid_argument" || code == "invalid_data") return QStringLiteral("Invalid data.");
    return {};
}

} // namespace

EngineBridge::EngineBridge(QObject* parent)
    : EngineBridge({}, PlatformServices{}.settings_file(), {}, parent) {}

EngineBridge::EngineBridge(std::shared_ptr<ISecretStore> secretStore,
                           std::filesystem::path settingsFile,
                           ProviderFactory providerFactory,
                           QObject* parent)
    : QObject(parent),
      secret_store_(std::move(secretStore)),
      settings_file_(std::move(settingsFile)),
      provider_factory_(std::move(providerFactory)) {
    messages_ = new ChatMessageModel(this);

    drain_timer_.setInterval(50); // ~20 fps drain
    drain_timer_.setSingleShot(false);
    connect(&drain_timer_, &QTimer::timeout, this, &EngineBridge::drainEvents);
}

EngineBridge::~EngineBridge() {
    shutdownEngine();
}

// ---------------------------------------------------------------------------
// Settings helpers
// ---------------------------------------------------------------------------
void EngineBridge::loadSettings() {
    std::string err;
    settings_ = Settings::load(settings_file_, &err);
    if (!err.empty()) {
        reportUiError(std::string("Settings load failed: ") + err);
    }
    const ProviderId parsed = provider_id_from_string(settings_.selected_provider);
    settings_.selected_provider = provider_id_to_string(parsed);
    if (settings_.migrated_from_legacy) {
        settings_.migrated_from_legacy = false;
        saveSettings();
    }
}

bool EngineBridge::saveSettings() {
    if (settings_file_.empty()) {
        return false;
    }
    std::string err;
    const bool ok = arnday::save(settings_, settings_file_, &err);
    if (!ok) {
        reportUiError(std::string("Settings save failed: ") + err);
    }
    return ok;
}

QString EngineBridge::selectedProvider() const {
    return QString::fromStdString(settings_.selected_provider);
}

QString EngineBridge::selectedModel() const {
    return QString::fromStdString(settings_.selected_model);
}

QStringList EngineBridge::availableProviders() const {
    QStringList out;
    for (auto p : selectable_providers()) {
        out << QString::fromStdString(std::string{provider_id_to_string(p)});
    }
    return out;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
bool EngineBridge::startWithConfiguredProvider() {
    if (engine_) return true;

    loadSettings();
    drain_timer_.start();
    rebuildEngineForCurrentConfig();
    // An incomplete production configuration is a valid GUI state: Settings
    // must remain available so the user can add the missing credential.
    return true;
}

void EngineBridge::rebuildEngineForCurrentConfig() {
    // AssistantEngine shutdown closes its EventBus permanently, so provider /
    // model changes receive a new engine, worker, AgentSession and EventBus.
    // The conversation itself is carried over (M1/B1): deactivateEngine()
    // collects it from the old engine; the new one imports it.
    deactivateEngine();

    const ProviderId pid = provider_id_from_string(settings_.selected_provider);

    EngineConfig cfg;
    cfg.provider_id        = pid;
    cfg.core_provider_type = to_core_provider_type(pid);
    cfg.secret_id          = secret_id_for(pid);
    cfg.model_id           = settings_.selected_model;
    // Copy: the bridge keeps it until the new engine reports it restored.
    cfg.initial_conversation = carried_conversation_;

    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }

    if (pid == ProviderId::mock) {
        cfg.provider_override = provider_factory_
            ? provider_factory_(pid) : produce_mock_provider();
    } else {
        if (!secret_store_) {
            reportUiError("No secure secret-store backend is available on this platform.");
            return;
        }
        if (!secret_store_->has_secret(cfg.secret_id)) {
            reportUiError(std::string("No API key stored for provider '")
                          + std::string{provider_id_to_string(pid)}
                          + "'. Open Settings to add one.");
            refreshApiKeyConfigured();
            return;
        }
        cfg.secret_store = secret_store_;
        if (provider_factory_) {
            cfg.provider_override = provider_factory_(pid);
        }
    }

    last_error_.clear();
    last_error_code_.clear();
    emit lastErrorChanged();
    engine_ = std::make_unique<AssistantEngine>(std::move(cfg));
    if (!engine_->start()) {
        engine_.reset();
        reportUiError("Failed to start engine worker thread.");
        return;
    }
    refreshApiKeyConfigured();
}

void EngineBridge::deactivateEngine() {
    if (engine_) {
        // Stops the active turn (if any) and joins the worker. Its last events
        // (Cancelled / Done of an interrupted turn) are still applied, so the
        // interrupted turn is shown as cancelled, not left streaming.
        engine_->shutdown();
        drainEvents();
        // M1/B1: keep the conversation for the next engine. Not overwritten when
        // the old engine never configured (then it has nothing to give back).
        if (auto conversation = engine_->take_conversation()) {
            carried_conversation_ = std::move(conversation);
        }
        engine_.reset();
    }
    // A turn whose Done never arrived (engine failed to start) must not keep
    // the composer locked.
    if (active_turn_ != 0) finishActiveTurn(false, true, {});

    const bool was_ready = ready_;
    ready_ = false;
    provider_name_.clear();
    model_name_.clear();
    clearConfirmationCard();
    if (was_ready) emit readyChanged(false);
    emit providerNameChanged();
    emit modelNameChanged();
}

void EngineBridge::shutdownEngine() {
    drain_timer_.stop();
    deactivateEngine();
}

// ---------------------------------------------------------------------------
// Drainer
// ---------------------------------------------------------------------------
void EngineBridge::drainEvents() {
    if (!engine_) return;
    std::vector<EngineEvent> batch;
    engine_->drain_events(batch);
    for (const auto& e : batch) {
        handleEvent(e);
    }
}

void EngineBridge::handleEvent(const EngineEvent& e) {
    // Turn-scoped events of a turn that is not the displayed one (for example
    // the tail of a turn already finished in the UI) never touch the UI state.
    const bool of_active_turn = e.turn_id != 0 && e.turn_id == active_turn_;

    switch (e.kind) {
    case EngineEventKind::Ready: {
        provider_name_ = QString::fromStdString(e.provider_name);
        model_name_    = QString::fromStdString(e.active_model);
        ready_         = true;
        // M1/B1: the carried conversation now lives in the new session.
        if (carried_conversation_
            && (e.restored_messages > 0 || carried_conversation_->messages.empty())) {
            carried_conversation_.reset();
        }
        emit providerNameChanged();
        emit modelNameChanged();
        emit readyChanged(true);
        break;
    }
    case EngineEventKind::Token: {
        if (!of_active_turn) break;
        const QString delta = QString::fromStdString(e.text);
        current_assistant_text_.append(delta);
        messages_->appendAssistantToken(delta);
        emit currentAssistantTextChanged();
        emit assistantToken(delta);
        break;
    }
    case EngineEventKind::Progress: {
        activity_text_ = QString::fromStdString(e.text);
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break;
    }
    case EngineEventKind::ToolStarted: {
        if (!of_active_turn) break;
        activity_text_ = QStringLiteral("Running tool: %1")
                             .arg(QString::fromStdString(e.tool_name));
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break;
    }
    case EngineEventKind::ToolFinished: {
        if (!of_active_turn) break;
        const QString name = QString::fromStdString(e.tool_name);
        if (e.tool_status == "completed") {
            activity_text_ = QStringLiteral("Tool finished: %1").arg(name);
        } else if (e.tool_status == "canceled") {
            activity_text_ = QStringLiteral("Tool cancelled: %1").arg(name);
        } else {
            activity_text_ = QStringLiteral("Tool failed: %1 (%2)")
                                 .arg(name, QString::fromStdString(e.text));
        }
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break;
    }
    case EngineEventKind::ConfirmationRequested: {
        if (!of_active_turn) break;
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
    case EngineEventKind::ConfirmationResolved: {
        // M1/B3: the card disappears for every outcome, including timeout and
        // cancellation (before M1 it stayed on screen).
        if (QString::fromStdString(e.confirmation_token) == latest_pending_token_) {
            clearConfirmationCard();
            if (e.confirmation_outcome == "timeout" || e.confirmation_outcome == "canceled") {
                activity_text_ = e.confirmation_outcome == "timeout"
                    ? QStringLiteral("Confirmation timed out: %1").arg(QString::fromStdString(e.tool_name))
                    : QStringLiteral("Confirmation cancelled: %1").arg(QString::fromStdString(e.tool_name));
                emit activityTextChanged();
                emit activityChanged(activity_text_);
            }
        }
        break;
    }
    case EngineEventKind::Cancelled: {
        if (!of_active_turn) break;
        activity_text_ = QStringLiteral("Cancelled");
        emit activityTextChanged();
        emit activityChanged(activity_text_);
        break; // the turn ends with its Done
    }
    case EngineEventKind::Error: {
        showEngineError(e);
        if (e.error_stage == EngineErrorStage::Conversation) {
            // M1/B1: the previous conversation could not be carried over. The
            // new session starts empty; say so instead of pretending the model
            // still sees the old messages.
            carried_conversation_.reset();
            messages_->markAllExcluded();
            messages_->appendSystemMessage(QStringLiteral(
                "The previous conversation could not be restored for the new model; "
                "it continues without that context."));
        }
        break;
    }
    case EngineEventKind::Done: {
        if (!of_active_turn) break;
        finishActiveTurn(e.ok, e.was_cancelled, QString::fromStdString(e.text));
        break;
    }
    }
}

void EngineBridge::finishActiveTurn(bool ok, bool cancelled, const QString& finalText) {
    if (ok && !cancelled) {
        current_assistant_text_ = finalText;
        messages_->finalizeAssistantMessage();
    } else {
        // ARN Core rolled the turn back: neither the question nor the partial
        // answer is in the model's context any more.
        messages_->failAssistantMessage();
        messages_->markExcluded(active_user_row_);
        current_assistant_text_.clear();
    }
    clearConfirmationCard();
    active_turn_ = 0;
    active_user_row_ = -1;
    busy_ = false;
    emit currentAssistantTextChanged();
    emit busyChanged(false);
    emit assistantMessageFinished();
}

void EngineBridge::showEngineError(const EngineEvent& e) {
    const QString detail = QString::fromStdString(e.text);
    const QString friendly = describe_error_code(e.error_code);
    last_error_code_ = QString::fromStdString(e.error_code);
    last_error_ = friendly.isEmpty()
        ? QStringLiteral("[%1] %2").arg(QString::fromLatin1(to_string(e.error_stage)), detail)
        : QStringLiteral("%1 (%2: %3)").arg(friendly, last_error_code_, detail);
    emit lastErrorChanged();
    emit errorOccurred(last_error_);
}

void EngineBridge::reportUiError(const std::string& message) {
    last_error_ = QString::fromStdString(message);
    last_error_code_.clear();
    emit lastErrorChanged();
    emit errorOccurred(last_error_);
}

void EngineBridge::clearConfirmationCard() {
    const bool was_pending = confirmation_pending_;
    confirmation_pending_ = false;
    confirmation_summary_.clear();
    confirmation_tool_.clear();
    confirmation_changes_state_ = false;
    latest_pending_token_.clear();
    if (was_pending) {
        emit confirmationPendingChanged();
        emit confirmationResolved();
    }
}

// ---------------------------------------------------------------------------
// Command surface
// ---------------------------------------------------------------------------
void EngineBridge::sendPrompt(const QString& text) {
    if (!engine_ || !ready_) {
        last_error_ = QStringLiteral("Engine is not ready yet.");
        last_error_code_.clear();
        emit lastErrorChanged();
        return;
    }
    const std::string trimmed = text.toStdString();
    if (trimmed.find_first_not_of(" \t\r\n") == std::string::npos) return;
    if (busy_) {
        last_error_ = QStringLiteral("A response is already in progress; "
                                     "use Cancel first.");
        last_error_code_.clear();
        emit lastErrorChanged();
        return;
    }

    const std::uint64_t turn = engine_->submit_prompt(trimmed);
    if (turn == 0) {
        reportUiError("The engine is not accepting prompts.");
        return;
    }
    active_turn_ = turn;
    active_user_row_ = messages_->appendUserMessage(text);
    emit userMessageAccepted(text);

    messages_->beginAssistantMessage();
    current_assistant_text_.clear();
    busy_ = true;
    emit currentAssistantTextChanged();
    emit assistantMessageStarted();
    emit busyChanged(true);
}

void EngineBridge::cancel() {
    if (!engine_) return;
    engine_->request_cancel();
}

void EngineBridge::resetConversation() {
    if (!engine_) {
        // Still forget a carried conversation: "New chat" must not resurrect it.
        carried_conversation_.reset();
        messages_->clearAll();
        emit conversationReset();
        return;
    }
    engine_->submit_reset();
    carried_conversation_.reset();
    messages_->clearAll();
    active_user_row_ = -1;
    current_assistant_text_.clear();
    last_error_.clear();
    last_error_code_.clear();
    clearConfirmationCard();
    emit currentAssistantTextChanged();
    emit lastErrorChanged();
    emit conversationReset();
}

void EngineBridge::answerConfirmation(bool approved) {
    if (!engine_ || !confirmation_pending_) return;
    if (latest_pending_token_.isEmpty()) return;
    const bool accepted = engine_->submit_answer_confirmation(
        latest_pending_token_.toStdString(), approved);
    // M1/B3: accepted or not, this card is finished. A refused answer means
    // the confirmation already ended (timeout / cancel); that is not an error
    // of the turn and must not end it.
    clearConfirmationCard();
    if (!accepted) {
        activity_text_ = QStringLiteral("That confirmation is no longer pending.");
        emit activityTextChanged();
        emit activityChanged(activity_text_);
    }
}

// ---------------------------------------------------------------------------
// Provider / model / key
// ---------------------------------------------------------------------------
void EngineBridge::setSelectedProvider(const QString& id) {
    const ProviderId pid = provider_id_from_string(id.toStdString());
    if (provider_id_to_string(pid) != id.toStdString()) {
        reportUiError("Unknown provider id: " + id.toStdString());
        return;
    }
    if (settings_.selected_provider == provider_id_to_string(pid)) {
        return; // no-op
    }
    settings_.selected_provider = provider_id_to_string(pid);
    settings_.selected_model.clear();
    settings_.active_secret_id = provider_requires_api_key(pid)
        && secret_store_ && secret_store_->has_secret(secret_id_for(pid))
        ? secret_id_for(pid) : std::string{};
    saveSettings();
    emit selectedProviderChanged();
    emit selectedModelChanged();
    rebuildEngineForCurrentConfig();
}

void EngineBridge::setSelectedModel(const QString& model) {
    settings_.selected_model = model.toStdString();
    saveSettings();
    emit selectedModelChanged();
    rebuildEngineForCurrentConfig();
}

void EngineBridge::saveApiKeyFor(const QString& providerId, const QString& text) {
    if (text.isEmpty()) return;
    const ProviderId pid = provider_id_from_string(providerId.toStdString());
    if (provider_id_to_string(pid) != providerId.toStdString()) {
        reportUiError("Unknown provider id.");
        return;
    }
    if (pid == ProviderId::mock) {
        reportUiError("The mock provider does not require an API key.");
        return;
    }
    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }
    if (!secret_store_) {
        reportUiError("No secure secret-store backend is available on this platform.");
        return;
    }
    QByteArray utf8 = text.toUtf8();
    std::string value(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    const auto status = secret_store_->store_secret(secret_id_for(pid), value);
    clear_secret_value(value);
    utf8.fill('\0');
    utf8.clear();
    if (status != SecretStoreStatus::Ok) {
        reportUiError(std::string("Failed to store API key: ") + secret_store_->last_error());
        return;
    }
    settings_.active_secret_id = secret_id_for(pid);
    saveSettings();
    refreshApiKeyConfigured();
    emit apiKeySaved();

    // If the user is configuring the currently-active provider, rebuild so
    // the engine picks up the new key immediately (conversation carried over).
    if (settings_.selected_provider == provider_id_to_string(pid)) {
        rebuildEngineForCurrentConfig();
    }
}

void EngineBridge::removeApiKeyFor(const QString& providerId) {
    const ProviderId pid = provider_id_from_string(providerId.toStdString());
    if (provider_id_to_string(pid) != providerId.toStdString()
        || pid == ProviderId::mock) {
        return;
    }
    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }
    if (!secret_store_) {
        refreshApiKeyConfigured();
        return;
    }
    const auto status = secret_store_->delete_secret(secret_id_for(pid));
    if (status != SecretStoreStatus::Ok) {
        reportUiError(std::string("Failed to remove API key: ") + secret_store_->last_error());
        return;
    }
    if (settings_.active_secret_id == secret_id_for(pid)) {
        settings_.active_secret_id.clear();
        saveSettings();
    }
    refreshApiKeyConfigured();
    emit apiKeyRemoved();

    // Removing the active provider's key: rebuild. The conversation is kept
    // (carried) and restored once a usable configuration exists again.
    if (settings_.selected_provider == provider_id_to_string(pid)) {
        rebuildEngineForCurrentConfig();
    }
}

void EngineBridge::refreshApiKeyConfigured() {
    const ProviderId pid = provider_id_from_string(settings_.selected_provider);
    if (pid == ProviderId::mock) {
        api_key_configured_ = true;
    } else if (secret_store_) {
        api_key_configured_ = secret_store_->has_secret(secret_id_for(pid));
    } else {
        api_key_configured_ = false;
    }
    emit apiKeyConfiguredChanged();
}

bool EngineBridge::apiKeyConfiguredFor(const QString& providerId) {
    const ProviderId pid = provider_id_from_string(providerId.toStdString());
    if (pid == ProviderId::mock) return true;
    if (!secret_store_) secret_store_ = make_platform_secret_store();
    if (!secret_store_) return false;
    return secret_store_->has_secret(secret_id_for(pid));
}

} // namespace arnday
