// SPDX-License-Identifier: MIT
//
// Main.qml — application root window.
//
// Visual direction (per Slice 3 PART 2 message 3):
//   * dark by default
//   * clean, restrained spacing
//   * minimal, comfortable for long conversations
//   * resizable with sensible minimum
//   * sidebar + main area + bottom composer

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import QtQuick.Window
import ARNday

ApplicationWindow {
    id: root
    objectName: "mainWindow"
    width: 1200
    height: 760
    minimumWidth: 880
    minimumHeight: 560
    visible: true
    title: qsTr("ARNday")

    palette.window:        "#0F1115"
    palette.windowText:    "#E6E8EC"
    palette.base:          "#161A21"
    palette.alternateBase: "#1B2029"
    palette.text:          "#E6E8EC"
    palette.button:        "#1F2530"
    palette.buttonText:    "#E6E8EC"
    palette.highlight:     "#5B8DEF"
    palette.highlightedText: "#FFFFFF"
    palette.mid:           "#3A4250"
    palette.light:         "#252B36"

    // Persistent state: which page is shown.
    property string currentPage: "chat"

    function openChat()    { currentPage = "chat" }
    function openSettings(){ currentPage = "settings" }

    Connections {
        target: engineBridge
        function onApiKeyConfiguredChanged() { settingsPage.refresh() }
    }

    // Sidebar lives across pages.
    Sidebar {
        id: sidebar
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 240
        currentPage: root.currentPage
        onNewChatRequested: {
            engineBridge.resetConversation()
            chatPage.scrollToBottom()
        }
        onSettingsRequested: root.openSettings()
        onChatRequested:     root.openChat()
    }

    // Main content area. We stack the two pages and show/hide by opacity +
    // visibility so transitions are cheap.
    Rectangle {
        id: mainArea
        objectName: "mainArea"
        anchors.left: sidebar.right
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: statusBar.top
        color: "#0F1115"

        ChatPage {
            id: chatPage
            objectName: "chatPage"
            anchors.fill: parent
            visible: root.currentPage === "chat"
        }

        SettingsPage {
            id: settingsPage
            objectName: "settingsPage"
            anchors.fill: parent
            visible: root.currentPage === "settings"
        }

        // Subtle separator between sidebar and content.
        Rectangle {
            z: 1
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 1
            color: "#1B2029"
        }
    }

    // Footer status line.
    Rectangle {
        id: statusBar
        anchors.left: sidebar.right
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 28
        color: "#161A21"
        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 14
            anchors.rightMargin: 14
            spacing: 10
            Label {
                text: engineBridge.ready
                      ? (qsTr("Ready · ") + engineBridge.providerName + " · " + engineBridge.modelName)
                      : qsTr("Engine initialising…")
                color: "#8B94A6"
                font.pixelSize: 12
                Layout.fillWidth: true
                elide: Label.ElideRight
            }
            Label {
                text: engineBridge.apiKeyConfigured
                      ? qsTr("API key: configured")
                      : qsTr("API key: not configured")
                color: engineBridge.apiKeyConfigured ? "#7AD18D" : "#8B94A6"
                font.pixelSize: 12
            }
        }
    }
}
