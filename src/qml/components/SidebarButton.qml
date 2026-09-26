// SPDX-License-Identifier: MIT
//
// SidebarButton.qml — simple flat button used by Sidebar.qml.
// Defined inline (not in components/) because it is private to Sidebar.

import QtQuick
import QtQuick.Controls.Fusion

Button {
    id: root
    property string label: ""
    property bool active: false
    implicitHeight: 34
    text: label

    background: Rectangle {
        radius: 8
        color: root.down ? "#2C3548"
               : root.active ? "#243049"
               : (root.hovered ? "#1F2737" : "transparent")
        border.color: root.active ? "#3C557E" : "transparent"
        border.width: 1
    }
    contentItem: Label {
        text: root.label
        color: root.active ? "#FFFFFF" : "#C7CCD9"
        font.pixelSize: 13
        leftPadding: 12
        verticalAlignment: Text.AlignVCenter
        horizontalAlignment: Text.AlignLeft
    }
}
