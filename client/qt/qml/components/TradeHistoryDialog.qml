import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Read-only CFD trade history for one engine.
///
/// Opened from the Dashboard's LIVE / SIM account cards. The data comes from
/// the controller's existing get_trade_history poll (merged into round trips
/// by EngineController::mergedTradeHistory); this dialog only filters the rows
/// to the CFD market and renders them. It never places or changes anything.
Dialog {
    id: root

    property var controller
    property string accountTitle: qsTr("LIVE")
    property string tone: "live"
    property string endpoint: ""

    title: qsTr("%1 · CFD trade history").arg(root.accountTitle)
    modal: false
    /// Own top-level window. As an in-window popup, the dialog's Overlay
    /// covered the frameless main window's 4 px resize zones and the operator
    /// could not resize the client while it was open.
    popupType: Popup.Window
    width: 960
    height: 640
    standardButtons: Dialog.NoButton

    background: Rectangle {
        color: Style.contentBackground
        radius: Style.radius
        border.color: Style.separator
    }

    onOpened: if (root.controller) root.controller.fetchTradeHistory()
    onClosed: if (root.controller) root.controller.setHistoryRange(0, 0)

    /// Market of a merged round trip, mirroring OrdersPage.orderMarket():
    /// the entry leg wins, an orphan exit group falls back to its first leg.
    function marketOf(order) {
        const legs = order.legs || []
        let fallback = ""
        for (let i = 0; i < legs.length; ++i) {
            const market = String(legs[i].market_type || "")
            if (fallback === "") {
                fallback = market
            }
            if (legs[i].is_exit !== true) {
                return market
            }
        }
        return fallback
    }

    readonly property var rows: {
        const orders = root.controller ? root.controller.mergedTradeHistory : []
        const out = []
        for (let i = 0; i < orders.length; ++i) {
            const order = orders[i]
            const cfd = (root.marketOf(order) === "cfd")
                        || (String(order.symbol || "").toUpperCase() === "XAUUSD")
            if (cfd) {
                out.push(order)
            }
        }
        return out
    }

    readonly property var stats: {
        let closed = 0
        let wins = 0
        let net = 0
        let fees = 0
        for (let i = 0; i < root.rows.length; ++i) {
            const row = root.rows[i]
            fees += Number(row.fees || 0)
            if (row.status !== "closed") {
                continue
            }
            closed += 1
            net += Number(row.pnl || 0)
            if (Number(row.pnl || 0) > 0) {
                wins += 1
            }
        }
        return {
            closed: closed,
            winRate: closed > 0 ? (100 * wins / closed) : 0,
            net: net,
            fees: fees
        }
    }

    readonly property int lastHistoryMs: root.controller
                                         ? root.controller.lastHistoryMs : 0
    readonly property bool loading: root.controller
                                    ? root.lastHistoryMs <= 0 : false
    readonly property bool canLoadOlder: root.controller
                                         ? root.controller.canLoadOlderHistory
                                         : false

    function rowTime(ms) {
        const value = Number(ms || 0)
        return value > 0 ? Qt.formatDateTime(new Date(value), "MM-dd HH:mm")
                         : "—"
    }

    contentItem: ColumnLayout {
        spacing: Style.gapSmall

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            StatusPill {
                text: root.accountTitle
                tone: root.tone
                compact: true
            }

            SelectableText {
                text: "CFD"
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            SelectableText {
                text: root.endpoint
                color: Style.tertiaryText
                font.pixelSize: 10
            }

            Item { Layout.fillWidth: true }

            FreshnessLabel {
                lastUpdatedMs: root.lastHistoryMs
                prefix: qsTr("history")
                warningAfterMs: 15000
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: 4
            columnSpacing: Style.gap

            MetricTile {
                Layout.fillWidth: true
                compact: true
                label: qsTr("Round trips")
                value: root.loading ? "—" : String(root.stats.closed)
            }
            MetricTile {
                Layout.fillWidth: true
                compact: true
                label: qsTr("Net PnL")
                present: !root.loading
                value: root.loading ? "—" : "%1 USDT".arg(root.stats.net.toFixed(2))
                valueColor: root.stats.net >= 0 ? Style.upColor : Style.downColor
            }
            MetricTile {
                Layout.fillWidth: true
                compact: true
                label: qsTr("Fees")
                present: !root.loading
                value: root.loading ? "—" : "%1 USDT".arg(root.stats.fees.toFixed(2))
            }
            MetricTile {
                Layout.fillWidth: true
                compact: true
                label: qsTr("Win rate")
                present: !root.loading && root.stats.closed > 0
                value: root.loading ? "—"
                       : (root.stats.closed > 0
                          ? "%1%".arg(root.stats.winRate.toFixed(1)) : "—")
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText { Layout.preferredWidth: 110; text: qsTr("Open time"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall }
            SelectableText { Layout.preferredWidth: 110; text: qsTr("Close time"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall }
            SelectableText { Layout.preferredWidth: 50; text: qsTr("Side"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall }
            SelectableText { Layout.preferredWidth: 70; text: qsTr("Qty"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall; horizontalAlignment: Text.AlignRight }
            SelectableText { Layout.preferredWidth: 90; text: qsTr("Entry"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall; horizontalAlignment: Text.AlignRight }
            SelectableText { Layout.preferredWidth: 90; text: qsTr("Exit"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall; horizontalAlignment: Text.AlignRight }
            SelectableText { Layout.preferredWidth: 90; text: qsTr("PnL"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall; horizontalAlignment: Text.AlignRight }
            SelectableText { Layout.preferredWidth: 80; text: qsTr("Fees"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall; horizontalAlignment: Text.AlignRight }
            SelectableText { Layout.fillWidth: true; text: qsTr("Strategy"); color: Style.tertiaryText; font.pixelSize: Style.fontSizeSmall }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: Style.radius
            color: Style.contentBackground
            border.width: 1
            border.color: Style.separator

            ListView {
                id: historyList
                anchors.fill: parent
                anchors.margins: Style.gapSmall
                clip: true
                model: root.rows
                spacing: 2

                delegate: Rectangle {
                    required property var modelData
                    required property int index

                    width: historyList.width
                    implicitHeight: rowLayout.implicitHeight + 4
                    // Zebra striping keeps rows traceable without making the
                    // dialog louder (the operator asked for a quiet screen).
                    color: index % 2 === 0 ? "transparent"
                                           : Style.controlBackgroundHover

                    readonly property var row: modelData

                    RowLayout {
                        id: rowLayout
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Style.gapSmall

                        SelectableText {
                            Layout.preferredWidth: 110
                            text: root.rowTime(row.entry_time_ms)
                            color: Style.secondaryText
                            font.pixelSize: 11
                        }
                        SelectableText {
                            Layout.preferredWidth: 110
                            text: root.rowTime(row.exit_time_ms)
                            color: Style.secondaryText
                            font.pixelSize: 11
                        }
                        SelectableText {
                            Layout.preferredWidth: 50
                            text: row.side === undefined ? "" : String(row.side)
                            color: "buy" === row.side ? Style.success : Style.danger
                            font.pixelSize: 11
                        }
                        SelectableText {
                            Layout.preferredWidth: 70
                            text: row.quantity === undefined ? "" : String(row.quantity)
                            color: Style.text
                            font.pixelSize: 11
                            horizontalAlignment: Text.AlignRight
                        }
                        SelectableText {
                            Layout.preferredWidth: 90
                            text: Number(row.entry_price || 0).toFixed(2)
                            color: Style.text
                            font.pixelSize: 11
                            horizontalAlignment: Text.AlignRight
                        }
                        SelectableText {
                            Layout.preferredWidth: 90
                            text: Number(row.exit_price || 0) > 0
                                  ? Number(row.exit_price).toFixed(2) : "—"
                            color: Style.text
                            font.pixelSize: 11
                            horizontalAlignment: Text.AlignRight
                        }
                        SelectableText {
                            Layout.preferredWidth: 90
                            text: Number(row.pnl || 0).toFixed(2)
                            color: Number(row.pnl || 0) >= 0 ? Style.upColor : Style.downColor
                            font.pixelSize: 11
                            horizontalAlignment: Text.AlignRight
                        }
                        SelectableText {
                            Layout.preferredWidth: 80
                            text: Number(row.fees || 0).toFixed(2)
                            color: Style.secondaryText
                            font.pixelSize: 11
                            horizontalAlignment: Text.AlignRight
                        }
                        SelectableText {
                            Layout.fillWidth: true
                            text: row.strategy === undefined ? "" : String(row.strategy)
                            color: Style.secondaryText
                            font.pixelSize: 11
                            elide: Text.ElideRight
                        }
                    }
                }

                SelectableText {
                    anchors.centerIn: parent
                    width: parent.width - 2 * Style.pad
                    visible: historyList.count === 0
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    text: root.loading ? qsTr("Loading trade history…")
                                       : qsTr("No CFD trades recorded")
                    color: Style.tertiaryText
                    font.pixelSize: Style.fontSizeSmall
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            MacButton {
                text: qsTr("Refresh")
                onClicked: if (root.controller) root.controller.fetchTradeHistory()
            }

            MacButton {
                text: qsTr("Load older")
                visible: root.canLoadOlder
                onClicked: if (root.controller) root.controller.fetchOlderTradeHistory()
            }

            Item { Layout.fillWidth: true }

            MacButton {
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
    }
}
