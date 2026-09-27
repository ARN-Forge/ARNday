// SPDX-License-Identifier: MIT
//
// SettingsPage.qml — Slice 4 settings surface.
//
// Sections:
//   - Provider  (dropdown of selectable providers)
//   - Model     (text field, optional, falls back to provider's preferred)
//   - API key   (per-provider, secure backend; never echoed)
//
// Selected provider drives `engineBridge.selectedProvider` and triggers a
// rebuild. Selected model drives `engineBridge.selectedModel`. API key
// editing is per-provider; saving or removing does NOT auto-switch the
// active provider.

import QtQuick
import QtQuick.Controls.Fusion
import QtQuick.Layouts
import ARNday

Item {
    id: root

    // The currently-focused provider for key editing. Defaults to the
    // engine's selected provider so the user immediately sees "is this
    // provider configured?" rather than a blank panel.
    property string focusedProvider: engineBridge.selectedProvider
    property bool focusedProviderConfigured: false

    function refresh() {
        focusedProviderConfigured = engineBridge.apiKeyConfiguredFor(focusedProvider)
    }

    function providerLabel(providerId) {
        const labels = {
            "mock":       qsTr("Mock / Development"),
            "gemini":     qsTr("Gemini"),
            "deepseek":   qsTr("DeepSeek"),
            "openrouter": qsTr("OpenRouter")
        }
        return labels[providerId] !== undefined ? labels[providerId] : providerId
    }

    onFocusedProviderChanged: refresh()
    Component.onCompleted: refresh()

    Connections {
        target: engineBridge
        function onApiKeyConfiguredChanged() { root.refresh() }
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
                    text: qsTr("Provider, model, and credentials. Mock / Development works offline; production providers require a stored API key.")
                    color: "#8B94A6"
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }

            // ---- Provider / Model section ------------------------------
            SettingsSection {
                Layout.fillWidth: true
                title: qsTr("Provider & Model")

                RowLayout {
                    spacing: 12
                    Layout.fillWidth: true
                    Label {
                        text: qsTr("Active provider:")
                        color: "#A8B0BF"
                        Layout.preferredWidth: 160
                    }
                    ComboBox {
                        id: providerCombo
                        objectName: "providerSelector"
                        Layout.fillWidth: true
                        model: engineBridge.availableProviders
                        currentIndex: Math.max(0, model.indexOf(engineBridge.selectedProvider))
                        textRole: ""
                        displayText: root.providerLabel(model[currentIndex] || "")
                        delegate: ItemDelegate {
                            required property var modelData
                            required property int index
                            width: providerCombo.width
                            text: root.providerLabel(modelData)
                            highlighted: providerCombo.highlightedIndex === index
                        }
                        onActivated: {
                            const id = model[currentIndex]
                            if (id !== engineBridge.selectedProvider) {
                                engineBridge.setSelectedProvider(id)
                                root.focusedProvider = id
                            }
                        }
                    }
                }

                RowLayout {
                    spacing: 12
                    Layout.fillWidth: true
                    Label {
                        text: qsTr("Model id:")
                        color: "#A8B0BF"
                        Layout.preferredWidth: 160
                    }
                    TextField {
                        id: modelField
                        objectName: "modelField"
                        Layout.fillWidth: true
                        text: engineBridge.selectedModel
                        placeholderText: engineBridge.ready
                            ? qsTr("provider default (model field is optional)")
                            : qsTr("(engine initialising)")
                        color: "#E6E8EC"
                        background: Rectangle {
                            radius: 8
                            color: "#161A21"
                            border.color: modelField.activeFocus ? "#3C557E" : "#2C3548"
                            border.width: 1
                        }
                        onEditingFinished: {
                            if (text !== engineBridge.selectedModel) {
                                engineBridge.setSelectedModel(text)
                            }
                        }
                    }
                }

                Label {
                    objectName: "providerStatus"
                    text: engineBridge.ready
                        ? qsTr("Currently loaded: ") + engineBridge.providerName
                              + " · " + engineBridge.modelName
                        : (engineBridge.lastError.length > 0
                            ? engineBridge.lastError
                            : qsTr("Engine initialising…"))
                    color: engineBridge.ready ? "#7AD18D" : "#F1A0A4"
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }

            // ---- Credentials section ------------------------------------
            SettingsSection {
                Layout.fillWidth: true
                title: qsTr("API Key — ") + root.providerLabel(root.focusedProvider)

                Label {
                    objectName: "apiKeyStatus"
                    text: root.focusedProvider === "mock"
                        ? qsTr("Status: no API key is needed in offline development mode.")
                        : (root.focusedProviderConfigured
                            ? qsTr("Status: an API key is stored securely for this provider.")
                            : qsTr("Status: no API key is stored for this provider."))
                    color: root.focusedProvider === "mock" || root.focusedProviderConfigured
                        ? "#7AD18D" : "#8B94A6"
                    font.pixelSize: 13
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                }

                Label {
                    text: root.focusedProvider === "mock"
                        ? qsTr("The Mock / Development provider does not require a key.")
                        : qsTr("ARNday stores keys in the Windows Credential Manager (encrypted with DPAPI under your user profile). The key never appears in plaintext in the UI or in settings.json.")
                    color: "#6A7384"
                    font.pixelSize: 11
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        text: qsTr("Switch provider to edit")
                        color: "#A8B0BF"
                        Layout.preferredWidth: 200
                    }
                    ComboBox {
                        id: credProviderCombo
                        Layout.fillWidth: true
                        model: engineBridge.availableProviders
                        currentIndex: Math.max(0, model.indexOf(root.focusedProvider))
                        displayText: root.providerLabel(model[currentIndex] || "")
                        delegate: ItemDelegate {
                            required property var modelData
                            required property int index
                            width: credProviderCombo.width
                            text: root.providerLabel(modelData)
                            highlighted: credProviderCombo.highlightedIndex === index
                        }
                        onActivated: {
                            root.focusedProvider = model[currentIndex]
                        }
                    }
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
                        objectName: "apiKeyField"
                        Layout.fillWidth: true
                        echoMode: TextInput.Password
                        placeholderText: root.focusedProvider === "mock"
                            ? qsTr("(no key required for Mock)")
                            : (root.focusedProviderConfigured
                                ? qsTr("•••••••• (leave blank to keep existing)")
                                : qsTr("paste your API key"))
                        enabled: root.focusedProvider !== "mock"
                        color: "#E6E8EC"
                        background: Rectangle {
                            radius: 8
                            color: "#161A21"
                            border.color: apiKeyField.activeFocus ? "#3C557E" : "#2C3548"
                            border.width: 1
                        }
                    }
                    Button {
                        text: root.focusedProviderConfigured ? qsTr("Replace") : qsTr("Save")
                        enabled: root.focusedProvider !== "mock" && apiKeyField.text.length > 0
                        onClicked: {
                            engineBridge.saveApiKeyFor(root.focusedProvider, apiKeyField.text)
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
                        enabled: root.focusedProvider !== "mock"
                              && root.focusedProviderConfigured
                        onClicked: engineBridge.removeApiKeyFor(root.focusedProvider)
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

            // ---- General section -----------------------------------------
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
        default property alias content: sectionCol.data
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
