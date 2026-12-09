import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Closed-trip history from the embedded GT ledger.
///
/// The runner publishes the newest 20 round trips at ~1 Hz; the engine caches
/// the document and get_gt_status returns it. Every row is net of fees, so
/// this view is the authoritative record the GT ledger keeps — the Orders page
/// remains the engine recorder's view.
///
/// Read-only: no order/cancel/close action exists here.
Dialog {
    id: root

    /// The full get_gt_status map (snapshot.team.ledger holds the rows).
    property var status: ({})

    readonly property var ledger: root.status && root.status.snapshot
                                 && root.status.snapshot.team
                                 ? (root.status.snapshot.team.ledger || ({}))
                                 : ({})
    readonly property var summary: root.ledger.summary || ({})
    readonly property var trips: root.ledger.trips || []

    /// Column ratios, shared by the header and every row. The last column
    /// (Net PnL) is flexible: it absorbs rounding and the width traded by the
    /// final separator. Header separators are draggable and preserve the
    /// total width, so the dialog never needs a horizontal scrollbar.
    property var columnRatios: [
        0.11, 0.11, 0.06, 0.07, 0.10, 0.10, 0.13, 0.13, 0.09, 0.10
    ]

    /// Row inner width (delegate width minus its 10 px side margins) minus the
    /// nine gaps: the pixel basis a ratio is converted from/into.
    readonly property real columnSpace:
        Math.max(1, tripList.width - 20 - 9 * Style.gapSmall)

    function columnWidth(index) {
        return Math.max(28, Math.floor(root.columnSpace
                                       * root.columnRatios[index]))
    }

    /// X of the drag handle after column `boundary` (0..8).
    function boundaryX(boundary) {
        const gap = Style.gapSmall
        let x = 0

        for (let i = 0; i <= boundary; ++i) {
            x += root.columnWidth(i) + gap
        }

        return x - gap / 2 - 3.5
    }

    /// Move width between two columns; boundary 8 trades against the flexible
    /// Net PnL column. Reassigning the array makes every binding re-evaluate.
    function resizeColumn(boundary, deltaRatio) {
        const last = root.columnRatios.length - 1

        if (boundary < 0 || boundary >= last) {
            return
        }

        const next = root.columnRatios.slice()
        const minRatio = 0.03

        if (boundary < last - 1) {
            const left = next[boundary] + deltaRatio
            const right = next[boundary + 1] - deltaRatio

            if (left < minRatio || right < minRatio) {
                return
            }

            next[boundary] = left
            next[boundary + 1] = right
        } else {
            let total = 0

            for (let i = 0; i < last; ++i) {
                total += next[i]
            }

            const flex = 1 - total
            const left = next[boundary] + deltaRatio
            const newFlex = flex - deltaRatio

            if (left < minRatio || newFlex < 0.06) {
                return
            }

            next[boundary] = left
        }

        root.columnRatios = next
    }

    /// `xau_team:<member>:<seq>` -> member; a plain strategy id stays as-is.
    function memberOf(strategyId) {
        const text = String(strategyId || "")
        const parts = text.split(":")
        return parts.length >= 2 ? parts[1] : text
    }

    function summaryText() {
        const trades = Number(root.summary.trades || 0)
        if (trades <= 0) {
            return qsTr("No closed GT trades yet")
        }
        const rate = Number(root.summary.win_rate || 0) * 100
        return qsTr("%1 closed · %2% win · net %3 USDT · fees %4 USDT")
            .arg(trades)
            .arg(rate.toFixed(1))
            .arg(Format.signed(root.summary.net_pnl))
            .arg(Format.money(root.summary.fees))
    }

    modal: true
    padding: 0
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    anchors.centerIn: Overlay.overlay
    width: Math.min(1000, Overlay.overlay ? Overlay.overlay.width - 40 : 1000)
    height: Math.min(560, Overlay.overlay ? Overlay.overlay.height - 40 : 560)

    background: Rectangle {
        color: Style.windowBackground
        radius: Style.radius
        border.width: 1
        border.color: Style.separator
    }

    contentItem: ColumnLayout {
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.margins: Style.pad
            spacing: Style.gap

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("GT ledger history")
                    color: Style.text
                    font.pixelSize: Style.titleSize
                    font.weight: Font.DemiBold
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.summaryText()
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                }
            }

            MacButton {
                text: qsTr("Close")
                onClicked: root.close()
            }
        }

        // Header row: same weights as the delegates so labels sit over their
        // Header row: same pixel widths as the delegates, plus a draggable
        // separator after each fixed column.
        Item {
            id: historyHeader
            Layout.fillWidth: true
            Layout.leftMargin: Style.pad + 10
            Layout.rightMargin: Style.pad + 10
            Layout.bottomMargin: Style.gapSmall
            Layout.preferredHeight: 26

            RowLayout {
                anchors.fill: parent
                spacing: Style.gapSmall

                Repeater {
                    model: [qsTr("Member"), qsTr("Symbol"), qsTr("Side"),
                            qsTr("Qty"), qsTr("Entry"), qsTr("Exit"),
                            qsTr("Opened"), qsTr("Closed"), qsTr("Fees"),
                            qsTr("Net PnL")]

                    delegate: SelectableText {
                        Layout.fillWidth: index >= root.columnRatios.length - 1
                        Layout.preferredWidth: index < root.columnRatios.length - 1
                                               ? root.columnWidth(index) : 0
                        Layout.minimumWidth: 0
                        horizontalAlignment: index >= 3 ? Text.AlignRight : Text.AlignLeft
                        text: modelData
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }
                }
            }

            Repeater {
                model: root.columnRatios.length - 1

                delegate: Item {
                    property int boundary: index
                    property point pressPoint

                    x: root.boundaryX(index)
                    y: 0
                    width: 7
                    height: parent.height
                    z: 2

                    Rectangle {
                        anchors.centerIn: parent
                        width: 1
                        height: parent.height
                        color: dragArea.pressed
                               ? Style.accent : Style.separator
                        opacity: dragArea.containsMouse
                                 || dragArea.pressed ? 0.9 : 0.25
                    }

                    MouseArea {
                        id: dragArea
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.SplitHCursor

                        onPressed: {
                            pressPoint = mapToItem(historyHeader,
                                                   mouse.x, mouse.y)
                        }
                        onPositionChanged: {
                            if (!pressed) {
                                return
                            }
                            const point = mapToItem(historyHeader,
                                                    mouse.x, mouse.y)
                            root.resizeColumn(
                                boundary,
                                (point.x - pressPoint.x)
                                    / root.columnSpace)
                        }
                    }
                }
            }
        }

        ListView {
            id: tripList
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: Style.pad
            Layout.rightMargin: Style.pad
            Layout.bottomMargin: Style.pad
            clip: true
            spacing: 4
            model: root.trips
            // Ten SelectableText cells per trip; recycle delegates so the
            // embedded GT ledger scrolls without rebuilding them.
            reuseItems: true
            cacheBuffer: 600

            delegate: Rectangle {
                required property var modelData
                required property int index

                width: ListView.view.width
                height: 34
                radius: Style.radiusSmall
                color: Style.contentBackground

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    spacing: Style.gapSmall

                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(0)
                        Layout.minimumWidth: 0
                        text: root.memberOf(modelData.strategy_id)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(1)
                        Layout.minimumWidth: 0
                        text: modelData.symbol || Format.dash
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(2)
                        Layout.minimumWidth: 0
                        text: modelData.side || Format.dash
                        color: "buy" === String(modelData.side).toLowerCase()
                               ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(3)
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.qty(modelData.quantity)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(4)
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.price(modelData.entry_price)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(5)
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.price(modelData.exit_price)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(6)
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.time(Number(modelData.opened_at_ns || 0) / 1e6)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(7)
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.time(Number(modelData.closed_at_ns || 0) / 1e6)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.columnWidth(8)
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.money(modelData.fees)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: 0
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.signed(modelData.net_pnl)
                        color: Number(modelData.net_pnl || 0) < 0
                               ? Style.downColor : Style.upColor
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                }
            }
        }

        SelectableText {
            Layout.fillWidth: true
            Layout.leftMargin: Style.pad
            Layout.rightMargin: Style.pad
            Layout.bottomMargin: Style.pad
            text: qsTr("Read-only · closed trips from the GT ledger, net of fees · newest 20")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
        }
    }
}
