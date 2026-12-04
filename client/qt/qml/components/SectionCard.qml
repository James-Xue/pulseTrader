import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// Card with a title row and a consistent padded body.
///
/// It exists for two reasons:
/// 1. Several pages built the same bordered surface by hand with drifting
///    margins and radii.
/// 2. Collapsible sections let the dashboard demote audit detail without
///    hiding it: the paper-ledger reconciliation stays one click away but no
///    longer pushes balances below the fold.
///
/// Content is the default property and is laid out in a ColumnLayout:
///     SectionCard {
///         title: qsTr("Engine")
///         SelectableText { text: ... }
///     }
Rectangle {
    id: root

    property string title: ""
    property string subtitle: ""
    property bool collapsible: false
    property bool expanded: true

    default property alias content: body.data

    implicitHeight: column.implicitHeight + 2 * Style.pad
    radius: Style.radius
    color: Style.contentBackground
    border.width: 1
    border.color: Style.separator

    ColumnLayout {
        id: column

        anchors.fill: parent
        anchors.margins: Style.pad
        spacing: Style.gapSmall

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText {
                text: root.title
                visible: root.title.length > 0
                color: Style.text
                font.pixelSize: Style.sectionTitleSize
                font.weight: Font.DemiBold
            }

            SelectableText {
                Layout.fillWidth: true
                text: root.subtitle
                visible: root.subtitle.length > 0
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
            }

            Item { Layout.fillWidth: root.subtitle.length === 0 }

            Canvas {
                id: chevron

                visible: root.collapsible
                width: 12
                height: 12

                Connections {
                    target: root
                    function onExpandedChanged() { chevron.requestPaint() }
                }

                onPaint: {
                    const ctx = getContext("2d")
                    ctx.reset()
                    ctx.strokeStyle = Style.secondaryText
                    ctx.lineWidth = 1.6
                    ctx.lineCap = "round"
                    ctx.lineJoin = "round"
                    ctx.beginPath()
                    if (root.expanded) {
                        ctx.moveTo(2, 4)
                        ctx.lineTo(6, 8)
                        ctx.lineTo(10, 4)
                    } else {
                        ctx.moveTo(4, 2)
                        ctx.lineTo(8, 6)
                        ctx.lineTo(4, 10)
                    }
                    ctx.stroke()
                }

                MouseArea {
                    anchors.fill: parent
                    anchors.margins: -4
                    enabled: root.collapsible
                    cursorShape: enabled ? Qt.PointingHandCursor
                                         : Qt.ArrowCursor
                    onClicked: root.expanded = !root.expanded
                }
            }
        }

        ColumnLayout {
            id: body

            Layout.fillWidth: true
            visible: !root.collapsible || root.expanded
            spacing: Style.gapSmall
        }
    }
}
