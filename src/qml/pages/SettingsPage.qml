// SPDX-License-Identifier: MIT
//
// SettingsPage.qml — provider / model / API key / general app settings.
//
// Slice 3 deliberately scopes this page to UI structure + the API-key
// secure-store flow. Real provider wiring belongs to later slices.

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import ARNday

Item {
    id: root

    function refresh() {
        // Hook for future C++-driven refresh of fields if needed.
    }

    ScrollView {
        anchors.fill: parent
        anchors.margins: 20
        clip: true
        ScrollBar.horizontal.policy: ScrollBar.AlwaysOff
        ScrollBar.vertical.policy   : ScrollBar.AsNeeded

        ColumnLayout {
            id: form
            width: parent.width
            spacing: 18

            // Header
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 4
                Label {
                    text: qsTr("Settings")
                    color: "#E6E8EC"
                    font.pixelSize: 22
                    font.bold: true
                }
                Label {
                    text: qsTr("Provider, model, and credentials. Mock provider is active in this build.")
                    color: "#8B94A6"
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }

            // ---- Provider / Model section (read-only in Slice 3) -----------
            SettingsSection {
                Layout.fillWidth: true
                title: qsTr("Provider")
                RowLayout {
                    spacing: 12
                    Layout.fillWidth: true
                    Label {
                        text: qsTr("Active provider:")
                        color: "#A8B0BF"
                        Layout.preferredWidth: 160
                    }
                    Label {
                        text: engineBridge.providerName || qsTr("(loading)")
                        color: "#E6E8EC"
                        font.pixelSize: 14
                    }
                }
                RowLayout {
                    spacing: 12
                    Layout.fillWidth: true
                    Label {
                        text: qsTr("Active model:")
                        color: "#A8B0BF"
                        Layout.preferredWidth: 160
                    }
                    Label {
                        text: engineBridge.modelName || qsTr("(loading)")
                        color: "#E6E8EC"
                        font.pixelSize: 14
                    }
                }
                Label {
                    text: qsTr("Switching real providers happens in a later slice. The GUI is currently wired to the offline MockModelProvider.")
                    color: "#6A7384"
                    font.pixelSize: 11
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }

            // ---- Credentials section --------------------------------------
            SettingsSection {
                Layout.fillWidth: true
                title: qsTr("Credentials (Gemini)")
                Label {
                    text: engineBridge.apiKeyConfigured
                          ? qsTr("Status: a Gemini API key is stored securely on this machine.")
                          : qsTr("Status: no API key is stored yet.")
                    color: engineBridge.apiKeyConfigured ? "#7AD18D" : "#8B94A6"
                    font.pixelSize: 13
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                }
                Label {
                    text: qsTr("ARNday stores keys in the Windows Credential Manager (encrypted with DPAPI under your user profile). The key never appears in plaintext in the UI or in settings.json.")
                    color: "#6A7384"
                    font.pixelSize: 11
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        text: qsTr("API key")
                        color: "#A8B0BF"
                        Layout.preferredWidth: 80
                    }
                    TextField {
                        id: apiKeyField
                        Layout.fillWidth: true
                        echoMode: TextInput.Password
                        placeholderText: engineBridge.apiKeyConfigured
                            ? qsTr("•••••••• (leave blank to keep existing)")
                            : qsTr("paste your Gemini API key")
                        color: "#E6E8EC"
                        background: Rectangle {
                            radius: 8
                            color: "#161A21"
                            border.color: apiKeyField.activeFocus ? "#3C557E" : "#2C3548"
                            border.width: 1
                        }
                    }
                    Button {
                        text: qsTr("Save")
                        enabled: apiKeyField.text.length > 0
                        onClicked: {
                            engineBridge.saveApiKey(apiKeyField.text)
                            apiKeyField.text = ""
                        }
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
                        text: qsTr("Remove")
                        enabled: engineBridge.apiKeyConfigured
                        onClicked: engineBridge.removeApiKey()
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
                        }
                    }
                }
            }

            // ---- General section ------------------------------------------
            SettingsSection {
                Layout.fillWidth: true
                title: qsTr("General")
                Label {
                    text: qsTr("Engine status: ") +
                          (engineBridge.ready ? qsTr("ready") : qsTr("initialising"))
                    color: "#A8B0BF"
                    font.pixelSize: 12
                }
                Label {
                    text: qsTr("Confirmation gate: ") +
                          (engineBridge.confirmationPending ? qsTr("pending") : qsTr("idle"))
                    color: "#A8B0BF"
                    font.pixelSize: 12
                }
                Label {
                    text: qsTr("Reset conversation clears the in-memory message list and resets the engine session.")
                    color: "#6A7384"
                    font.pixelSize: 11
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                RowLayout {
                    spacing: 8
                    Button {
                        text: qsTr("Reset conversation")
                        onClicked: engineBridge.resetConversation()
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
                }
            }

            Item { Layout.preferredHeight: 24 }
        }
    }

    // Inline component: titled section card.
    component SettingsSection : Rectangle {
        id: sectionRoot
        property string title: ""
        color: "#161A21"
        radius: 10
        border.color: "#2C3548"
        border.width: 1
        implicitHeight: sectionCol.implicitHeight + 32
        ColumnLayout {
            id: sectionCol
            anchors.fill: parent
            anchors.margins: 16
            spacing: 10
            Label {
                text: sectionRoot.title
                color: "#E6E8EC"
                font.pixelSize: 15
                font.bold: true
            }
        }
    }
}
