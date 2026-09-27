// SPDX-License-Identifier: MIT
//
// engine_bridge.cpp — see header for full architectural contract.

#include "arnday/qt/engine_bridge.hpp"

#include <algorithm>
#include <utility>
#include <vector>

#include <QByteArray>

#include "arnday/provider_kind.hpp"

namespace arnday {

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
        emitError(EngineErrorStage::Other,
                  std::string("Settings load failed: ") + err);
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
        emitError(EngineErrorStage::Other,
                  std::string("Settings save failed: ") + err);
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
    // Replacement is intentionally explicit. AssistantEngine shutdown closes
    // its EventBus permanently, so provider/model changes receive a new engine,
    // worker, AgentSession, provider, and EventBus.
    deactivateEngine();

    const ProviderId pid = provider_id_from_string(settings_.selected_provider);

    EngineConfig cfg;
    cfg.provider_id       = pid;
    cfg.core_provider_type = to_core_provider_type(pid);
    cfg.secret_id          = secret_id_for(pid);
    cfg.model_id           = settings_.selected_model;

    // Lazy-create the secret store. (Slice 1 already wires this; we re-use
    // the same factory so we never accidentally invent a second credential
    // store.)
    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }

    if (pid == ProviderId::mock) {
        cfg.provider_override = provider_factory_
            ? provider_factory_(pid) : produce_mock_provider();
    } else {
        if (!secret_store_) {
            emitError(EngineErrorStage::ProviderConfiguration,
                      "No secure secret-store backend is available on this platform.");
            return;
        }
        if (!secret_store_->has_secret(cfg.secret_id)) {
            emitError(EngineErrorStage::ProviderConfiguration,
                      std::string("No API key stored for provider '")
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
    emit lastErrorChanged();
    engine_ = std::make_unique<AssistantEngine>(std::move(cfg));
    if (!engine_->start()) {
        engine_.reset();
        emitError(EngineErrorStage::ProviderConfiguration,
                  "Failed to start engine worker thread.");
        return;
    }
    refreshApiKeyConfigured();
}

void EngineBridge::deactivateEngine() {
    if (engine_) {
        engine_->shutdown();
        engine_.reset();
    }
    const bool was_ready = ready_;
    const bool was_busy = busy_;
    ready_ = false;
    busy_ = false;
    provider_name_.clear();
    model_name_.clear();
    confirmation_pending_ = false;
    confirmation_summary_.clear();
    confirmation_tool_.clear();
    confirmation_changes_state_ = false;
    latest_pending_token_.clear();
    if (was_ready) emit readyChanged(false);
    if (was_busy) emit busyChanged(false);
    emit providerNameChanged();
    emit modelNameChanged();
    emit confirmationPendingChanged();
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

// ---------------------------------------------------------------------------
// Command surface
// ---------------------------------------------------------------------------
void EngineBridge::sendPrompt(const QString& text) {
    if (!engine_ || !ready_) {
        last_error_ = QStringLiteral("Engine is not ready yet.");
        emit lastErrorChanged();
        return;
    }
    const std::string trimmed = text.toStdString();
    if (trimmed.find_first_not_of(" \t\r\n") == std::string::npos) return;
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
    if (latest_pending_token_.isEmpty()) return;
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

// ---------------------------------------------------------------------------
// Provider / model / key
// ---------------------------------------------------------------------------
void EngineBridge::setSelectedProvider(const QString& id) {
    const ProviderId pid = provider_id_from_string(id.toStdString());
    if (provider_id_to_string(pid) != id.toStdString()) {
        emitError(EngineErrorStage::Other, "Unknown provider id: " + id.toStdString());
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
        emitError(EngineErrorStage::Other, "Unknown provider id.");
        return;
    }
    if (pid == ProviderId::mock) {
        emitError(EngineErrorStage::Other,
                  "The mock provider does not require an API key.");
        return;
    }
    if (!secret_store_) {
        secret_store_ = make_platform_secret_store();
    }
    if (!secret_store_) {
        emitError(EngineErrorStage::Other,
                  "No secure secret-store backend is available on this platform.");
        return;
    }
    QByteArray utf8 = text.toUtf8();
    std::string value(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    const auto status = secret_store_->store_secret(secret_id_for(pid), value);
    clear_secret_value(value);
    utf8.fill('\0');
    utf8.clear();
    if (status != SecretStoreStatus::Ok) {
        emitError(EngineErrorStage::Other,
                  std::string("Failed to store API key: ")
                  + secret_store_->last_error());
        return;
    }
    settings_.active_secret_id = secret_id_for(pid);
    saveSettings();
    refreshApiKeyConfigured();
    emit apiKeySaved();

    // If the user is configuring the currently-active provider, rebuild so
    // the engine picks up the new key immediately.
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
        emitError(EngineErrorStage::Other,
                  std::string("Failed to remove API key: ")
                  + secret_store_->last_error());
        return;
    }
    if (settings_.active_secret_id == secret_id_for(pid)) {
        settings_.active_secret_id.clear();
        saveSettings();
    }
    refreshApiKeyConfigured();
    emit apiKeyRemoved();

    // If the user is removing the key for the currently-active provider, the
    // engine must be rebuilt — the next rebuildEngineForCurrentConfig() will
    // see the missing key and emit a ProviderConfiguration Error.
    if (settings_.selected_provider == provider_id_to_string(pid)) {
        rebuildEngineForCurrentConfig();
    }
}

void EngineBridge::refreshApiKeyConfigured() {
    const ProviderId pid = provider_id_from_string(settings_.selected_provider);
    if (pid == ProviderId::mock) {
        // Mock requires no key. We still expose apiKeyConfigured=true so
        // the UI can show "configured (mock)".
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

// ---------------------------------------------------------------------------
// Misc
// ---------------------------------------------------------------------------
void EngineBridge::emitError(EngineErrorStage stage, const std::string& message) {
    // Translate to a QML-facing Error event by pushing to the message bus,
    // mirroring the worker thread's error path so QML reacts identically.
    // The EngineBridge is GUI-thread; we go straight to the model + signals
    // so QML sees the message even when the engine isn't running.
    EngineEvent ev;
    ev.kind = EngineEventKind::Error;
    ev.error_stage = stage;
    ev.text = message;
    handleEvent(ev);
}

} // namespace arnday
