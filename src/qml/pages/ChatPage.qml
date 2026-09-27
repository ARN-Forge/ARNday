// SPDX-License-Identifier: MIT
//
// ChatPage.qml — main chat area + bottom composer + optional confirmation.

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import ARNday

Item {
    id: root
    readonly property int instantiatedMessageCount: _instantiatedMessageCount
    property int _instantiatedMessageCount: 0

    function scrollToBottom() {
        listView.positionViewAtEnd()
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        anchors.bottomMargin: 8
        spacing: 12

        // Conversation list
        ListView {
            id: listView
            objectName: "chatMessageList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            model: chatModel
            clip: true
            spacing: 2
            boundsBehavior: Flickable.StopAtBounds

            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            delegate: ChatMessage {
                width: listView.width
                role: model.role
                text: model.text
                state: model.state
                Component.onCompleted: root._instantiatedMessageCount += 1
                Component.onDestruction: root._instantiatedMessageCount -= 1
            }

            // Initial scroll to bottom when the model is first populated.
            Component.onCompleted: Qt.callLater(scrollToBottom)

            Connections {
                target: chatModel
                function onDataChanged()   { Qt.callLater(root.scrollToBottom) }
                function onRowsInserted()  { Qt.callLater(root.scrollToBottom) }
            }
        }

        // Optional confirmation card — only visible when one is pending.
        ConfirmationCard {
            id: confirmationCard
            Layout.fillWidth: true
            visible: engineBridge.confirmationPending
        }

        // Activity strip
        ActivityIndicator {
            Layout.fillWidth: true
        }

        // Error strip — only shown when lastError is non-empty.
        Rectangle {
            Layout.fillWidth: true
            radius: 8
            color: "#3A1F22"
            border.color: "#7A3034"
            border.width: 1
            implicitHeight: errorLabel.implicitHeight + 16
            visible: engineBridge.lastError.length > 0

            Label {
                id: errorLabel
                anchors.fill: parent
                anchors.margins: 8
                text: engineBridge.lastError
                color: "#F1A0A4"
                font.pixelSize: 12
                wrapMode: Text.Wrap
            }
        }

        // Composer
        Composer {
            id: composer
            objectName: "chatComposer"
            Layout.fillWidth: true
            onSubmit: function(text) {
                engineBridge.sendPrompt(text)
                Qt.callLater(root.scrollToBottom)
            }
        }
    }
}
