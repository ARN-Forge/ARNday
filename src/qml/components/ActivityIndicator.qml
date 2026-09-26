// SPDX-License-Identifier: MIT
//
// ActivityIndicator.qml — small transient status row showing the engine's
// activityText (progress / tool calls). Hidden when there is no activity.

import QtQuick
import QtQuick.Controls.Fusion
import ARNday

Item {
    id: root
    height: visibleNow ? 28 : 0
    Behavior on height { NumberAnimation { duration: 120 } }
    property bool visibleNow: engineBridge.activityText.length > 0

    Rectangle {
        anchors.fill: parent
        color: "#1B2029"
        border.color: "#2C3548"
        border.width: 1
        radius: 8
        opacity: root.visibleNow ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 120 } }

        Row {
            anchors.fill: parent
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            spacing: 8
            Rectangle {
                width: 10; height: 10
                radius: 5
                color: engineBridge.busy ? "#5B8DEF" : "#5A6273"
                anchors.verticalCenter: parent.verticalCenter
                SequentialAnimation on opacity {
                    loops: Animation.Infinite
                    running: engineBridge.busy
                    NumberAnimation { from: 0.4; to: 1.0; duration: 700 }
                    NumberAnimation { from: 1.0; to: 0.4; duration: 700 }
                }
            }
            Label {
                text: engineBridge.activityText
                color: "#A8B0BF"
                font.pixelSize: 12
                anchors.verticalCenter: parent.verticalCenter
                elide: Label.ElideRight
            }
        }
    }
}
