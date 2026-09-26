// SPDX-License-Identifier: MIT
//
// tests/message_model_test.cpp — non-visual ChatMessageModel test.
//
// We intentionally use QCoreApplication rather than QGuiApplication so the
// test runs in CI without a display. QAbstractListModel does not need a GUI.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>
#include <iostream>
#include <vector>

#include "arnday/qt/message_model.hpp"

namespace arnday_msgtest {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

void test_basic_append_and_role_lookup() {
    arnday::ChatMessageModel m;
    QSignalSpy about(&m, &QAbstractItemModel::rowsAboutToBeInserted);
    QSignalSpy inserted(&m, &QAbstractItemModel::rowsInserted);
    QSignalSpy changed(&m, &QAbstractItemModel::dataChanged);

    const int r1 = m.appendUserMessage("Hello");
    check(r1 == 0, "first row index 0");
    check(m.rowCount() == 1, "rowCount == 1 after one insert");
    check(about.count() == 1, "rowsAboutToBeInserted fired");
    check(inserted.count() == 1, "rowsInserted fired");

    const int r2 = m.beginAssistantMessage();
    check(r2 == 1, "second row index 1");

    m.appendAssistantToken("Hi ");
    m.appendAssistantToken("there!");
    check(m.streamingRow() == 1, "streaming row is 1");

    m.finalizeAssistantMessage();
    check(m.streamingRow() == -1, "finalize clears streaming row");
    check(changed.count() >= 3, "dataChanged fired for tokens + finalize");

    // Role/text/state lookups.
    const QModelIndex i0 = m.index(0);
    check(m.data(i0, arnday::ChatMessageModel::RoleRole).toString() == "user", "row 0 role=user");
    check(m.data(i0, arnday::ChatMessageModel::TextRole).toString() == "Hello", "row 0 text");

    const QModelIndex i1 = m.index(1);
    check(m.data(i1, arnday::ChatMessageModel::RoleRole).toString() == "assistant", "row 1 role=assistant");
    check(m.data(i1, arnday::ChatMessageModel::TextRole).toString() == "Hi there!", "row 1 text");
    check(m.data(i1, arnday::ChatMessageModel::StateRole).toString() == "complete", "row 1 state=complete");
}

void test_clear_resets_state() {
    arnday::ChatMessageModel m;
    m.appendUserMessage("a");
    m.beginAssistantMessage();
    m.appendAssistantToken("b");
    m.finalizeAssistantMessage();
    check(m.rowCount() == 2, "two rows before clear");

    QSignalSpy reset(&m, &QAbstractItemModel::modelReset);
    m.clearAll();
    check(reset.count() == 1, "modelReset emitted");
    check(m.rowCount() == 0, "rowCount == 0 after clear");
    check(m.streamingRow() == -1, "streaming cleared");
}

void test_begin_assistant_after_streaming_finalizes_previous() {
    arnday::ChatMessageModel m;
    m.appendUserMessage("u1");
    m.beginAssistantMessage();
    m.appendAssistantToken("still streaming");
    check(m.streamingRow() == 1, "streaming");

    // A second beginAssistantMessage should finalize the previous one and
    // start a new streaming row.
    m.beginAssistantMessage();
    const QModelIndex i1 = m.index(1);
    check(m.data(i1, arnday::ChatMessageModel::StateRole).toString() == "complete",
          "row 1 finalized to complete");
    check(m.streamingRow() == 2, "row 2 is streaming now");
    check(m.rowCount() == 3, "rowCount == 3");
}

void test_fail_assistant_message() {
    arnday::ChatMessageModel m;
    m.beginAssistantMessage();
    m.appendAssistantToken("partial");
    m.failAssistantMessage();
    check(m.streamingRow() == -1, "fail clears streaming row");
    const QModelIndex i0 = m.index(0);
    check(m.data(i0, arnday::ChatMessageModel::StateRole).toString() == "failed",
          "row state=failed");
}

void test_role_names_exposed_to_qml() {
    arnday::ChatMessageModel m;
    const auto names = m.roleNames();
    check(names.contains(arnday::ChatMessageModel::RoleRole), "roleNames has RoleRole");
    check(names.contains(arnday::ChatMessageModel::TextRole), "roleNames has TextRole");
    check(names.contains(arnday::ChatMessageModel::StateRole), "roleNames has StateRole");
    check(names.value(arnday::ChatMessageModel::RoleRole)  == QByteArrayLiteral("role"),  "role name = 'role'");
    check(names.value(arnday::ChatMessageModel::TextRole)  == QByteArrayLiteral("text"),  "role name = 'text'");
    check(names.value(arnday::ChatMessageModel::StateRole) == QByteArrayLiteral("state"), "role name = 'state'");
}

} // namespace arnday_msgtest

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    try {
        arnday_msgtest::test_basic_append_and_role_lookup();
        arnday_msgtest::test_clear_resets_state();
        arnday_msgtest::test_begin_assistant_after_streaming_finalizes_previous();
        arnday_msgtest::test_fail_assistant_message();
        arnday_msgtest::test_role_names_exposed_to_qml();
        std::cout << "Message model tests passed.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Message model test failed: " << ex.what() << '\n';
        return 1;
    }
}
