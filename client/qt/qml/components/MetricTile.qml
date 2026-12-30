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
    /// Dense variant for secondary views (e.g. the trade-history summary):
    /// smaller value, normal weight, shorter tile. The main dashboard keeps
    /// the default.
    property bool compact: false

    /// The old fixed 180 px width made a four-tile row overflow the 860 px
    /// minimum window once the sidebar and padding were subtracted. A soft
    /// minimum lets the grid shrink instead of clipping the last tile.
    implicitWidth: 140
    Layout.minimumWidth: 110
    Layout.fillWidth: true
    implicitHeight: root.compact ? 56 : 84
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
            font.pixelSize: Style.fontSizeSmall
        }

        SelectableText {
            text: root.present ? root.value : qsTr("unknown")
            color: root.present ? root.valueColor : Style.secondaryText
            font.pixelSize: root.compact ? Style.fontSize : Style.titleSize
            font.bold: !root.compact
            width: parent.width
        }
    }
}
