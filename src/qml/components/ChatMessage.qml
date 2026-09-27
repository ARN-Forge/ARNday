// SPDX-License-Identifier: MIT
//
// ChatMessage.qml — a single message bubble.
//
// Roles:
//   "user"      — right-aligned, accent-tinted
//   "assistant" — left-aligned, neutral
//   "system"    — small grey italic, full-width
//
// States:
//   "streaming" — show a subtle caret at the end
//   "complete"  — normal
//   "failed"    — red-tinted

import QtQuick
import QtQuick.Controls.Fusion
import ARNday

Item {
    id: root
    objectName: "chatMessageDelegate"
    property string role: "assistant"
    property string text: ""
    property string state: "complete"
    implicitHeight: layout.implicitHeight + 18

    Row {
        id: layout
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.topMargin: 9
        anchors.leftMargin: 18
        anchors.rightMargin: 18
        spacing: 8
        layoutDirection: root.role === "user" ? Qt.RightToLeft : Qt.LeftToRight

        Rectangle {
            id: bubble
            color: {
                if (root.role === "user")      return "#1F2A3D"
                if (root.role === "system")    return "transparent"
                if (root.state === "failed")   return "#3A1F22"
                return "#1B2029"
            }
            border.color: {
                if (root.role === "system") return "transparent"
                if (root.state === "failed") return "#7A3034"
                return "#2C3548"
            }
            border.width: 1
            radius: 10
            width: Math.min(textContent.implicitWidth + 24, layout.width - 36)
            height: textContent.implicitHeight + 18

            Label {
                id: textContent
                anchors.fill: parent
                anchors.margins: 12
                text: root.text + (root.state === "streaming" ? " ▍" : "")
                color: root.role === "system" ? "#6A7384"
                       : root.state === "failed" ? "#F1A0A4"
                       : "#E6E8EC"
                font.pixelSize: root.role === "system" ? 11 : 14
                font.italic: root.role === "system"
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
                verticalAlignment: Text.AlignTop
                horizontalAlignment: root.role === "user"
                                      ? Text.AlignRight : Text.AlignLeft
            }
        }
    }
}
