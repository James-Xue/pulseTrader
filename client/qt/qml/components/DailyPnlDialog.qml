import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Per-day P&L roll-up over the merged round trips the history table shows.
///
/// The caller passes the rows it is currently displaying (OrdersPage applies
/// its strategy, market and time filters first), so this view can never
/// disagree with the table behind it. The grouping itself lives in
/// EngineController::dailyPnl(), which owns the one definition:
/// 1. one bucket per Beijing (UTC+8) calendar day (the row's `dateKey`, else
///    derived from its exit-else-entry timestamp) — the accounting day rolls
///    at 00:00 CST, the calendar the operator reads;
/// 2. `trades` counts closed round trips, `open` counts the rest;
/// 3. `net` is realised P&L after both legs' fees; `fees` sums every trip
///    that day;
/// 4. `strategyNet` / `manualNet` split the realised net by opening origin
///    (manual = operator trade opened outside the engine, or an orphan
///    external-close exit); `net` is always their sum (overall P&L).
DialogWindow {
    id: root

    /// Live roll-up: while the window is open, refresh the inputs so a close
    /// that lands after opening updates the row and the footer.
    Timer {
        interval: 5000
        running: root.opened
        repeat: true
        onTriggered: if (root.controller) root.controller.fetchTradeHistory()
    }

    property var controller
    /// Merged round trips, already filtered by the opening page.
    property var orders: []
    /// Account or filter description shown in the title.
    property string scopeLabel: ""

    title: qsTr("Daily P&L · %1").arg(root.scopeLabel)
    width: 920
    height: 540
    minimumWidth: 760
    minimumHeight: 360

    readonly property var days: root.controller
                                 ? root.controller.dailyPnl(root.orders) : []

    /// Totals over the loaded window. They are a sum of the rows above, so the
    /// footer always equals the table; the engine's whole-window summary is a
    /// different (fill-level) figure and is not mixed in here.
    readonly property var totals: {
        let trades = 0
        let open = 0
        let wins = 0
        let net = 0
        let strategyNet = 0
        let manualNet = 0
        let fees = 0
        for (let i = 0; i < root.days.length; ++i) {
            const day = root.days[i]
            trades += Number(day.trades || 0)
            open += Number(day.open || 0)
            wins += Number(day.wins || 0)
            net += Number(day.net || 0)
            strategyNet += Number(day.strategyNet || 0)
            manualNet += Number(day.manualNet || 0)
            fees += Number(day.fees || 0)
        }
        return {
            trades: trades,
            open: open,
            wins: wins,
            net: net,
            strategyNet: strategyNet,
            manualNet: manualNet,
            fees: fees,
            winRate: trades > 0 ? wins / trades : 0
        }
    }

    function dateLabel(key) {
        if (!key) {
            return Format.dash
        }
        return Qt.formatDate(new Date(key + "T00:00:00"), "yyyy-MM-dd ddd")
    }

    function rateText(bucket) {
        const trades = Number(bucket.trades || 0)
        if (trades <= 0) {
            return Format.dash
        }
        return (100 * Number(bucket.wins || 0) / trades).toFixed(1) + "%"
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Style.gap
        spacing: Style.gapSmall

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("One row per Beijing (UTC+8) calendar day, 00:00 to 00:00. Net P&L counts closed round trips only; open trips are counted separately and carry no realised result. Strategy and manual P&L split the realised net by opening origin (manual = an operator trade opened outside the engine, or an external close whose entry leg is missing); total is their sum.")
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: Text.WordWrap
        }

        // -- Header ---------------------------------------------------------
        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                text: qsTr("Day")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
            }
            SelectableText {
                Layout.preferredWidth: 60
                text: qsTr("Closed")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
            SelectableText {
                Layout.preferredWidth: 50
                text: qsTr("Open")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
            SelectableText {
                Layout.preferredWidth: 80
                text: qsTr("Win rate")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
            SelectableText {
                Layout.preferredWidth: 110
                text: qsTr("Strategy P&L")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
            SelectableText {
                Layout.preferredWidth: 110
                text: qsTr("Manual P&L")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
            SelectableText {
                Layout.preferredWidth: 110
                text: qsTr("Total P&L")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
            SelectableText {
                Layout.preferredWidth: 90
                text: qsTr("Fees")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignRight
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Style.hairline
            color: Style.separator
        }

        // -- One row per day -------------------------------------------------
        ListView {
            id: dayList

            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: root.days
            spacing: 0

            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            delegate: Rectangle {
                required property var modelData
                required property int index

                width: dayList.width
                height: 30
                color: index % 2 === 0 ? "transparent" : Style.rowAlternate

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 4
                    anchors.rightMargin: 4
                    spacing: Style.gapSmall

                    SelectableText {
                        Layout.fillWidth: true
                        text: root.dateLabel(modelData.dateKey)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                    SelectableText {
                        Layout.preferredWidth: 60
                        text: String(modelData.trades)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 50
                        text: String(modelData.open)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 80
                        text: root.rateText(modelData)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 110
                        text: Format.signed(modelData.strategyNet)
                        color: Number(modelData.strategyNet) >= 0
                               ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 110
                        text: Format.signed(modelData.manualNet)
                        color: Number(modelData.manualNet) >= 0
                               ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 110
                        text: Format.signed(modelData.net)
                        color: Number(modelData.net) >= 0
                               ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 90
                        text: Format.fee(modelData.fees)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                        horizontalAlignment: Text.AlignRight
                    }
                }
            }

            SelectableText {
                anchors.centerIn: parent
                width: parent.width - 2 * Style.pad
                visible: dayList.count === 0
                horizontalAlignment: Text.AlignHCenter
                text: qsTr("No trades in the selected window")
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Style.hairline
            color: Style.separator
        }

        // -- Footer ----------------------------------------------------------
        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                text: qsTr("All days · %1 closed · %2 open · win rate %3 · strategy %4 · manual %5 · total %6 · fees %7")
                      .arg(root.totals.trades)
                      .arg(root.totals.open)
                      .arg(root.totals.trades > 0
                           ? (100 * root.totals.winRate).toFixed(1) + "%"
                           : Format.dash)
                      .arg(Format.signed(root.totals.strategyNet))
                      .arg(Format.signed(root.totals.manualNet))
                      .arg(Format.signed(root.totals.net))
                      .arg(Format.fee(root.totals.fees))
            }

            FreshnessLabel {
                lastUpdatedMs: root.controller ? root.controller.lastHistoryMs : 0
                prefix: qsTr("history")
            }

            MacButton {
                text: qsTr("Refresh")
                onClicked: if (root.controller) root.controller.fetchTradeHistory()
            }

            MacButton {
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
    }
}
