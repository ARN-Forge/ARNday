// SPDX-License-Identifier: MIT
//
// engine_bridge.hpp — the Qt-facing boundary between QML and AssistantEngine.
//
// Owning model for the GUI process:
//   * EngineBridge  — QObject, this file. Owns AssistantEngine, ChatMessageModel,
//                     QTimer-based event drainer, secret-store handle, and the
//                     single "is the engine busy" flag surfaced to QML.
//   * AssistantEngine — created on the GUI thread; the engine itself spawns
//                       its worker thread internally via start(). EngineBridge
//                       owns the lifetime.
//   * ChatMessageModel — created here, exposed to QML as `chatModel`.
//   * ISecretStore — used only for `saveApiKey` / `removeApiKey` and the
//                    `apiKeyConfigured` check; the secret value never crosses
//                    back into the GUI.
//
// QML contract (recommended):
//   Properties: ready, busy, currentAssistantText, activityText, lastError,
//               confirmationPending, confirmationDescription, providerName,
//               modelName, apiKeyConfigured, secretId
//   Invokables: sendPrompt(QString), cancel(), resetConversation(),
//               answerConfirmation(bool), saveApiKey(QString), removeApiKey()
//   Signals:    userMessageAccepted(QString),
//               assistantMessageStarted(),
//               assistantToken(QString),
//               assistantMessageFinished(),
//               activityChanged(QString),
//               errorOccurred(QString),
//               confirmationRequested(QString summary, QString tool,
//                                    QString token, bool changesState),
//               confirmationResolved(),
//               conversationReset(),
//               readyChanged(bool),
//               busyChanged(bool),
//               apiKeyConfiguredChanged(bool)

#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <memory>

#include "arnday/assistant_engine.hpp"
#include "arnday/engine_event.hpp"
#include "arnday/event_bus.hpp"
#include "arnday/mock_model_provider.hpp"
#include "arnday/platform_services.hpp"
#include "arnday/secret_store.hpp"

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
    Q_PROPERTY(bool apiKeyConfigured READ apiKeyConfigured
               NOTIFY apiKeyConfiguredChanged)

public:
    explicit EngineBridge(QObject* parent = nullptr);
    ~EngineBridge() override;

    // Lifecycle
    bool startWithMockProvider();
    void shutdownEngine();

    // Re-queries the secret store for the active provider's key existence
    // and emits apiKeyConfiguredChanged(). Public so the GUI entry point
    // can refresh on startup.
    void refreshApiKeyConfigured();

    // Property getters
    bool ready() const { return ready_; }
    bool busy() const { return busy_; }
    QString currentAssistantText() const { return current_assistant_text_; }
    QString activityText() const { return activity_text_; }
    QString lastError() const { return last_error_; }
    bool confirmationPending() const { return confirmation_pending_; }
    QString confirmationSummary() const { return confirmation_summary_; }
    QString confirmationTool() const { return confirmation_tool_; }
    bool confirmationChangesState() const { return confirmation_changes_state_; }
    QString providerName() const { return provider_name_; }
    QString modelName() const { return model_name_; }
    bool apiKeyConfigured() const { return api_key_configured_; }

    // Expose the model to QML via property setter (settable from C++ side).
    ChatMessageModel* messages() const { return messages_; }

    // For tests only.
    AssistantEngine& engineForTests() { return *engine_; }

public slots:
    // Command surface for QML.
    void sendPrompt(const QString& text);
    void cancel();
    void resetConversation();
    void answerConfirmation(bool approved);

    // Settings-side actions. `text` may be empty for removeApiKey-style flows.
    void saveApiKey(const QString& text);
    void removeApiKey();

signals:
    void readyChanged(bool ready);
    void busyChanged(bool busy);
    void currentAssistantTextChanged();
    void activityTextChanged();
    void lastErrorChanged();
    void confirmationPendingChanged();
    void providerNameChanged();
    void modelNameChanged();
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
    QString activeSecretId() const;

    // EngineBridge owns the engine exclusively.
    std::unique_ptr<AssistantEngine> engine_;
    std::shared_ptr<ISecretStore> secret_store_;
    ChatMessageModel* messages_{nullptr};

    // Secret ID for the currently active provider. For Slice 3 we always use
    // Gemini's ARNday secret id because the GUI runs against MockModelProvider
    // and a real provider is not wired yet. The bridge never logs or echoes
    // the value, only its presence.
    QString active_secret_id_;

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
    // The latest pending confirmation token, captured from
    // ConfirmationRequested and consumed by answerConfirmation. QML never
    // sees this value; we keep it server-side to satisfy Slice 2's
    // ConfirmationGate nonce requirement.
    QString latest_pending_token_;
    QString provider_name_;
    QString model_name_;
    bool api_key_configured_{false};

    QTimer drain_timer_;
};

} // namespace arnday
