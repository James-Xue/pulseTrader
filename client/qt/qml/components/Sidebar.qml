import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// Left navigation rail, the macOS "source list" shape.
///
/// The flat list of eight labels became hard to scan once the app grew past
/// three pages, and nothing told the operator that the pages had keyboard
/// shortcuts. The rail now has:
/// 1. one line icon per page for pre-attentive scanning,
/// 2. three groups (Trading, Markets, Automation) plus a separated Settings,
/// 3. the Ctrl+N shortcut revealed on hover,
/// 4. the same rounded selection pill and hover tint as before.
Rectangle {
    id: root

    property int currentIndex: 0

    signal selected(int index)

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
        { kind: "section", label: "" },
        { kind: "item", label: qsTr("Settings"), icon: "settings",
          shortcut: "Ctrl+8", index: 7 }
    ]

    color: Style.sidebarBackground

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: Style.gapSmall
        spacing: 1

        Repeater {
            model: root.rows

            delegate: Item {
                id: rowItem

                required property var modelData
                Layout.fillWidth: true
                implicitHeight: "section" === modelData.kind ? 24 : 30

                SelectableText {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.leftMargin: 18
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    visible: "section" === modelData.kind
                             && modelData.label.length > 0
                    text: modelData.label
                    color: Style.labelText
                    font.pixelSize: 10
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.6
                }

                Rectangle {
                    id: pill

                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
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

                        anchors.left: parent.left
                        anchors.leftMargin: 9
                        anchors.verticalCenter: parent.verticalCenter
                        name: modelData.icon || "dashboard"
                        color: pill.selected ? "white" : Style.secondaryText
                    }

                    Text {
                        anchors.left: icon.right
                        anchors.leftMargin: 9
                        anchors.verticalCenter: parent.verticalCenter
                        text: modelData.label
                        color: pill.selected ? "white" : Style.text
                        font.pixelSize: Style.fontSize
                        font.weight: pill.selected ? Font.DemiBold : Font.Normal
                    }

                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 9
                        anchors.verticalCenter: parent.verticalCenter
                        text: modelData.shortcut || ""
                        color: pill.selected ? Qt.rgba(1, 1, 1, 0.65)
                                             : Style.tertiaryText
                        font.pixelSize: 9
                        visible: hover.containsMouse && !pill.selected
                    }

                    MouseArea {
                        id: hover

                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.selected(modelData.index)
                    }
                }
            }
        }

        Item { Layout.fillHeight: true }
    }
}
