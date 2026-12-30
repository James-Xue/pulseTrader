import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Explicit data state for a list or panel.
///
/// "No rows" is only an empty state once a fetch has actually succeeded. This
/// component makes the distinction visible instead of letting a bare "No
/// data" label stand in for loading, disconnection and failure at once:
///     StateView {
///         state: root.controller.positionsModel.count > 0 ? "ready"
///                : (root.controller.lastPositionsMs <= 0 ? "loading"
///                   : (root.controller.connectionState === ... ? "error" : "empty"))
///     }
Item {
    id: root

    /// loading | empty | error | ready
    property string state: "ready"
    property string title: ""
    property string message: ""
    property string actionText: ""

    signal actionTriggered

    visible: "ready" !== root.state
    implicitHeight: column.implicitHeight

    ColumnLayout {
        id: column

        anchors.centerIn: parent
        width: Math.min(parent.width - 2 * Style.pad, 420)
        spacing: Style.gapSmall

        BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            visible: "loading" === root.state
            running: visible
            implicitWidth: 28
            implicitHeight: 28
        }

        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            visible: "error" === root.state
            width: 30
            height: 30
            radius: Style.radiusPill
            color: Qt.rgba(Style.danger.r, Style.danger.g, Style.danger.b, 0.16)

            Text {
                anchors.centerIn: parent
                text: "!"
                color: Style.danger
                font.pixelSize: Style.fontSizeHeading
                font.bold: true
            }
        }

        SelectableText {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            visible: root.title.length > 0
            text: root.title
            color: "error" === root.state ? Style.danger : Style.secondaryText
            font.pixelSize: Style.fontSize
            font.weight: Font.DemiBold
            wrapMode: TextEdit.Wrap
        }

        SelectableText {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            visible: root.message.length > 0
            text: root.message
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }

        MacButton {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Style.gapSmall
            visible: root.actionText.length > 0
            text: root.actionText
            onClicked: root.actionTriggered()
        }
    }
}
