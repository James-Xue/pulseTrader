import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import Pulse.Client

/// Read-only market-scoped trade history for one engine.
///
/// Opened from the Dashboard's LIVE / SIM account cards. The data comes from
/// the controller's existing get_trade_history poll (merged into round trips
/// by EngineController::mergedTradeHistory); this dialog filters the rows to
/// `marketFilter` ("cfd" for gold, "futures" for the ETH simulation) and
/// renders them. It never places or changes anything.
///
/// The table is laid out from one shared column model (`columns`): the header
/// and every row are generated from the same ratios, inside the same width, so
/// a header label can never drift away from the values below it. Numeric
/// columns use the tabular mono face for the same reason.
Dialog {
    id: root

    property var controller
    property string accountTitle: qsTr("LIVE")
    property string tone: "live"
    property string endpoint: ""
    /// Market the table is scoped to: "cfd" for the gold desk (the default,
    /// historical behaviour) or "futures" for the weekend ETH simulation.
    property string marketFilter: "cfd"

    readonly property string marketLabel: "futures" === root.marketFilter
                                          ? qsTr("Futures") : qsTr("CFD")

    title: qsTr("%1 · %2 trade history")
           .arg(root.accountTitle).arg(root.marketLabel)
    modal: false
    /// Own top-level window. As an in-window popup, the dialog's Overlay
    /// covered the frameless main window's 4 px resize zones and the operator
    /// could not resize the client while it was open.
    popupType: Popup.Window
    width: 1000
    height: 600
    padding: Style.gap
    standardButtons: Dialog.NoButton

    background: Rectangle {
        color: Style.contentBackground
        radius: Style.radius
        border.color: Style.separator
    }

    /// The window the dashboard dialog borrowed from the Orders page when it
    /// opened, restored on close so opening history here never leaves the
    /// Orders page's filter row mutated.
    property double savedFromMs: 0
    property double savedToMs: 0
    property bool hasSavedRange: false

    onOpened: {
        if (!root.controller) return
        root.savedFromMs = root.controller.historyFromMs
        root.savedToMs = root.controller.historyToMs
        root.hasSavedRange = true
        // The dashboard dialog has no filter row of its own: show the whole
        // loaded history for this account instead of silently inheriting
        // whatever the Orders page happened to have selected.
        if (root.savedFromMs > 0 || root.savedToMs > 0) {
            root.controller.setHistoryRange(0, 0) // also triggers the fetch
        } else {
            root.controller.fetchTradeHistory()
        }
    }
    onClosed: {
        if (!root.controller || !root.hasSavedRange) return
        root.hasSavedRange = false
        if (root.controller.historyFromMs !== root.savedFromMs
            || root.controller.historyToMs !== root.savedToMs) {
            root.controller.setHistoryRange(root.savedFromMs, root.savedToMs)
        }
    }

    /// Live history: while the window is open, keep the merged rows, the
    /// summary strip and the per-day dividers current as trades close.
    Timer {
        interval: 5000
        running: root.opened
        repeat: true
        onTriggered: if (root.controller) root.controller.fetchTradeHistory()
    }

    /// Bring this popup window back after the operator minimized it or sent
    /// it behind another window. `open()` on an already-open Popup is a
    /// no-op, so the dashboard calls this on every history click.
    function bringToFront() {
        const item = root.contentItem
        const win = item ? item.Window.window : null
        if (!win) {
            return
        }
        // showNormal() restores a minimized window; raise/requestActivate
        // then put it above the parent window and give it keyboard focus.
        if (Window.Minimized === win.visibility) {
            win.showNormal()
        }
        win.raise()
        win.requestActivate()
    }

    // -- Data ---------------------------------------------------------------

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

    /// Strategy scope for the whole view. "" means every strategy in the
    /// loaded page; a member label narrows the table, the summary strip and
    /// the daily P&L roll-up together.
    property string strategyFilter: ""

    /// Distinct strategy labels present in the loaded page, sorted for a
    /// stable selector.
    readonly property var strategyKeys: {
        const seen = {}
        for (let i = 0; i < root.rows.length; ++i) {
            const key = root.strategyLabel(root.rows[i])
            if ("" !== key && Format.dash !== key) {
                seen[key] = true
            }
        }
        return Object.keys(seen).sort()
    }

    /// The rows shown for the current strategy scope. Every downstream
    /// aggregate reads this, so a selected strategy can never disagree with
    /// the table above it.
    readonly property var filteredRows: {
        if ("" === root.strategyFilter) {
            return root.rows
        }
        const out = []
        for (let i = 0; i < root.rows.length; ++i) {
            if (root.strategyLabel(root.rows[i]) === root.strategyFilter) {
                out.push(root.rows[i])
            }
        }
        return out
    }

    onStrategyKeysChanged: {
        if ("" !== root.strategyFilter
            && root.strategyKeys.indexOf(root.strategyFilter) < 0) {
            root.strategyFilter = ""
        }
    }

    onControllerChanged: {
        root.strategyFilter = ""
        root.hasSavedRange = false
        // Switching LIVE/SIM in an already-open dialog must fetch the new
        // account immediately instead of showing the old rows until a timer
        // tick.
        if (root.opened && root.controller) {
            root.controller.fetchTradeHistory()
        }
    }

    /// The scoped-market rows, newest first as the controller already sorts
    /// them. Each
    /// row is copied so a `dateKey` can be attached: ListView sections need a
    /// model role, and the controller's page has none. The key follows the
    /// leg that defines the row (exit when closed, entry while open), which is
    /// also the one the controller sorts by, and is the exchange (UTC) day —
    /// the boundary Gate's daily P&L and DrawdownGuard use.
    readonly property var rows: {
        const orders = root.controller ? root.controller.mergedTradeHistory : []
        const out = []
        for (let i = 0; i < orders.length; ++i) {
            const order = orders[i]
            const market = root.marketOf(order)
            // Legacy XAUUSD rows predate the explicit market type; they stay
            // in the CFD view only. A futures scope must never show them.
            const xauLegacy = (String(order.symbol || "").toUpperCase()
                               === "XAUUSD")
            const matches = ("" === root.marketFilter)
                            || (market === root.marketFilter)
                            || ("cfd" === root.marketFilter && xauLegacy)
            if (!matches) {
                continue
            }
            // Legacy venue exits (`paper_exit_*`) with no paired entry leg
            // are audit artifacts, not strategies. They used to surface as
            // dozens of synthetic strategy names in the selector; drop them
            // from the CFD history view. The rows stay in trades.db so the
            // account ledger still reconciles.
            const strategy = String(order.strategy || "")
            const clientId = String(order.client_order_id || "")
            if (strategy.indexOf("paper_exit") === 0
                || clientId.indexOf("paper_exit") === 0) {
                continue
            }
            const when = Number(order.exit_time_ms)
                         || Number(order.entry_time_ms) || 0
            const copy = Object.assign({}, order)
            copy.dateKey = Format.utcDayKey(when)
            out.push(copy)
        }
        return out
    }

    readonly property var stats: {
        let closed = 0
        let wins = 0
        let net = 0
        let fees = 0
        for (let i = 0; i < root.filteredRows.length; ++i) {
            const row = root.filteredRows[i]
            fees += Number(row.fees || 0)
            if (row.status !== "closed") {
                continue
            }
            closed += 1
            const netPnl = root.rowNetPnl(row)
            net += netPnl
            if (netPnl > 0) {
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

    /// Per-day totals for the section divider. The table already groups by
    /// day; showing the closed count and realised net on that divider makes
    /// the grouping useful instead of just decorative.
    readonly property var dayStats: {
        const out = {}
        for (let i = 0; i < root.filteredRows.length; ++i) {
            const row = root.filteredRows[i]
            const key = String(row.dateKey || "")
            if ("" === key) {
                continue
            }
            if (undefined === out[key]) {
                out[key] = { trades: 0, wins: 0, net: 0 }
            }
            if (!root.isClosed(row)) {
                continue
            }
            const pnl = root.rowNetPnl(row)
            out[key].trades += 1
            out[key].net += pnl
            if (pnl > 0) {
                out[key].wins += 1
            }
        }
        return out
    }

    /// Epoch milliseconds do not fit a 32-bit QML int; keeping this a double
    /// preserves the value (an int overflowed to <= 0 and made the summary
    /// tiles read "unknown" and the freshness label "waiting for data").
    readonly property double lastHistoryMs: root.controller
                                            ? root.controller.lastHistoryMs : 0
    readonly property bool loading: root.controller
                                    ? root.lastHistoryMs <= 0 : false
    readonly property bool canLoadOlder: root.controller
                                         ? root.controller.canLoadOlderHistory
                                         : false

    // -- Formatting ---------------------------------------------------------

    function isClosed(row) {
        return "closed" === String(row.status)
    }

    /// Realised net PnL for one merged round trip: gross price PnL minus both
    /// legs' fees. The controller provides net_pnl; the fallback keeps rows
    /// built outside mergedTradeHistory (tests) consistent with OrdersPage.
    function rowNetPnl(row) {
        if (undefined !== row.net_pnl && null !== row.net_pnl) {
            return Number(row.net_pnl || 0)
        }
        return Number(row.pnl || 0) - Number(row.fees || 0)
    }

    function rowTime(ms) {
        const value = Number(ms || 0)
        return value > 0 ? Qt.formatDateTime(new Date(value), "MM-dd HH:mm")
                         : Format.dash
    }

    function sideLabel(side) {
        if ("buy" === String(side)) {
            return qsTr("Buy")
        }
        if ("sell" === String(side)) {
            return qsTr("Sell")
        }
        return String(side || "")
    }

    /// Attribution shown in the last column. The engine writes the source
    /// strategy into the entry row's `strategy` field — for a mirrored real
    /// position `client_order_id` names the mirror (`sim_mirror:<id>`), not
    /// the strategy — so `strategy` comes first. The controller helper
    /// reduces the same xau_team:/xau_pack:/sim_mirror tags as the
    /// dashboard's position cards, keeping both views in step.
    function strategyLabel(row) {
        const clientId = String(row.client_order_id || "")
        const strategy = String(row.strategy || "")
        // ext_close_* and close_*_sync are sync_positions traces of closes
        // the operator made outside the engine (manual app closes, or an
        // exchange-side stop). Collapse them into one manual bucket instead
        // of showing one synthetic order id per position.
        if (strategy.indexOf("ext_close") === 0
            || clientId.indexOf("ext_close") === 0
            || strategy.endsWith("_sync")
            || clientId.endsWith("_sync")) {
            return qsTr("Manual order")
        }
        const source = "" !== strategy ? strategy : clientId
        if (root.controller) {
            return root.controller.strategyLabel("", source)
        }
        return source || Format.dash
    }

    // -- Table geometry -----------------------------------------------------
    //
    // Column order follows the operator's reading priority (2026-12-08):
    // when -> what -> outcome -> reference prices -> low-information fields ->
    // attribution. A ratio of 0 marks the flexible attribution column: it
    // absorbs the remainder, so flooring the fixed widths can never leave a
    // gap or push the header past the rows' right edge.
    property var columns: [
        { key: "open_time",  label: qsTr("Open time"),  ratio: 0.100,
          align: Text.AlignLeft,  mono: true },
        { key: "close_time", label: qsTr("Close time"), ratio: 0.100,
          align: Text.AlignLeft,  mono: true },
        { key: "side",       label: qsTr("Side"),       ratio: 0.055,
          align: Text.AlignLeft,  mono: false },
        { key: "status",     label: qsTr("Status"),     ratio: 0.065,
          align: Text.AlignLeft,  mono: false },
        { key: "pnl",        label: qsTr("Net PnL"),    ratio: 0.100,
          align: Text.AlignRight, mono: true },
        { key: "entry",      label: qsTr("Entry"),      ratio: 0.090,
          align: Text.AlignRight, mono: true },
        { key: "exit",       label: qsTr("Exit"),       ratio: 0.090,
          align: Text.AlignRight, mono: true },
        { key: "qty",        label: qsTr("Qty"),        ratio: 0.055,
          align: Text.AlignRight, mono: true },
        { key: "fees",       label: qsTr("Fees"),       ratio: 0.070,
          align: Text.AlignRight, mono: true },
        // Peak floating profit / maximum floating loss over the trade's
        // life, in USDT. One column keeps the widened table inside the
        // dialog; unknown (legacy) rows render a dash.
        { key: "excursions", label: qsTr("MFE / MAE"),  ratio: 0.105,
          align: Text.AlignRight, mono: true },
        { key: "strategy",   label: qsTr("Strategy"),   ratio: 0,
          align: Text.AlignLeft,  mono: false }
    ]

    /// Fixed column widths are a single function of the table width. The
    /// header and the row delegates both call it against the same layout
    /// (`table.width`), which is what keeps all ten columns on one grid.
    function columnWidth(ratio) {
        const gaps = (root.columns.length - 1) * Style.gapSmall
        return Math.max(28, Math.floor((table.width - gaps) * ratio))
    }

    readonly property real columnSpace:
        Math.max(1, table.width - (root.columns.length - 1) * Style.gapSmall)

    /// X of the drag handle after fixed column `boundary` (0..8).
    function boundaryX(boundary) {
        const gap = Style.gapSmall
        let x = 0

        for (let i = 0; i <= boundary; ++i) {
            x += root.columnWidth(root.columns[i].ratio) + gap
        }

        return x - gap / 2 - 3.5
    }

    /// Move width between two columns; the last fixed column trades against
    /// the flexible Strategy column. Reassigning the array is what makes every
    /// header/row binding re-evaluate.
    function resizeColumn(boundary, deltaRatio) {
        const last = root.columns.length - 1

        if (boundary < 0 || boundary >= last) {
            return
        }

        const next = root.columns.map(function (column) {
            return Object.assign({}, column)
        })
        const minRatio = 0.03

        if (boundary < last - 1) {
            const left = next[boundary].ratio + deltaRatio
            const right = next[boundary + 1].ratio - deltaRatio

            if (left < minRatio || right < minRatio) {
                return
            }

            next[boundary].ratio = left
            next[boundary + 1].ratio = right
        } else {
            let total = 0

            for (let i = 0; i < last; ++i) {
                total += next[i].ratio
            }

            const flex = 1 - total
            const left = next[boundary].ratio + deltaRatio
            const newFlex = flex - deltaRatio

            if (left < minRatio || newFlex < 0.06) {
                return
            }

            next[boundary].ratio = left
        }

        root.columns = next
    }

    function cellText(row, key) {
        switch (key) {
        case "open_time":
            return root.rowTime(row.entry_time_ms)
        case "close_time":
            return root.isClosed(row) ? root.rowTime(row.exit_time_ms)
                                    : Format.dash
        case "side":
            return root.sideLabel(row.side)
        case "status":
            return root.isClosed(row) ? qsTr("Closed") : qsTr("Open")
        case "pnl":
            // An open round trip has no realised result; 0.00 would read as
            // break-even and, coloured as a win, lie about it. Closed rows show
            // NET (gross minus both legs' fees), matching the column label and
            // OrdersPage.
            return root.isClosed(row)
                   ? Format.signed(root.rowNetPnl(row)) : Format.dash
        case "entry":
            return Format.price(row.entry_price)
        case "exit":
            return root.isClosed(row) ? Format.price(row.exit_price)
                                    : Format.dash
        case "qty":
            return Format.qty(row.quantity)
        case "fees":
            return Format.fee(row.fees)
        case "excursions":
            if (undefined === row.mfe_usd || null === row.mfe_usd
                || undefined === row.mae_usd || null === row.mae_usd) {
                return Format.dash
            }
            return Format.signed(row.mfe_usd) + " / " + Format.signed(row.mae_usd)
        case "strategy":
            return root.strategyLabel(row)
        default:
            return ""
        }
    }

    function cellColor(row, key) {
        switch (key) {
        case "side":
            return "buy" === String(row.side) ? Style.upColor : Style.downColor
        case "status":
            // A state, not an outcome: green would imply profit next to a
            // losing PnL. Open stays accent-coloured because it is live.
            return root.isClosed(row) ? Style.secondaryText : Style.accent
        case "pnl":
            return root.isClosed(row)
                   ? (Number(root.rowNetPnl(row)) >= 0
                      ? Style.upColor : Style.downColor)
                   : Style.secondaryText
        case "entry":
        case "exit":
        case "qty":
            return Style.text
        case "fees":
        case "strategy":
            return Style.secondaryText
        case "excursions":
            // One cell mixes the peak profit and the worst loss; colouring
            // it one way would misdescribe half of it.
            return Style.secondaryText
        default:
            return Style.secondaryText
        }
    }

    function dateLabel(key) {
        if (!key) {
            return Format.dash
        }
        // The section keys are exchange (UTC) days; say so, because a trade
        // at 03:00 local and one at 09:00 local can sit in the same section.
        return Qt.formatDate(new Date(key + "T00:00:00"), "yyyy-MM-dd ddd")
                + " UTC"
    }

    // -- Content ------------------------------------------------------------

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
                text: root.endpoint
                color: Style.tertiaryText
                font.pixelSize: 10
            }

            SelectableText {
                Layout.leftMargin: Style.gapSmall
                text: qsTr("Strategy")
                color: Style.labelText
                font.pixelSize: 10
            }

            MacComboBox {
                id: strategyCombo

                Layout.preferredWidth: 190
                model: [qsTr("All strategies")].concat(root.strategyKeys)
                onActivated: function (index) {
                    root.strategyFilter = 0 === index
                                         ? ""
                                         : (root.strategyKeys[index - 1] || "")
                }
            }

            Item { Layout.fillWidth: true }

            FreshnessLabel {
                lastUpdatedMs: root.lastHistoryMs
                prefix: qsTr("history")
                warningAfterMs: 15000
            }
        }

        // Compact summary strip. The four separate tiles cost 56 px each and
        // pushed the table down; the same figures fit in one 40 px band with
        // label/value pairs and thin dividers.
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            radius: Style.radius
            color: Style.contentBackground
            border.width: 1
            border.color: Style.separator

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 12
                anchors.rightMargin: 12
                spacing: 12

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 0

                    SelectableText {
                        text: qsTr("Round trips")
                        color: Style.secondaryText
                        font.pixelSize: 10
                    }
                    SelectableText {
                        text: root.loading ? Format.dash
                                           : String(root.stats.closed)
                        color: Style.text
                        font.pixelSize: Style.fontSize
                        font.family: Style.monoFamily
                        font.bold: true
                    }
                }

                Rectangle {
                    Layout.preferredWidth: Style.hairline
                    Layout.preferredHeight: 24
                    color: Style.separator
                    opacity: 0.6
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 0

                    SelectableText {
                        text: qsTr("Net PnL")
                        color: Style.secondaryText
                        font.pixelSize: 10
                    }
                    SelectableText {
                        text: root.loading ? Format.dash
                                           : "%1 USDT".arg(Format.signed(root.stats.net))
                        color: root.stats.net >= 0 ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSize
                        font.family: Style.monoFamily
                        font.bold: true
                    }
                }

                Rectangle {
                    Layout.preferredWidth: Style.hairline
                    Layout.preferredHeight: 24
                    color: Style.separator
                    opacity: 0.6
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 0

                    SelectableText {
                        text: qsTr("Fees")
                        color: Style.secondaryText
                        font.pixelSize: 10
                    }
                    SelectableText {
                        text: root.loading ? Format.dash
                                           : "%1 USDT".arg(Format.fee(root.stats.fees))
                        color: Style.text
                        font.pixelSize: Style.fontSize
                        font.family: Style.monoFamily
                        font.bold: true
                    }
                }

                Rectangle {
                    Layout.preferredWidth: Style.hairline
                    Layout.preferredHeight: 24
                    color: Style.separator
                    opacity: 0.6
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 0

                    SelectableText {
                        text: qsTr("Win rate")
                        color: Style.secondaryText
                        font.pixelSize: 10
                    }
                    SelectableText {
                        // A zero-trade window is a known "no rate", not an
                        // unknown value: keep the pair and show the dash.
                        text: root.loading ? Format.dash
                               : (root.stats.closed > 0
                                  ? "%1%".arg(root.stats.winRate.toFixed(1))
                                  : Format.dash)
                        color: Style.text
                        font.pixelSize: Style.fontSize
                        font.family: Style.monoFamily
                        font.bold: true
                    }
                }
            }
        }

        // The table frame. The day sections, the column header and every row
        // are painted over the same background, which is what lets the zebra
        // stripes and section labels read as one surface.
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: Style.radius
            color: Style.contentBackground
            border.width: 1
            border.color: Style.separator
            clip: true

            ColumnLayout {
                id: table

                anchors.fill: parent
                anchors.leftMargin: Style.gapSmall
                anchors.rightMargin: Style.gapSmall
                anchors.topMargin: Style.gapSmall
                anchors.bottomMargin: Style.gapSmall
                spacing: 0

                // Header and rows share `table.width` and the same
                // `columnWidth()`; no item on this grid carries a local
                // margin, so the columns cannot shift between the two.
                Item {
                    id: historyHeader
                    Layout.fillWidth: true
                    Layout.preferredHeight: 22

                    // A faint band separates the labels from the rows without
                    // adding another border. It is painted first so the
                    // SelectableText labels and drag handles stay on top.
                    Rectangle {
                        anchors.fill: parent
                        radius: Style.radiusSmall
                        color: Style.rowAlternate
                        opacity: 0.55
                    }

                    RowLayout {
                        anchors.fill: parent
                        spacing: Style.gapSmall

                        Repeater {
                            model: root.columns

                            delegate: SelectableText {
                                required property var modelData

                                // Pin the fixed columns on all three sides.
                                // Preferred width alone let a wide header
                                // label ("Close time") expand its column and
                                // push every later header out of line with
                                // the numeric row below it.
                                Layout.preferredWidth: 0 < modelData.ratio
                                                       ? root.columnWidth(modelData.ratio)
                                                       : 0
                                Layout.minimumWidth: 0 < modelData.ratio
                                                     ? root.columnWidth(modelData.ratio)
                                                     : 0
                                Layout.maximumWidth: 0 < modelData.ratio
                                                     ? root.columnWidth(modelData.ratio)
                                                     : Number.POSITIVE_INFINITY
                                Layout.fillWidth: 0 >= modelData.ratio
                                Layout.alignment: Qt.AlignVCenter
                                text: modelData.label
                                color: Style.labelText
                                font.pixelSize: 10
                                horizontalAlignment: modelData.align
                            }
                        }
                    }

                    // Draggable separators after each fixed column (0..8).
                    // The last one trades width with the flexible Strategy
                    // column, so the ten-column table never overflows.
                    Repeater {
                        model: root.columns.length - 1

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

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: Style.hairline
                    color: Style.separator
                }

                ListView {
                    id: historyList

                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    model: root.filteredRows
                    spacing: 0
                    // A row carries ten SelectableText cells. Without reuse a
                    // wheel step destroyed and rebuilt a screen edge worth of
                    // TextEdits (and, before the lazy menu, their popups),
                    // which is what made scrolling stutter. Keep a screen of
                    // rows cached and recycle the delegates instead.
                    reuseItems: true
                    cacheBuffer: 800

                    // One section per exchange (UTC) day. The row's own
                    // "MM-dd HH:mm" stays explicit because a round trip can
                    // open on one day and close on the next.
                    section.property: "dateKey"
                    section.criteria: ViewSection.FullString
                    section.delegate: Rectangle {
                        width: historyList.width
                        height: 22
                        color: Style.rowAlternate

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 4
                            anchors.rightMargin: 4
                            spacing: Style.gapSmall

                            SelectableText {
                                text: root.dateLabel(section)
                                color: Style.secondaryText
                                font.pixelSize: 10
                                font.bold: true
                            }

                            Item { Layout.fillWidth: true }

                            // The grouping already costs a band per day, so
                            // make it carry the day's result instead of only
                            // the date.
                            SelectableText {
                                readonly property var day: root.dayStats[section] || ({})

                                visible: Number(day.trades || 0) > 0
                                text: qsTr("%1 trips · net %2")
                                      .arg(Number(day.trades || 0))
                                      .arg(Format.signed(Number(day.net || 0)))
                                color: Number(day.net || 0) >= 0
                                       ? Style.upColor : Style.downColor
                                font.pixelSize: 10
                                font.family: Style.monoFamily
                            }
                        }
                    }

                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                    delegate: Rectangle {
                        id: historyRow
                        required property var modelData
                        required property int index

                        readonly property var row: modelData
                        readonly property bool hovered: hover.hovered

                        width: historyList.width
                        height: 23
                        color: historyRow.hovered ? Style.hoverRow
                               : (index % 2 === 0 ? "transparent"
                                                  : Style.rowAlternate)

                        HoverHandler { id: hover }

                        RowLayout {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Style.gapSmall

                            Repeater {
                                model: root.columns

                                delegate: SelectableText {
                                    required property var modelData

                                    // Same pinned widths as the header, so
                                    // the two rows share one column grid.
                                    Layout.preferredWidth: 0 < modelData.ratio
                                                           ? root.columnWidth(modelData.ratio)
                                                           : 0
                                    Layout.minimumWidth: 0 < modelData.ratio
                                                         ? root.columnWidth(modelData.ratio)
                                                         : 0
                                    Layout.maximumWidth: 0 < modelData.ratio
                                                         ? root.columnWidth(modelData.ratio)
                                                         : Number.POSITIVE_INFINITY
                                    Layout.fillWidth: 0 >= modelData.ratio
                                    Layout.alignment: Qt.AlignVCenter
                                    text: root.cellText(historyRow.row,
                                                        modelData.key)
                                    color: root.cellColor(historyRow.row,
                                                          modelData.key)
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: modelData.mono
                                                 ? Style.monoFamily
                                                 : Style.fontFamily
                                    horizontalAlignment: modelData.align
                                }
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
                               : ("" !== root.strategyFilter
                                  ? qsTr("No %1 trades for %2")
                                        .arg(root.marketLabel)
                                        .arg(root.strategyFilter)
                                  : qsTr("No %1 trades recorded")
                                        .arg(root.marketLabel))
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                    }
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

            MacButton {
                text: qsTr("Daily P&L")
                enabled: !root.loading
                onClicked: dailyPnl.open()
            }

            Item { Layout.fillWidth: true }

            MacButton {
                text: qsTr("Close")
                onClicked: root.close()
            }
        }
    }

    /// Keep the selector in sync when the strategy list is rebuilt (history
    /// refresh, account switch) instead of relying on ComboBox's own index.
    Binding {
        target: strategyCombo
        property: "currentIndex"
        value: "" === root.strategyFilter
               ? 0
               : Math.max(0, root.strategyKeys.indexOf(root.strategyFilter) + 1)
        restoreMode: Binding.RestoreBindingOrValue
    }

    /// Per-day P&L over the CFD rows currently loaded in this dialog. The
    /// rows already carry `dateKey`, so the roll-up matches the day sections
    /// in the table behind it; when a strategy is selected it narrows to that
    /// strategy.
    DailyPnlDialog {
        id: dailyPnl
        controller: root.controller
        orders: root.filteredRows
        scopeLabel: root.accountTitle + " " + root.marketLabel
                    + ("" !== root.strategyFilter
                       ? " · " + root.strategyFilter : "")
    }
}
