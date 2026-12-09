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
    readonly property var weights: [1.1, 1.1, 0.6, 0.7, 1.0, 1.0, 1.3, 1.3, 0.9, 1.0]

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
        // columns at any dialog width.
        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: Style.pad + 10
            Layout.rightMargin: Style.pad + 10
            Layout.bottomMargin: Style.gapSmall
            spacing: Style.gapSmall

            Repeater {
                model: [qsTr("Member"), qsTr("Symbol"), qsTr("Side"),
                        qsTr("Qty"), qsTr("Entry"), qsTr("Exit"),
                        qsTr("Opened"), qsTr("Closed"), qsTr("Fees"),
                        qsTr("Net PnL")]

                delegate: SelectableText {
                    Layout.fillWidth: true
                    Layout.preferredWidth: root.weights[index]
                    Layout.minimumWidth: 0
                    horizontalAlignment: index >= 3 ? Text.AlignRight : Text.AlignLeft
                    text: modelData
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
            }
        }

        ListView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: Style.pad
            Layout.rightMargin: Style.pad
            Layout.bottomMargin: Style.pad
            clip: true
            spacing: 4
            model: root.trips

            delegate: Rectangle {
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
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[0]
                        Layout.minimumWidth: 0
                        text: root.memberOf(modelData.strategy_id)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[1]
                        Layout.minimumWidth: 0
                        text: modelData.symbol || Format.dash
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[2]
                        Layout.minimumWidth: 0
                        text: modelData.side || Format.dash
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[3]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.qty(modelData.quantity)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[4]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.price(modelData.entry_price)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[5]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.price(modelData.exit_price)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[6]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.time(Number(modelData.opened_at_ns || 0) / 1e6)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[7]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.time(Number(modelData.closed_at_ns || 0) / 1e6)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[8]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.money(modelData.fees)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[9]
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
