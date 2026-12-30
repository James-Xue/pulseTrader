import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Left navigation rail, the macOS "source list" shape.
///
/// The rail can collapse to an icon-only strip (56 px) so the content pages
/// gain ~150 px on narrow windows; the state is persisted by Main.qml under
/// [ui] sidebarCollapsed and can be toggled from the header chevron or
/// Ctrl+B. The expanded form keeps:
/// 1. one line icon per page for pre-attentive scanning,
/// 2. three groups (Trading, Markets, Automation) plus a separated Settings,
/// 3. the Ctrl+N shortcut revealed on hover.
Rectangle {
    id: root

    property int currentIndex: 0
    /// Icon-only rail. Main.qml owns the persisted value and the width.
    property bool collapsed: false

    signal selected(int index)
    signal toggleRequested()

    /// A flat row list so a Repeater can mix group labels and items without
    /// computing nested indices. `index` is the page index used by Main.qml.
    readonly property var rows: [
        { kind: "item", label: qsTr("Dashboard"), icon: "dashboard",
          shortcut: "Ctrl+1", index: 0 },
        { kind: "item", label: qsTr("Positions"), icon: "positions",
          shortcut: "Ctrl+2", index: 1 },
        { kind: "item", label: qsTr("Orders"), icon: "orders",
          shortcut: "Ctrl+3", index: 2 },
        { kind: "section", label: qsTr("Markets") },
        { kind: "item", label: qsTr("Signals"), icon: "signals",
          shortcut: "Ctrl+4", index: 3 },
        { kind: "item", label: qsTr("Market"), icon: "market",
          shortcut: "Ctrl+5", index: 4 },
        { kind: "section", label: qsTr("Automation") },
        { kind: "item", label: qsTr("Gold Traders"), icon: "gold",
          shortcut: "Ctrl+6", index: 5 },
        { kind: "item", label: qsTr("Team"), icon: "team",
          shortcut: "Ctrl+7", index: 6 },
        { kind: "item", label: qsTr("Accounts"), icon: "accounts",
          shortcut: "Ctrl+9", index: 7 },
        { kind: "section", label: "" },
        { kind: "item", label: qsTr("Settings"), icon: "settings",
          shortcut: "Ctrl+8", index: 8 }
    ]

    color: Style.sidebarBackground

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: Style.gapSmall
        spacing: 1

        // -- Collapse / expand control -------------------------------------
        //
        // A chevron in the rail header, the macOS sidebar idiom. It stays in
        // the same vertical slot in both states so the first navigation item
        // never jumps.
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 26

            Rectangle {
                id: toggleButton

                width: 22
                height: 22
                radius: Style.radiusSmall
                // Explicit x/y instead of conditional anchors: QML ignores an
                // undefined anchor assignment, so a bound anchor would stay
                // stuck to whichever side was set first.
                y: Math.round((parent.height - height) / 2)
                x: root.collapsed ? Math.round((parent.width - width) / 2)
                                  : parent.width - width - 8
                color: toggleHover.containsMouse ? Style.hoverRow
                                                 : "transparent"

                Canvas {
                    id: chevron

                    anchors.centerIn: parent
                    width: 12
                    height: 12

                    Connections {
                        target: root
                        function onCollapsedChanged() { chevron.requestPaint() }
                    }

                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.reset()
                        ctx.strokeStyle = Style.secondaryText
                        ctx.lineWidth = 1.6
                        ctx.lineCap = "round"
                        ctx.lineJoin = "round"
                        ctx.beginPath()
                        if (root.collapsed) {
                            // Point right: "open the rail again".
                            ctx.moveTo(4, 2)
                            ctx.lineTo(8, 6)
                            ctx.lineTo(4, 10)
                        } else {
                            // Point left: "fold the rail away".
                            ctx.moveTo(8, 2)
                            ctx.lineTo(4, 6)
                            ctx.lineTo(8, 10)
                        }
                        ctx.stroke()
                    }
                }

                MouseArea {
                    id: toggleHover

                    anchors.fill: parent
                    anchors.margins: -2
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.toggleRequested()
                }

                ToolTip.visible: toggleHover.containsMouse
                ToolTip.text: root.collapsed ? qsTr("Expand sidebar")
                                             : qsTr("Collapse sidebar")
                ToolTip.delay: 400
            }
        }

        Repeater {
            model: root.rows

            delegate: Item {
                id: rowItem

                required property var modelData
                Layout.fillWidth: true
                // Group labels disappear with the text; a zero-height row
                // keeps the Repeater's index mapping intact.
                implicitHeight: "section" === modelData.kind
                                ? (root.collapsed ? 0 : 24)
                                : 30
                visible: !("section" === modelData.kind && root.collapsed)

                SelectableText {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 18
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    visible: "section" === modelData.kind
                             && !root.collapsed
                             && modelData.label.length > 0
                    text: modelData.label
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeCaption
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.6
                }

                Rectangle {
                    id: pill

                    anchors.fill: parent
                    anchors.leftMargin: root.collapsed ? 12 : 10
                    anchors.rightMargin: root.collapsed ? 12 : 10
                    visible: "item" === modelData.kind
                    radius: Style.radiusSmall
                    color: {
                        if (modelData.index === root.currentIndex) {
                            return Style.selection
                        }
                        return hover.containsMouse ? Style.hoverRow
                                                   : "transparent"
                    }

                    readonly property bool selected:
                        modelData.index === root.currentIndex

                    NavIcon {
                        id: icon

                        // Same conditional-anchor caveat as the toggle: place
                        // the icon with x/y so collapsing re-centres it.
                        y: Math.round((parent.height - height) / 2)
                        x: root.collapsed
                           ? Math.round((parent.width - width) / 2) : 9
                        name: modelData.icon || "dashboard"
                        color: pill.selected ? "white" : Style.secondaryText
                    }

                    Text {
                        anchors.left: icon.right
                        anchors.leftMargin: 9
                        anchors.verticalCenter: parent.verticalCenter
                        visible: !root.collapsed
                        text: modelData.label
                        color: pill.selected ? "white" : Style.text
                        font.pixelSize: Style.fontSize
                        font.weight: pill.selected ? Font.DemiBold : Font.Normal
                    }

                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 9
                        anchors.verticalCenter: parent.verticalCenter
                        visible: !root.collapsed && hover.containsMouse
                                 && !pill.selected
                        text: modelData.shortcut || ""
                        color: pill.selected ? Qt.rgba(1, 1, 1, 0.65)
                                             : Style.tertiaryText
                        font.pixelSize: Style.fontSizeMicro
                    }

                    MouseArea {
                        id: hover

                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.selected(modelData.index)
                    }

                    // Collapsed rows have no visible label; the tooltip is the
                    // only way to identify an icon before clicking it.
                    ToolTip.visible: root.collapsed && hover.containsMouse
                    ToolTip.text: modelData.label
                    ToolTip.delay: 350
                }
            }
        }

        Item { Layout.fillHeight: true }
    }
}
