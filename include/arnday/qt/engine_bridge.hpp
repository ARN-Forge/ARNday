// SPDX-License-Identifier: MIT
//
// engine_bridge.hpp — the Qt-facing boundary between QML and AssistantEngine.
//
// Owning model for the GUI process:
//   * EngineBridge  — QObject, this file. Owns AssistantEngine, ChatMessageModel,
//                     QTimer-based event drainer, secret-store handle, persisted
//                     Settings, and the single "is the engine busy" flag surfaced
//                     to QML.
//   * AssistantEngine — created on the GUI thread; the engine itself spawns
//                       its worker thread internally via start(). EngineBridge
//                       owns the lifetime and replaces it when the user
//                       changes provider or model settings.
//   * ChatMessageModel — created here, exposed to QML as `chatModel`.
//   * ISecretStore — used only for `saveApiKeyFor`, `removeApiKeyFor`,
//                    and per-provider `apiKeyConfiguredFor` queries. The
//                    secret value never crosses back into the GUI.
//
// QML contract (Slice 4):
//   Properties: ready, busy, currentAssistantText, activityText, lastError,
//               confirmationPending, confirmationSummary, confirmationTool,
//               confirmationChangesState,
//               selectedProvider, selectedModel,
//               apiKeyConfigured (legacy per-current-provider indicator)
//   Invokables: sendPrompt(QString), cancel(), resetConversation(),
//               answerConfirmation(bool),
//               setSelectedProvider(QString),
//               setSelectedModel(QString),
//               saveApiKeyFor(QString providerId, QString text),
//               removeApiKeyFor(QString providerId),
//               apiKeyConfiguredFor(QString providerId) -> bool,
//               refreshApiKeyConfigured()
//   Signals:    userMessageAccepted, assistantMessageStarted, assistantToken,
//               assistantMessageFinished, activityChanged, errorOccurred,
//               confirmationRequested, confirmationResolved, conversationReset,
//               selectedProviderChanged, selectedModelChanged,
//               apiKeyConfiguredChanged, readyChanged, busyChanged,
//               apiKeySaved, apiKeyRemoved.
//
// Secret boundary:
//   * saveApiKeyFor(text) takes a QString from the password QML input,
//     converts to std::string, passes straight to the secret store, and
//     immediately clears the local copy via clear_secret_value().
//   * removeApiKeyFor(text) is a metadata-only op; the secret value is
//     never touched.
//   * apiKeyConfiguredFor returns bool ONLY; the plaintext value is never
//     readable through any EngineBridge / QML API.
//   * Settings contains only opaque secret identifiers, never key material.

#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/event_bus.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/secret_store.hpp"
#include "arnday/settings.hpp"

#include "message_model.hpp"

namespace arnday {

class EngineBridge : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool ready READ ready NOTIFY readyChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString currentAssistantText READ currentAssistantText
               NOTIFY currentAssistantTextChanged)
    Q_PROPERTY(QString activityText READ activityText NOTIFY activityTextChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    Q_PROPERTY(QString lastErrorCode READ lastErrorCode NOTIFY lastErrorChanged)
    Q_PROPERTY(bool confirmationPending READ confirmationPending
               NOTIFY confirmationPendingChanged)
    Q_PROPERTY(QString confirmationSummary READ confirmationSummary
               NOTIFY confirmationPendingChanged)
    Q_PROPERTY(QString confirmationTool READ confirmationTool
               NOTIFY confirmationPendingChanged)
    Q_PROPERTY(bool confirmationChangesState READ confirmationChangesState
               NOTIFY confirmationPendingChanged)
    Q_PROPERTY(QString providerName READ providerName NOTIFY providerNameChanged)
    Q_PROPERTY(QString modelName READ modelName NOTIFY modelNameChanged)
    Q_PROPERTY(QString selectedProvider READ selectedProvider
               NOTIFY selectedProviderChanged)
    Q_PROPERTY(QString selectedModel READ selectedModel
               NOTIFY selectedModelChanged)
    Q_PROPERTY(bool apiKeyConfigured READ apiKeyConfigured
               NOTIFY apiKeyConfiguredChanged)
    Q_PROPERTY(QStringList availableProviders READ availableProviders CONSTANT)

public:
    using ProviderFactory = std::function<
        std::shared_ptr<arn::core::IModelProvider>(ProviderId)>;

    explicit EngineBridge(QObject* parent = nullptr);
    EngineBridge(std::shared_ptr<ISecretStore> secretStore,
                 std::filesystem::path settingsFile,
                 ProviderFactory providerFactory = {},
                 QObject* parent = nullptr);
    ~EngineBridge() override;

    // Lifecycle
    bool startWithConfiguredProvider();
    void shutdownEngine();

    // Property getters
    bool ready() const { return ready_; }
    bool busy() const { return busy_; }
    QString currentAssistantText() const { return current_assistant_text_; }
    QString activityText() const { return activity_text_; }
    QString lastError() const { return last_error_; }
    /// ARN Core ErrorCode name of the last engine error ("authentication",
    /// "network", ...), or empty for UI-side errors (M1/B7).
    QString lastErrorCode() const { return last_error_code_; }
    bool confirmationPending() const { return confirmation_pending_; }
    QString confirmationSummary() const { return confirmation_summary_; }
    QString confirmationTool() const { return confirmation_tool_; }
    bool confirmationChangesState() const { return confirmation_changes_state_; }
    QString providerName() const { return provider_name_; }
    QString modelName() const { return model_name_; }
    QString selectedProvider() const;
    QString selectedModel() const;
    bool apiKeyConfigured() const { return api_key_configured_; }
    QStringList availableProviders() const;

    // Expose the model to QML via property setter (settable from C++ side).
    ChatMessageModel* messages() const { return messages_; }

public slots:
    // Command surface for QML.
    void sendPrompt(const QString& text);
    void cancel();
    void resetConversation();
    void answerConfirmation(bool approved);

    // Provider / model selection.
    void setSelectedProvider(const QString& id);
    void setSelectedModel(const QString& model);

    // Per-provider secure credential lifecycle.
    void saveApiKeyFor(const QString& providerId, const QString& text);
    void removeApiKeyFor(const QString& providerId);

    /// True iff the secret store currently holds an API key for the given
    /// provider id (e.g. "gemini"). Never returns the key itself.
    bool apiKeyConfiguredFor(const QString& providerId);

    // Refresh the legacy single-bool apiKeyConfigured indicator. QML should
    // call this after saveApiKeyFor / removeApiKeyFor to update the UI
    // (the signals above also do this automatically; the slot is exposed
    // for code that needs to re-query, e.g. on Settings page open).
    void refreshApiKeyConfigured();

    // Narrow test-only observation surface. It exposes configuration metadata,
    // never credential contents.
    bool engineAvailableForTests() const noexcept { return engine_ != nullptr; }
    const EngineConfig* engineConfigForTests() const noexcept {
        return engine_ ? &engine_->config() : nullptr;
    }
    /// Id of the turn currently shown as busy (0 = none).
    std::uint64_t activeTurnForTests() const noexcept { return active_turn_; }
    /// Messages of a conversation waiting to be restored into the next engine.
    std::size_t carriedMessagesForTests() const noexcept {
        return carried_conversation_ ? carried_conversation_->messages.size() : 0;
    }
    /// Token of the confirmation card currently shown (empty = none).
    QString pendingConfirmationTokenForTests() const { return latest_pending_token_; }

signals:
    void readyChanged(bool ready);
    void busyChanged(bool busy);
    void currentAssistantTextChanged();
    void activityTextChanged();
    void lastErrorChanged();
    void confirmationPendingChanged();
    void providerNameChanged();
    void modelNameChanged();
    void selectedProviderChanged();
    void selectedModelChanged();
    void apiKeyConfiguredChanged();

    void userMessageAccepted(const QString& text);
    void assistantMessageStarted();
    void assistantToken(const QString& delta);
    void assistantMessageFinished();
    void activityChanged(const QString& text);
    void errorOccurred(const QString& text);
    void confirmationRequested();
    void confirmationResolved();
    void conversationReset();
    void apiKeySaved();
    void apiKeyRemoved();

private:
    void drainEvents();
    void handleEvent(const EngineEvent& e);
    void loadSettings();
    bool saveSettings();
    void rebuildEngineForCurrentConfig();
    void deactivateEngine();
    /// UI-side problem (settings, secret store, missing key, ...). Shown to
    /// the user; never touches the active turn, the busy flag or messages (M1/B6).
    void reportUiError(const std::string& message);
    /// Engine Error event: shown with its code; also never ends a turn —
    /// only the turn's Done does (M1/B6).
    void showEngineError(const EngineEvent& e);
    void clearConfirmationCard();
    /// The active turn ended (Done): finalize or fail the bubble, and mark the
    /// user message as outside the context when ARN Core rolled the turn back.
    void finishActiveTurn(bool ok, bool cancelled, const QString& finalText);

    // EngineBridge owns the engine exclusively.
    std::unique_ptr<AssistantEngine> engine_;
    std::shared_ptr<ISecretStore> secret_store_;
    std::filesystem::path settings_file_;
    ProviderFactory provider_factory_;
    ChatMessageModel* messages_{nullptr};

    // Persisted configuration. Mirrors settings.json on disk.
    Settings settings_;

    // State mirrored to QML.
    bool ready_{false};
    bool busy_{false};
    QString current_assistant_text_;
    QString activity_text_;
    QString last_error_;
    bool confirmation_pending_{false};
    QString confirmation_summary_;
    QString confirmation_tool_;
    bool confirmation_changes_state_{false};
    QString provider_name_;
    QString model_name_;
    bool api_key_configured_{false};

    // Holds the latest pending confirmation token captured from
    // ConfirmationRequested and consumed by answerConfirmation. QML never
    // sees this value; we keep it server-side to satisfy Slice 2's
    // ConfirmationGate nonce requirement.
    QString latest_pending_token_;

    // M1: the turn currently displayed as busy (id from submit_prompt) and the
    // row of its user message. Events of other turns never change the UI's
    // busy / streaming state.
    std::uint64_t active_turn_{0};
    int active_user_row_{-1};
    QString last_error_code_;

    // M1/B1: conversation carried from a replaced engine into the next one.
    // Kept until a new engine reports it restored (Ready.restored_messages),
    // so a failed reconfiguration (e.g. missing key) does not lose it.
    std::optional<arn::core::Conversation> carried_conversation_;

    QTimer drain_timer_;
};

} // namespace arnday
