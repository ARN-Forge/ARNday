// SPDX-License-Identifier: MIT
//
// message_model.cpp — see header for design.

#include "arnday/qt/message_model.hpp"

namespace arnday {

ChatMessageModel::ChatMessageModel(QObject* parent)
    : QAbstractListModel(parent) {}

int ChatMessageModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) return 0;
    return static_cast<int>(messages_.size());
}

QVariant ChatMessageModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= messages_.size()) {
        return {};
    }
    const Message& m = messages_[index.row()];
    switch (role) {
    case RoleRole:   return roleToString(m.role);
    case TextRole:   return m.text;
    case StateRole:  return stateToString(m.state);
    default:         return {};
    }
}

QHash<int, QByteArray> ChatMessageModel::roleNames() const {
    return {
        { RoleRole,   QByteArrayLiteral("role") },
        { TextRole,   QByteArrayLiteral("text") },
        { StateRole,  QByteArrayLiteral("state") },
    };
}

void ChatMessageModel::clearAll() {
    if (messages_.isEmpty() && streaming_row_ < 0) return;
    beginResetModel();
    messages_.clear();
    streaming_row_ = -1;
    endResetModel();
}

int ChatMessageModel::appendUserMessage(const QString& text) {
    const int row = static_cast<int>(messages_.size());
    beginInsertRows(QModelIndex(), row, row);
    messages_.push_back({ RoleId::User, StateId::Complete, text });
    endInsertRows();
    return row;
}

int ChatMessageModel::appendSystemMessage(const QString& text) {
    const int row = static_cast<int>(messages_.size());
    beginInsertRows(QModelIndex(), row, row);
    messages_.push_back({ RoleId::System, StateId::Complete, text });
    endInsertRows();
    return row;
}

int ChatMessageModel::beginAssistantMessage() {
    // If a previous assistant message was still streaming (e.g. we missed
    // its Done), finalize it before starting a new one. This keeps the
    // invariant "at most one streaming row".
    if (streaming_row_ >= 0) {
        finalizeAssistantMessage();
    }
    const int row = static_cast<int>(messages_.size());
    beginInsertRows(QModelIndex(), row, row);
    messages_.push_back({ RoleId::Assistant, StateId::Streaming, QString{} });
    streaming_row_ = row;
    endInsertRows();
    return row;
}

void ChatMessageModel::appendAssistantToken(const QString& delta) {
    if (streaming_row_ < 0) return;
    Message& m = messages_[streaming_row_];
    m.text.append(delta);
    const QModelIndex idx = index(streaming_row_);
    emit dataChanged(idx, idx, { TextRole });
}

void ChatMessageModel::finalizeAssistantMessage() {
    if (streaming_row_ < 0) return;
    Message& m = messages_[streaming_row_];
    if (m.state == StateId::Streaming) {
        m.state = StateId::Complete;
        const QModelIndex idx = index(streaming_row_);
        emit dataChanged(idx, idx, { StateRole });
    }
    streaming_row_ = -1;
}

void ChatMessageModel::failAssistantMessage() {
    if (streaming_row_ < 0) return;
    Message& m = messages_[streaming_row_];
    m.state = StateId::Failed;
    const QModelIndex idx = index(streaming_row_);
    emit dataChanged(idx, idx, { StateRole });
    streaming_row_ = -1;
}

void ChatMessageModel::markExcluded(int row) {
    if (row < 0 || row >= messages_.size()) return;
    Message& m = messages_[row];
    if (m.state == StateId::Excluded) return;
    m.state = StateId::Excluded;
    const QModelIndex idx = index(row);
    emit dataChanged(idx, idx, { StateRole });
}

void ChatMessageModel::markAllExcluded() {
    if (messages_.isEmpty()) return;
    for (Message& m : messages_) {
        if (m.state == StateId::Complete) m.state = StateId::Excluded;
    }
    emit dataChanged(index(0), index(static_cast<int>(messages_.size()) - 1), { StateRole });
}

ChatMessageModel::StateId ChatMessageModel::stateAt(int row) const {
    if (row < 0 || row >= messages_.size()) return StateId::Failed;
    return messages_[row].state;
}

QString ChatMessageModel::roleToString(RoleId r) {
    switch (r) {
    case RoleId::User:      return QStringLiteral("user");
    case RoleId::Assistant: return QStringLiteral("assistant");
    case RoleId::System:    return QStringLiteral("system");
    }
    return QStringLiteral("assistant");
}

QString ChatMessageModel::stateToString(StateId s) {
    switch (s) {
    case StateId::Streaming: return QStringLiteral("streaming");
    case StateId::Complete:  return QStringLiteral("complete");
    case StateId::Failed:    return QStringLiteral("failed");
    case StateId::Excluded:  return QStringLiteral("excluded");
    }
    return QStringLiteral("complete");
}

} // namespace arnday
