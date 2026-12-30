import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// Standard page header: identity on the left, actions on the right.
///
/// Every page used to hand-roll this row with its own margins and type sizes;
/// five pages had no title at all. Using one header gives the window a stable
/// "you are here" anchor and a predictable place for status pills.
///
/// Actions are the header's default property:
///     PageHeader {
///         title: qsTr("Positions")
///         MacButton { text: qsTr("Refresh") }
///     }
Item {
    id: root

    property string title: ""
    property string subtitle: ""
    /// Array of { text, tone } pills rendered next to the title, e.g.
    /// [ { text: "PAPER", tone: "paper" }, { text: "LIVE", tone: "danger" } ]
    property var badges: []

    /// Caller-provided actions, laid out right-to-left in declaration order.
    default property alias actions: actionRow.data

    implicitHeight: Math.max(header.implicitHeight, 40) + 2 * Style.gap

    RowLayout {
        id: header

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        anchors.leftMargin: Style.pad
        anchors.rightMargin: Style.pad
        spacing: Style.gapLarge

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 2

            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gapSmall

                SelectableText {
                    text: root.title
                    color: Style.text
                    font.pixelSize: Style.fontSizeTitle
                    font.weight: Font.DemiBold
                    Layout.maximumWidth: root.width * 0.55
                }

                Repeater {
                    model: root.badges

                    delegate: StatusPill {
                        required property var modelData
                        text: modelData.text || ""
                        tone: modelData.tone || "neutral"
                        compact: true
                    }
                }

                Item { Layout.fillWidth: true }
            }

            SelectableText {
                Layout.fillWidth: true
                visible: root.subtitle.length > 0
                text: root.subtitle
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                elide: Text.ElideRight
            }
        }

        RowLayout {
            id: actionRow
            spacing: Style.gapSmall
        }
    }
}
