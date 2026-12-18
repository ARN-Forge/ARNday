// SPDX-License-Identifier: MIT
//
// message_model.hpp — QAbstractListModel of chat messages for the QML view.
//
// Design rules:
//   * No engine/provider/EventBus types leak into this header. The model is a
//     plain list of role/text/state records.
//   * All mutation methods are safe to call from the Qt GUI thread only.
//   * Streaming updates use dataChanged() rather than row replacement so the
//     QML ListView animates smoothly.
//   * State transitions are explicit (Streaming -> Complete, Failed). There
//     is no implicit state inference.
//
// This is non-visual Qt adapter logic and is therefore exercised by an
// offline test (tests/message_model_test.cpp) under QCoreApplication.

#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QString>
#include <QVector>

namespace arnday {

class ChatMessageModel : public QAbstractListModel {
    Q_OBJECT

public:
    enum Role {
        RoleRole = Qt::UserRole + 1,   // "user" | "assistant" | "system"
        TextRole,                      // QString
        StateRole,                     // "streaming" | "complete" | "failed"
    };
    Q_ENUM(Role)

    enum class RoleId {
        User,
        Assistant,
        System,
    };
    Q_ENUM(RoleId)

    enum class StateId {
        Streaming,
        Complete,
        Failed,
        /// Shown, but not part of the model's conversation context: the user
        /// message of a cancelled/failed turn (ARN Core rolls such a turn
        /// back), or history that could not be carried into a new session.
        Excluded,
    };
    Q_ENUM(StateId)

    explicit ChatMessageModel(QObject* parent = nullptr);

    // QAbstractListModel --------------------------------------------------------
    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Mutation API (GUI thread only) -------------------------------------------
    void clearAll();

    // Append a fully-formed message; returns the row index.
    int appendUserMessage(const QString& text);
    int appendSystemMessage(const QString& text);

    // Begin a streaming assistant message; returns its row index. After this
    // call subsequent appendAssistantToken() calls append to that message
    // until finalizeAssistantMessage() or failAssistantMessage() is invoked.
    int beginAssistantMessage();

    // Append streaming text to the currently-streaming assistant message.
    // No-op if no assistant message is currently streaming.
    void appendAssistantToken(const QString& delta);

    // Finalize the streaming assistant message (state -> Complete).
    // No-op if no streaming message is active.
    void finalizeAssistantMessage();

    // Mark the streaming assistant message as failed (state -> Failed).
    void failAssistantMessage();

    // Mark one message as not part of the conversation context (-> Excluded).
    void markExcluded(int row);

    // Mark every complete message as Excluded (history that was not carried
    // over into a new session).
    void markAllExcluded();

    // State of a row (tests / bridge); Failed for an invalid row.
    StateId stateAt(int row) const;

    // Accessors used by tests and the bridge.
    bool hasStreamingAssistantMessage() const { return streaming_row_ >= 0; }
    int streamingRow() const { return streaming_row_; }

private:
    struct Message {
        RoleId role{RoleId::Assistant};
        StateId state{StateId::Complete};
        QString text;
    };

    static QString roleToString(RoleId r);
    static QString stateToString(StateId s);

    QVector<Message> messages_;
    int streaming_row_{-1};
};

} // namespace arnday
