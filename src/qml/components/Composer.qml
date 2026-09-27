// SPDX-License-Identifier: MIT
//
// Composer.qml — multiline prompt input with Send / Stop button.
//
// Behavior:
//   * Enter       — submit when the engine is not busy
//   * Shift+Enter — insert newline
//   * Send is disabled when busy; Stop is shown instead.
//   * Empty / whitespace-only text does not submit.

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import ARNday

Rectangle {
    id: root
    color: "#161A21"
    radius: 12
    border.color: inputArea.activeFocus ? "#3C557E" : "#2C3548"
    border.width: 1
    implicitHeight: inputArea.implicitHeight + 16

    signal submit(string text)

    function _trimmed() {
        return (inputArea.text || "").replace(/^\s+|\s+$/g, "")
    }

    function _submitCurrentText() {
        if (!engineBridge.ready || engineBridge.busy || _trimmed().length === 0)
            return false
        const text = inputArea.text
        root.submit(text)
        inputArea.clear()
        return true
    }

    RowLayout {
        anchors.fill: parent
        anchors.margins: 8
        spacing: 8

        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
            ScrollBar.vertical.policy   : ScrollBar.AsNeeded

            TextArea {
                id: inputArea
                objectName: "promptInput"
                placeholderText: engineBridge.ready
                    ? qsTr("Ask ARNday something… (Enter to send · Shift+Enter for newline)")
                    : qsTr("Configure a provider in Settings to start chatting")
                wrapMode: TextArea.Wrap
                color: "#E6E8EC"
                placeholderTextColor: "#6A7384"
                font.pixelSize: 14
                background: Rectangle { color: "transparent" }
                selectByMouse: true
                enabled: engineBridge.ready && !engineBridge.busy
                Keys.onReturnPressed: function(event) {
                    if (event.modifiers & Qt.ShiftModifier) {
                        // Let TextArea's native key handler insert the newline.
                        event.accepted = false
                        return
                    }
                    event.accepted = true
                    root._submitCurrentText()
                }
                Keys.onEnterPressed: function(event) {
                    if (event.modifiers & Qt.ShiftModifier) {
                        event.accepted = false
                        return
                    }
                    event.accepted = true
                    root._submitCurrentText()
                }
            }
        }

        ColumnLayout {
            Layout.alignment: Qt.AlignBottom
            spacing: 6
            Button {
                objectName: "sendButton"
                visible: !engineBridge.busy
                text: qsTr("Send")
                enabled: engineBridge.ready && root._trimmed().length > 0
                onClicked: root._submitCurrentText()
                background: Rectangle {
                    radius: 8
                    color: parent.down ? "#3D63B0" : (parent.hovered ? "#4670BD" : "#5B8DEF")
                }
                contentItem: Label {
                    text: parent.text
                    color: "#FFFFFF"
                    font.pixelSize: 13
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }
            Button {
                objectName: "stopButton"
                visible: engineBridge.busy
                text: qsTr("Stop")
                onClicked: engineBridge.cancel()
                background: Rectangle {
                    radius: 8
                    color: parent.down ? "#7A3034" : (parent.hovered ? "#8B3A3E" : "#9C4347")
                }
                contentItem: Label {
                    text: parent.text
                    color: "#FFFFFF"
                    font.pixelSize: 13
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }
    }
}
