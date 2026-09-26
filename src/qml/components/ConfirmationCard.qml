// SPDX-License-Identifier: MIT
//
// ConfirmationCard.qml — shown when the engine has emitted
// EngineEventKind::ConfirmationRequested. The token itself never reaches
// QML; the bridge remembers it and answerConfirmation(bool) on this card
// forwards the answer to the engine via the cross-thread path.

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import ARNday

Rectangle {
    id: root
    color: "#3A2A14"
    border.color: "#7A5216"
    border.width: 1
    radius: 10
    implicitHeight: col.implicitHeight + 24

    ColumnLayout {
        id: col
        anchors.fill: parent
        anchors.margins: 12
        spacing: 8

        RowLayout {
            spacing: 8
            Label {
                text: qsTr("Confirmation required")
                color: "#F1C36E"
                font.pixelSize: 13
                font.bold: true
            }
            Rectangle {
                color: engineBridge.confirmationChangesState ? "#9C4347" : "#3C557E"
                radius: 4
                implicitHeight: changeLabel.implicitHeight + 6
                implicitWidth: changeLabel.implicitWidth + 12
                Label {
                    id: changeLabel
                    anchors.centerIn: parent
                    text: engineBridge.confirmationChangesState ? qsTr("state-changing") : qsTr("read-only-ish")
                    color: "#FFFFFF"
                    font.pixelSize: 10
                }
            }
        }

        Label {
            text: qsTr("Tool: ") + engineBridge.confirmationTool
            color: "#E6E8EC"
            font.pixelSize: 12
            font.bold: true
        }
        Label {
            text: engineBridge.confirmationSummary
            color: "#C7CCD9"
            font.pixelSize: 13
            wrapMode: Text.Wrap
            Layout.fillWidth: true
        }

        RowLayout {
            Layout.alignment: Qt.AlignRight
            spacing: 8
            Button {
                text: qsTr("Deny")
                onClicked: engineBridge.answerConfirmation(false)
                background: Rectangle {
                    radius: 8
                    color: parent.down ? "#3F2226" : (parent.hovered ? "#3A1F22" : "#2A171A")
                    border.color: "#7A3034"
                    border.width: 1
                }
                contentItem: Label {
                    text: parent.text
                    color: "#F1A0A4"
                    font.pixelSize: 13
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    leftPadding: 12
                    rightPadding: 12
                }
            }
            Button {
                text: qsTr("Approve")
                onClicked: engineBridge.answerConfirmation(true)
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
                    leftPadding: 12
                    rightPadding: 12
                }
            }
        }
    }
}
