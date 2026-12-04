import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// One label/value pair. `present` separates "the engine did not report this"
/// from "the value is zero", which matters for balances.
Rectangle {
    id: root

    property string label: ""
    property string value: "—"
    property bool present: true
    property color valueColor: Style.text

    /// The old fixed 180 px width made a four-tile row overflow the 860 px
    /// minimum window once the sidebar and padding were subtracted. A soft
    /// minimum lets the grid shrink instead of clipping the last tile.
    implicitWidth: 140
    Layout.minimumWidth: 110
    Layout.fillWidth: true
    implicitHeight: 84
    radius: Style.radius
    color: Style.contentBackground
    border.color: Style.separator

    Column {
        anchors.fill: parent
        anchors.margins: Style.pad
        spacing: 6

        SelectableText {
            text: root.label
            color: Style.secondaryText
            font.pixelSize: 11
        }

        SelectableText {
            text: root.present ? root.value : qsTr("unknown")
            color: root.present ? root.valueColor : Style.secondaryText
            font.pixelSize: 20
            font.bold: true
            width: parent.width
        }
    }
}
