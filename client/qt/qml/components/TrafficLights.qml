pragma ComponentBehavior: Bound

import QtQuick
import Pulse.Client

/// The three macOS window controls.
///
/// The window is frameless (see Main.qml), so these carry the real behaviour:
/// close, minimize, and maximize/restore. Colours are the macOS traffic-light
/// values; the subtle border keeps the yellow button visible on a light title
/// bar. Requirement #14 (2026-12-30) supersedes the operator's 2026-11-16
/// mapping and placement: the buttons follow the standard macOS order and
/// semantics at the top-left — red closes, yellow minimizes, green
/// maximizes/restores. Hovering the group reveals the macOS ×/−/+ glyphs.
/// Since the close-to-tray feature, red triggers the main window's close
/// request, which TrayController intercepts and turns into hiding the window
/// while a system tray is available.
Row {
    id: root

    /// The ApplicationWindow these buttons control.
    property var target

    /// True while the pointer is over the traffic-light group; drives the
    /// macOS glyphs on all three buttons.
    readonly property bool groupHovered: groupHover.hovered

    spacing: 8

    HoverHandler {
        id: groupHover
    }

    Repeater {
        model: [
            { base: "#FF5F57", hover: "#E0443E", action: "close", glyph: "×" },
            { base: "#FEBC2E", hover: "#DEA123", action: "minimize", glyph: "−" },
            { base: "#28C840", hover: "#1DAD35", action: "maximize", glyph: "+" }
        ]

        delegate: Rectangle {
            id: dot

            required property var modelData

            width: 12
            height: 12
            radius: Style.radiusControl
            color: area.containsMouse ? dot.modelData.hover : dot.modelData.base
            border.width: 1
            border.color: Qt.rgba(0.0, 0.0, 0.0, 0.09)

            // macOS shows ×, − and + on the group while it is hovered. The
            // Text carries no pointer handling and is declared before the
            // MouseArea, so the MouseArea stays on top and receives every
            // click; being centred on the fixed 12 px dot it never shifts the
            // Row layout. Black at 0.9 alpha keeps every glyph at least 4.5:1
            // on the base and hovered dot colours; the tightest case is the
            // red hover dot at 4.75:1.
            Text {
                anchors.centerIn: parent
                visible: root.groupHovered
                text: dot.modelData.glyph
                color: Qt.rgba(0.0, 0.0, 0.0, 0.9)
                font.pixelSize: Style.fontSizeCaption
                font.weight: Font.Bold
            }

            MouseArea {
                id: area
                anchors.fill: parent
                hoverEnabled: true
                onClicked: {
                    if (!root.target) {
                        return
                    }
                    if (dot.modelData.action === "close") {
                        root.target.close()
                    } else if (dot.modelData.action === "minimize") {
                        root.target.showMinimized()
                    } else if (root.target.visibility === Window.Maximized) {
                        root.target.showNormal()
                    } else {
                        root.target.showMaximized()
                    }
                }
            }
        }
    }
}
