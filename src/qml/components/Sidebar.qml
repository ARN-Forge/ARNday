// SPDX-License-Identifier: MIT
//
// Sidebar.qml — left navigation rail.

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import ARNday

Rectangle {
    id: root
    color: "#0B0E13"

    property string currentPage: "chat"
    signal newChatRequested()
    signal settingsRequested()
    signal chatRequested()

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: 18
        anchors.bottomMargin: 18
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        spacing: 14

        // Brand
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Rectangle {
                width: 22; height: 22
                radius: 6
                color: "#5B8DEF"
            }
            Label {
                text: "ARNday"
                color: "#E6E8EC"
                font.pixelSize: 17
                font.bold: true
                Layout.fillWidth: true
            }
        }

        Label {
            text: "v" + arnday_version_proxy()
            color: "#5A6273"
            font.pixelSize: 11
        }

        // New chat action
        Button {
            id: newChatBtn
            Layout.fillWidth: true
            text: qsTr("+ New chat")
            onClicked: root.newChatRequested()
            background: Rectangle {
                radius: 8
                color: newChatBtn.down ? "#283248"
                       : newChatBtn.hovered ? "#232B3A" : "#1B2230"
                border.color: "#2C3548"
                border.width: 1
            }
            contentItem: Label {
                text: newChatBtn.text
                color: "#E6E8EC"
                font.pixelSize: 13
                leftPadding: 12
                verticalAlignment: Text.AlignVCenter
                horizontalAlignment: Text.AlignLeft
            }
        }

        // Page buttons
        SidebarButton {
            Layout.fillWidth: true
            label: qsTr("Chat")
            active: root.currentPage === "chat"
            onClicked: root.chatRequested()
        }
        SidebarButton {
            Layout.fillWidth: true
            label: qsTr("Settings")
            active: root.currentPage === "settings"
            onClicked: root.settingsRequested()
        }

        Item { Layout.fillHeight: true }

        // Footer note (mock indicator)
        Rectangle {
            Layout.fillWidth: true
            radius: 8
            color: "#1B2230"
            border.color: "#2C3548"
            border.width: 1
            implicitHeight: footerCol.implicitHeight + 16
            ColumnLayout {
                id: footerCol
                anchors.fill: parent
                anchors.margins: 8
                spacing: 2
                Label {
                    text: qsTr("Offline · Mock provider")
                    color: "#A8B0BF"
                    font.pixelSize: 11
                    font.bold: true
                }
                Label {
                    text: qsTr("No network calls are made in Slice 3.")
                    color: "#6A7384"
                    font.pixelSize: 10
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }
        }
    }

    // Helper: exposes the ARNday application version to QML without pulling
    // the C++ arnday::version() header into the QML file. Falls back to the
    // arnday_version context property if registered; otherwise "0.1.0".
    function arnday_version_proxy() {
        if (typeof engineBridge !== "undefined"
            && typeof engineBridge.applicationVersion === "string") {
            return engineBridge.applicationVersion
        }
        return "0.1.0"
    }
}
