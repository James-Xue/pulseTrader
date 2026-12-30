import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import Pulse.Client

/// Order monitoring: resting orders, recent execution reports, and the
/// persisted round-trip history.
///
/// The three views are three views of the same subject, so they switch with a
/// macOS segmented control rather than a tab bar. The market filter above
/// applies to all of them: the engine stamps `market_type` on every active
/// order and every fill, and the merged round trips carry it on their legs, so
/// picking CFD scopes the history to gold instead of silently changing
/// nothing. The two payloads carry different timestamp units (milliseconds for
/// active orders, nanoseconds for reports), so each view renders its own
/// `*_str` field instead of formatting the raw number.
///
/// Truthfulness is the rule the page is built around:
/// 1. the headline figures come from the engine's `trade_history` summary,
///    which covers every fill in the requested time window, and are labelled
///    as the window totals;
/// 2. anything computed from the rows actually loaded on this page is labelled
///    "this page", because a page is not a window;
/// 3. no rows, still loading, filtered-empty and disconnected look different.
ColumnLayout {
    id: root

    /// One vertical rhythm for the header, the two toolbar rows and the views;
    /// the views own their internal spacing.
    spacing: Style.gapSmall

    /// Top-level window hosting this page, passed to the auxiliary
    /// DialogWindows as their transient parent.
    readonly property var hostWindow: Window.window

    property var controller

    /// 0 = all, 1 = spot, 2 = cfd, 3 = futures. Also scopes the history rows,
    /// whose market lives on their entry leg.
    property int marketIndex: 0

    /// History strategy filter. Empty = all rows. Keys are derived from the
    /// engine's `strategy` field: team entries collapse to
    /// `xau_team:<member>`, venue SL/TP exits to `paper_exit`, everything
    /// else keeps its engine strategy name.
    property string strategyFilter: ""

    /// Which merged order is expanded (its `key`); "" = none.
    property string expandedKey: ""

    /// Set when the controller drops its account-scoped history before it
    /// attaches a new engine. The reset is deferred to the Ready transition:
    /// calling back into the controller from inside `clearSessionData()` would
    /// fire a history request at the endpoint that is being replaced.
    property bool pendingSessionReset: false

    /// The History segment is the only view with strategy/date filters, so the
    /// filter row and the history-only summary hang off this flag.
    readonly property bool historyView: viewStack.currentIndex === 2

    function strategyKey(row) {
        const raw = String(row.strategy || row.client_order_id || "")
        if (raw.startsWith("xau_team:")) {
            const parts = raw.split(":")
            return parts.length >= 2 ? "xau_team:" + parts[1] : raw
        }
        if (raw.startsWith("paper_exit_")) {
            return "paper_exit"
        }
        // ext_close_* and the older close_*_sync ids are sync_positions
        // traces of closes the operator made outside the engine. Fold them
        // into one stable key so the filter shows a single manual entry
        // instead of one synthetic name per position.
        if (raw.startsWith("ext_close") || raw.endsWith("_sync")) {
            return "manual_order"
        }
        return raw
    }

    function strategyLabel(key) {
        if (!key) return qsTr("All strategies")
        if (key.startsWith("xau_team:")) return key.substring(9)
        if (key === "paper_exit") return qsTr("Venue exits")
        if (key === "manual_order") return qsTr("Manual order")
        return key
    }

    readonly property var strategyKeys: {
        const orders = root.controller ? root.controller.mergedTradeHistory : []
        const seen = {}
        for (let i = 0; i < orders.length; ++i) {
            const key = root.strategyKey(orders[i])
            if (key.length > 0) seen[key] = true
        }
        return Object.keys(seen).sort()
    }
    readonly property var strategyOptions: [""].concat(root.strategyKeys)

    /// Market names as the engine spells them in `market_type`.
    function marketName(index) {
        if (1 === index) return qsTr("Spot")
        if (2 === index) return qsTr("CFD")
        if (3 === index) return qsTr("Futures")
        return qsTr("All")
    }

    function marketIndexFor(name) {
        if ("spot" === name) return 1
        if ("cfd" === name) return 2
        if ("futures" === name) return 3
        return 0
    }

    /// Market of a merged round trip. Folding happens per venue position id,
    /// so every leg is the same market; the entry leg is preferred because
    /// an orphan exit group has no entry and falls back to its first leg.
    function orderMarket(order) {
        const legs = order.legs || []
        let fallback = ""
        for (let i = 0; i < legs.length; ++i) {
            const market = String(legs[i].market_type || "")
            if (fallback === "") fallback = market
            if (legs[i].is_exit !== true) return market
        }
        return fallback
    }

    /// History date filter, mirroring the controller ("yyyy-MM-dd", "" = all).
    readonly property string historyDate: root.controller
        ? root.controller.historyDate : ""

    /// Inclusive history window mirrored from the controller, in epoch
    /// milliseconds (0 = unbounded). The two wheel fields drive it and every
    /// other filter below derives from it.
    readonly property double historyFromMs: root.controller
        ? root.controller.historyFromMs : 0
    readonly property double historyToMs: root.controller
        ? root.controller.historyToMs : 0
    readonly property bool hasHistoryRange: root.historyFromMs > 0
                                            || root.historyToMs > 0

    function dateLabel(key) {
        if (!key) {
            return root.hasHistoryRange ? qsTr("Custom range")
                                        : qsTr("All dates")
        }
        const day = new Date(key + "T00:00:00")
        return Qt.formatDate(day, "yyyy-MM-dd ddd")
    }

    /// Human label for the selected window, used by the summary line.
    function rangeLabel() {
        function fmt(ms) {
            return Qt.formatDateTime(new Date(ms), "yyyy-MM-dd HH:mm")
        }
        if (root.historyFromMs > 0 && root.historyToMs > 0) {
            return fmt(root.historyFromMs) + " – " + fmt(root.historyToMs)
        }
        if (root.historyFromMs > 0) {
            return qsTr("from %1").arg(fmt(root.historyFromMs))
        }
        return qsTr("until %1").arg(fmt(root.historyToMs))
    }

    /// "" (all dates) plus every day seen in the newest unfiltered fetch. A
    /// manually entered day is kept even when that page does not list it, so
    /// the combo can describe a window whose day has no recorded trades.
    readonly property var dateKeys: {
        const days = root.controller ? root.controller.historyDates : []
        const keys = [""].concat(days)
        if (root.historyDate !== "" && keys.indexOf(root.historyDate) < 0) {
            keys.push(root.historyDate)
        }
        return keys
    }
    readonly property var dateOptions: root.dateKeys.map(root.dateLabel)

    onStrategyKeysChanged: {
        if (root.strategyFilter !== ""
            && root.strategyKeys.indexOf(root.strategyFilter) < 0) {
            root.strategyFilter = ""
        }
    }

    /// Trade-history fills folded into round-trip orders. Filtering happens on
    /// the order (the exit's day, else the entry's), so a buy and its sell
    /// never appear as two rows. The market filter inspects the leg because
    /// the merged order itself carries no `market_type`.
    readonly property var filteredHistory: {
        const orders = root.controller ? root.controller.mergedTradeHistory : []
        const out = []
        for (let i = 0; i < orders.length; ++i) {
            const order = orders[i]
            if (root.strategyFilter !== ""
                && root.strategyKey(order) !== root.strategyFilter) {
                continue
            }
            if (root.marketIndex !== 0
                && root.marketIndexFor(root.orderMarket(order))
                   !== root.marketIndex) {
                continue
            }
            const when = Number(order.exit_time_ms)
                         || Number(order.entry_time_ms) || 0
            // The engine already brackets the fetch, but a range edited while
            // rows were in flight (and the half-open windows the picker
            // allows) would otherwise leave stragglers in view.
            if (root.historyFromMs > 0 && when > 0 && when < root.historyFromMs) {
                continue
            }
            if (root.historyToMs > 0 && when > 0 && when > root.historyToMs) {
                continue
            }
            // Beijing (UTC+8) day: the calendar the operator reads, matching
            // the engine's daily P&L buckets.
            const day = Format.beijingDayKey(when)
            if (root.historyDate !== "" && day !== root.historyDate) {
                continue
            }
            // The engine's page has no date section role, so inject one for
            // the ListView section headers.
            const copy = Object.assign({}, order)
            copy.dateKey = day
            out.push(copy)
        }
        return out
    }

    /// Round-trip statistics over the rows loaded on this page. Fill-level
    /// totals over the whole window are the engine's job (see
    /// `tradeHistorySummary`); counting fills here would count every entry
    /// and every exit and make the win rate meaningless.
    readonly property var orderStats: {
        const orders = root.filteredHistory
        let closed = 0
        let wins = 0
        let net = 0
        let fees = 0
        for (let i = 0; i < orders.length; ++i) {
            fees += Number(orders[i].fees || 0)
            if (orders[i].status !== "closed") continue
            closed += 1
            // Net after both legs' fees; fall back to pnl - fees for rows
            // produced outside the merged-history path.
            const netPnl = orders[i].net_pnl !== undefined
                           ? Number(orders[i].net_pnl || 0)
                           : Number(orders[i].pnl || 0) - Number(orders[i].fees || 0)
            net += netPnl
            if (netPnl > 0) wins += 1
        }
        return {
            count: orders.length,
            closed: closed,
            wins: wins,
            net: net,
            fees: fees,
            winRate: closed > 0 ? wins / closed : 0
        }
    }

    readonly property var activeModels: root.controller
        ? [root.controller.ordersModel,
           root.controller.spotOrders,
           root.controller.cfdOrders,
           root.controller.futuresOrders]
        : []
    readonly property var reportModels: root.controller
        ? [root.controller.reportsModel,
           root.controller.spotReports,
           root.controller.cfdReports,
           root.controller.futuresReports]
        : []

    readonly property var activeModel: root.activeModels.length > root.marketIndex
                                       ? root.activeModels[root.marketIndex] : null
    readonly property var reportModel: root.reportModels.length > root.marketIndex
                                       ? root.reportModels[root.marketIndex] : null

    readonly property int activeCount: root.activeModel ? root.activeModel.count : 0
    readonly property int reportCount: root.reportModel ? root.reportModel.count : 0
    readonly property int historyCount: root.filteredHistory.length
    readonly property int historyTotal: root.controller
        ? root.controller.mergedTradeHistory.length : 0
    readonly property var historySummary: root.controller
        ? root.controller.tradeHistorySummary : ({})

    /// Round trips per market, for the segment labels while the History view
    /// is on screen. The labels must describe the rows actually displayed;
    /// active-order counts next to history rows confused the audit.
    readonly property var historyMarketCounts: {
        const orders = root.controller ? root.controller.mergedTradeHistory : []
        const counts = [orders.length, 0, 0, 0]
        for (let i = 0; i < orders.length; ++i) {
            const index = root.marketIndexFor(root.orderMarket(orders[i]))
            if (index > 0) counts[index] += 1
        }
        return counts
    }

    function marketSegmentCount(index) {
        if (root.historyView) {
            return root.historyMarketCounts[index]
        }
        return root.activeModels.length > index ? root.activeModels[index].count : 0
    }

    /// True when at least one filter can be the reason the table is empty.
    readonly property bool canClearFilters: root.strategyFilter !== ""
                                            || root.marketIndex !== 0
                                            || root.hasHistoryRange

    /// Human description of every active history filter, so an empty table can
    /// name what is hiding the rows instead of claiming "no trades yet".
    function filterSummary() {
        const parts = []
        if (root.strategyFilter !== "") {
            parts.push(qsTr("strategy %1")
                       .arg(root.strategyLabel(root.strategyFilter)))
        }
        if (root.marketIndex !== 0) {
            parts.push(qsTr("market %1").arg(root.marketName(root.marketIndex)))
        }
        if (root.hasHistoryRange) {
            parts.push(root.rangeLabel())
        }
        return parts.join(qsTr(", "))
    }

    function clearFilters() {
        if (!root.controller) return
        // 1. The strategy and market filters are page-local, so clearing them
        //    is a pure display change.
        // 2. The time window lives in the controller; clearing it also
        //    refetches the whole newest page, which is what the operator
        //    expects from "clear filters".
        root.strategyFilter = ""
        root.marketIndex = 0
        if (root.hasHistoryRange) {
            root.controller.setHistoryRange(0, 0)
        }
    }

    /// One-click windows for the history view. The controller owns the
    /// Beijing (UTC+8) day math so the "Today" button, the request and the
    /// Daily P&L buckets share one boundary; 0 clears the window back to
    /// every loaded row.
    function applyQuickRange(days) {
        if (!root.controller) return
        root.controller.setHistoryQuickRange(days)
    }

    /// Which quick-range button matches the current controller window, or
    /// -1 for a custom range. Display-only: the controller remains the single
    /// owner of the window and the Beijing-day match.
    readonly property int quickRangeDays: root.controller
                                          ? root.controller.historyQuickRangeDays
                                          : 0

    /// Percent text for a 0..1 rate. Format.percent adds a sign, which a win
    /// rate must not carry, so only the numeric part is reused.
    function winRateText(rate) {
        return Format.has(rate) ? Format.fixed(rate * 100, 1) + "%" : Format.dash
    }

    /// Display labels for the engine's raw enums. Active and Recent used to
    /// show `post_only` / `sell` while History said Buy/Sell; one vocabulary
    /// for the three views.
    function sideLabel(side) {
        if ("buy" === String(side)) return qsTr("Buy")
        if ("sell" === String(side)) return qsTr("Sell")
        return String(side || "")
    }

    function typeLabel(type) {
        const value = String(type || "")
        if ("post_only" === value) return qsTr("Post-only")
        if ("market" === value) return qsTr("Market")
        if ("limit" === value) return qsTr("Limit")
        return value
    }

    function marketLabel(market) {
        const value = String(market || "")
        if ("spot" === value) return qsTr("Spot")
        if ("cfd" === value) return qsTr("CFD")
        if ("futures" === value) return qsTr("Futures")
        return value
    }

    function statusLabel(status) {
        const value = String(status || "")
        if ("open" === value) return qsTr("Open")
        if ("new" === value) return qsTr("New")
        if ("pending" === value) return qsTr("Pending")
        if ("partially_filled" === value) return qsTr("Partial")
        if ("filled" === value) return qsTr("Filled")
        if ("closed" === value) return qsTr("Closed")
        if ("cancelled" === value || "canceled" === value) {
            return qsTr("Cancelled")
        }
        if ("rejected" === value) return qsTr("Rejected")
        return value
    }

    /// List state for Active and Recent: a count is only "ready" once the
    /// widget has one; otherwise the first reply is either still in flight or
    /// the socket is gone, and those are different messages.
    function listState(count) {
        if (!root.controller) return "loading"
        if (count > 0) return "ready"
        // A closed socket with no rows is an error, even if an earlier reply
        // legitimately said "empty": the answer on screen is no longer live.
        if (root.controller.connectionState === EngineController.Disconnected) {
            return "error"
        }
        if (root.controller.lastOrdersMs > 0) return "empty"
        return "loading"
    }

    /// History state. "empty" covers two different situations that the title,
    /// message and action distinguish: a filter hide every loaded row, or the
    /// window really has no recorded fills.
    readonly property string historyState: {
        if (!root.controller) return "loading"
        if (root.filteredHistory.length > 0) return "ready"
        if (root.controller.connectionState === EngineController.Disconnected) {
            return "error"
        }
        if (root.controller.lastHistoryMs <= 0) return "loading"
        return "empty"
    }

    /// Header subtitle: the counts that describe the page plus the engine's
    /// authoritative fill total and net for the selected window. "fills" is
    /// deliberate — the engine summary counts fills, not round trips. The two
    /// counts follow the market segment so the header cannot claim more rows
    /// than the view below it is showing.
    readonly property string headerSubtitle: {
        if (!root.controller) return qsTr("No engine controller")
        const summary = root.historySummary
        const fills = Format.has(summary.filled)
                      ? Format.fixed(summary.filled, 0) : Format.dash
        return qsTr("%1 active · %2 recent · %3 fills · net %4")
            .arg(root.activeCount)
            .arg(root.reportCount)
            .arg(fills)
            .arg(Format.signed(summary.net_pnl))
    }

    /// Whole-window totals from the engine. When a page-side filter
    /// (strategy or market) is narrowing the table, the summary deliberately
    /// still covers everything, and the label says so.
    readonly property string windowSummaryText: {
        const summary = root.historySummary
        if (!Format.has(summary.filled)) {
            return qsTr("Window totals are unavailable until the trade-history reply arrives")
        }
        const scoped = root.strategyFilter !== "" || root.marketIndex !== 0
        // An unbounded time filter means the summary covers every recorded
        // fill, not a window; name it accordingly.
        const label = root.hasHistoryRange ? qsTr("Window totals")
                                           : qsTr("All recorded")
        const scope = scoped
                      ? qsTr("%1 (all strategies and markets)").arg(label)
                      : label
        return qsTr("%1 · %2 fills · win rate %3 · net %4 · fees %5")
            .arg(scope)
            .arg(Format.fixed(summary.filled, 0))
            .arg(root.winRateText(summary.win_rate))
            .arg(Format.signed(summary.net_pnl))
            .arg(Format.fee(summary.fees))
    }

    /// Page-local totals. Everything here is computed from the fills the
    /// client has loaded, so it is prefixed with "This page" and never
    /// presented as a window figure.
    readonly property string pageSummaryText: {
        const stats = root.orderStats
        if (stats.count === 0) {
            return qsTr("This page · no loaded round trips match the current view")
        }
        const loadedFills = root.controller
                            ? root.controller.tradeHistory.length : 0
        let text
        if (stats.count !== root.historyTotal) {
            text = qsTr("This page · %1 of %2 loaded round trips shown · %3 closed · net %4 · fees %5")
                .arg(stats.count)
                .arg(root.historyTotal)
                .arg(stats.closed)
                .arg(Format.signed(stats.net))
                .arg(Format.fee(stats.fees))
        } else {
            text = qsTr("This page · %1 loaded fills → %2 round trips · %3 closed · %4 open · round-trip win rate %5 · net %6 · fees %7")
                .arg(loadedFills)
                .arg(stats.count)
                .arg(stats.closed)
                .arg(stats.count - stats.closed)
                .arg(root.winRateText(stats.winRate))
                .arg(Format.signed(stats.net))
                .arg(Format.fee(stats.fees))
        }
        // The page total grows when "Load older" succeeds; say so when the
        // engine has another page behind the loaded one.
        if (root.controller && root.controller.canLoadOlderHistory) {
            text += qsTr(" · older rows available")
        }
        return text
    }

    /// Proportional column widths, shared by the header and every row.
    /// Ratios of the viewport keep the nine-column table inside the 860 px
    /// minimum window instead of a fixed 938 px row behind a scrollbar.
    /// Order: time, symbol, side, qty, price, pnl, status, fees. The ninth
    /// (Strategy) column absorbs the remainder, so flooring the others can
    /// never leave a gap on the right.
    ///
    /// The header separators are draggable: dragging one moves width between
    /// its two columns (and, for the last separator, between Status and the
    /// flexible Strategy column), so the table always fits the viewport.
    property var historyRatios: [
        // Wider qty (3) and price (4) cells: contracts now carry the base
        // amount and closed rows show entry → exit.
        0.12, 0.08, 0.10, 0.12, 0.12, 0.11, 0.09, 0.10
    ]

    /// Table width minus the eight gaps between columns: the pixel basis a
    /// ratio is converted from/into while dragging.
    readonly property real historyAvailableWidth:
        Math.max(1, historyList.width - Style.gapSmall * 8)

    function historyColumnWidth(ratio) {
        // Nine columns, eight gaps between them.
        const gaps = Style.gapSmall * 8
        return Math.max(28, Math.floor((historyList.width - gaps) * ratio))
    }

    /// X of the drag handle that sits after `boundary` (0..7).
    function historyBoundaryX(boundary) {
        const gap = Style.gapSmall
        let x = 0

        for (let i = 0; i <= boundary; ++i) {
            x += historyColumnWidth(historyRatios[i]) + gap
        }

        return x - gap / 2 - 3.5
    }

    /// Move width between the column after `boundary` and its neighbour.
    ///
    /// The last boundary trades against the flexible Strategy column instead
    /// of a fixed ratio. Reassigning the array (not mutating it) is what makes
    /// every binding re-evaluate.
    function resizeHistoryColumn(boundary, deltaRatio) {
        if (boundary < 0 || boundary >= historyRatios.length) {
            return
        }

        const next = historyRatios.slice()
        const count = next.length
        const minRatio = 0.03

        if (boundary < count - 1) {
            const left = next[boundary] + deltaRatio
            const right = next[boundary + 1] - deltaRatio

            if (left < minRatio || right < minRatio) {
                return
            }

            next[boundary] = left
            next[boundary + 1] = right
        } else {
            // Last fixed column vs the flexible Strategy column.
            let total = 0

            for (let i = 0; i < count; ++i) {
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

        historyRatios = next
    }

    /// Status colour shared by all three views. Recognised terminal states get
    /// the semantic colour; anything else stays neutral rather than guessing.
    function statusColor(status) {
        if (status === "filled" || status === "closed") {
            return Style.success
        }
        if (status === "cancelled" || status === "canceled" || status === "rejected") {
            return Style.danger
        }
        if (status === "open" || status === "active" || status === "new") {
            return Style.accentText
        }
        return Style.secondaryText
    }

    /// Restate both combo selections from the filter values. ComboBox resets
    /// `currentIndex` itself when its model is replaced, and a field that
    /// displays a filter that is not applied is worse than no filter at all.
    /// Callers schedule this for the next event-loop turn so it runs after
    /// the model binding has settled, not in the middle of the change.
    function syncFilterCombos() {
        strategyCombo.currentIndex =
            Math.max(0, root.strategyOptions.indexOf(root.strategyFilter))
        dateCombo.currentIndex =
            Math.max(0, root.dateKeys.indexOf(root.historyDate))
    }

    function applySessionReset() {
        // Every filter below referred to the previous engine's data. The
        // strategy filter is also dropped when its key disappears, and the
        // expanded row when its key vanishes; the selected day likewise came
        // from a day list the controller has just emptied, so it is dropped
        // here once the new endpoint is live.
        // A custom time window is left alone on purpose: it is an explicit
        // operator choice that the controller preserves across attaches, and
        // if it hides the new engine's fills the filtered-empty state names it
        // together with a Clear filters action.
        root.expandedKey = ""
        root.strategyFilter = ""
        if (root.historyDate !== "" && root.controller) {
            root.controller.setHistoryDate("")
        }
    }

    // -- Page header --------------------------------------------------------
    PageHeader {
        Layout.fillWidth: true
        title: qsTr("Orders")
        subtitle: root.headerSubtitle
        badges: root.controller && root.controller.mode.length > 0
                ? [ { text: root.controller.mode.toUpperCase(),
                      tone: root.controller.mode } ]
                : []

        FreshnessLabel {
            // History has its own poll clock; claiming "orders just now" while
            // the table is reading an older history reply hides staleness.
            lastUpdatedMs: root.controller
                           ? (root.historyView ? root.controller.lastHistoryMs
                                               : root.controller.lastOrdersMs)
                           : 0
            prefix: root.historyView ? qsTr("history") : qsTr("orders")
        }

        MacButton {
            text: qsTr("Refresh")
            onClicked: {
                if (!root.controller) return
                root.controller.refreshAll()
                // The header totals and the history table both come from the
                // history reply, so refresh it from every view, not only
                // while History is the active segment.
                root.controller.fetchTradeHistory()
            }
        }
    }

    // -- View and market filters -------------------------------------------
    //
    // One row: both segments share the width so the pair still fits the
    // minimum window. The market control now scopes the History view too.
    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gap

        MacSegmentedControl {
            Layout.fillWidth: true
            Layout.maximumWidth: 420
            items: [
                qsTr("All (%1)").arg(root.marketSegmentCount(0)),
                qsTr("Spot (%1)").arg(root.marketSegmentCount(1)),
                qsTr("CFD (%1)").arg(root.marketSegmentCount(2)),
                qsTr("Futures (%1)").arg(root.marketSegmentCount(3))
            ]
            currentIndex: root.marketIndex
            onActivated: function (index) { root.marketIndex = index }
        }

        MacSegmentedControl {
            Layout.fillWidth: true
            Layout.maximumWidth: 400
            items: [qsTr("Active (%1)").arg(root.activeCount),
                    qsTr("Recent (%1)").arg(root.reportCount),
                    qsTr("History (%1)").arg(root.historyCount)]
            currentIndex: viewStack.currentIndex
            onActivated: function (index) {
                viewStack.currentIndex = index
                if (index === 2 && root.controller) {
                    root.controller.fetchTradeHistory()
                }
            }
        }
    }

    // -- History filters ----------------------------------------------------
    //
    // Separate row, shown only in the History view: combos plus their own
    // escape hatch. Index 0 of the day combo describes the current state
    // ("All dates" or "Custom range") and is never a destructive action; the
    // Clear range button next to the wheels owns that.
    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gapSmall
        visible: root.historyView

        SelectableText {
            text: qsTr("Strategy")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
        }

        MacComboBox {
            id: strategyCombo
            Layout.preferredWidth: 180
            model: root.strategyOptions.map(function(key) {
                return root.strategyLabel(key)
            })
            onActivated: function(index) {
                root.strategyFilter = root.strategyOptions[index] || ""
            }
        }

        SelectableText {
            text: qsTr("Day")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
        }

        MacComboBox {
            id: dateCombo
            Layout.preferredWidth: 170
            model: root.dateOptions
            onActivated: function(index) {
                if (!root.controller) return
                // The entry at index 0 is the displayed state when a custom
                // range is active; activating it must not throw that range
                // away. Clearing the range stays an explicit button.
                if (0 === index && root.hasHistoryRange) {
                    return
                }
                root.controller.setHistoryDate(root.dateKeys[index] || "")
            }
        }

        Item { Layout.fillWidth: true }

        MacButton {
            text: qsTr("Clear filters")
            enabled: root.canClearFilters
            onClicked: root.clearFilters()
        }
    }

    StackLayout {
        id: viewStack

        Layout.fillWidth: true
        Layout.fillHeight: true
        currentIndex: 0

        // -- Active orders --------------------------------------------------
        ColumnLayout {
            spacing: 0

            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: Style.pad + 10
                Layout.rightMargin: Style.pad + 10
                spacing: Style.gap

                SelectableText { text: qsTr("Symbol"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 130 }
                SelectableText { text: qsTr("Side"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 60 }
                SelectableText { text: qsTr("Type"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 80 }
                SelectableText {
                    text: qsTr("Filled / qty")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                    horizontalAlignment: Text.AlignRight
                    Layout.preferredWidth: 120
                }
                SelectableText { text: qsTr("Status"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 90 }
                SelectableText { text: qsTr("Market"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.fillWidth: true }
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.margins: Style.pad

                ListView {
                    id: activeList

                    anchors.fill: parent
                    visible: "ready" === root.listState(activeList.count)
                    spacing: 6
                    clip: true
                    model: root.activeModel

                    delegate: Rectangle {
                        width: activeList.width
                        height: 40
                        radius: Style.radius
                        color: hover.hovered ? Style.controlBackgroundHover
                                             : Style.contentBackground
                        border.width: 1
                        border.color: Style.separator

                        HoverHandler { id: hover }

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            spacing: Style.gap

                            SelectableText {
                                text: model.symbol === undefined ? "" : model.symbol
                                color: Style.text
                                font.pixelSize: Style.fontSizeBody
                                Layout.preferredWidth: 130
                            }
                            SelectableText {
                                text: root.sideLabel(model.side)
                                color: "buy" === model.side ? Style.upColor
                                                            : Style.downColor
                                font.pixelSize: Style.fontSizeBody
                                Layout.preferredWidth: 60
                            }
                            SelectableText {
                                text: root.typeLabel(model.type)
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeBody
                                Layout.preferredWidth: 80
                            }
                            SelectableText {
                                text: Format.qty(model.filled_qty) + " / "
                                      + Format.qty(model.requested_qty)
                                color: Style.text
                                font.pixelSize: Style.fontSizeBody
                                font.family: Style.monoFamily
                                horizontalAlignment: Text.AlignRight
                                Layout.preferredWidth: 120
                            }
                            SelectableText {
                                text: root.statusLabel(model.status)
                                color: root.statusColor(model.status === undefined
                                                        ? "" : model.status)
                                font.pixelSize: Style.fontSizeSmall
                                Layout.preferredWidth: 90
                            }
                            SelectableText {
                                text: root.marketLabel(model.market_type)
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                Layout.fillWidth: true
                            }
                        }
                    }
                }

                StateView {
                    anchors.fill: parent
                    state: root.listState(activeList.count)
                    title: {
                        if ("loading" === state) return qsTr("Loading active orders…")
                        if ("error" === state) return qsTr("Active orders are unavailable")
                        return qsTr("No active orders")
                    }
                    message: {
                        if ("loading" === state) {
                            return qsTr("Waiting for the first orders reply.")
                        }
                        if ("error" === state) {
                            return root.controller
                                   && root.controller.lastError.length > 0
                                   ? root.controller.lastError
                                   : qsTr("The control socket is disconnected.")
                        }
                        return qsTr("Orders resting on the book appear here; place and cancel them in the Gate app or the engine REPL.")
                    }
                    actionText: "error" === state ? qsTr("Retry") : ""
                    onActionTriggered: if (root.controller) root.controller.refreshAll()
                }
            }
        }

        // -- Recent fills ---------------------------------------------------
        ColumnLayout {
            spacing: 0

            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: Style.pad + 10
                Layout.rightMargin: Style.pad + 10
                spacing: Style.gap

                SelectableText { text: qsTr("Symbol"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 130 }
                SelectableText { text: qsTr("Status"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 90 }
                SelectableText {
                    text: qsTr("Fill price")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                    horizontalAlignment: Text.AlignRight
                    Layout.preferredWidth: 110
                }
                SelectableText { text: qsTr("Market"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: 90 }
                SelectableText { text: qsTr("Filled at"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.fillWidth: true }
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.margins: Style.pad

                ListView {
                    id: reportList

                    anchors.fill: parent
                    visible: "ready" === root.listState(reportList.count)
                    spacing: 6
                    clip: true
                    model: root.reportModel

                    delegate: Rectangle {
                        width: reportList.width
                        height: 40
                        radius: Style.radius
                        color: hover2.hovered ? Style.controlBackgroundHover
                                              : Style.contentBackground
                        border.width: 1
                        border.color: Style.separator

                        HoverHandler { id: hover2 }

                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 10
                            anchors.rightMargin: 10
                            spacing: Style.gap

                            SelectableText {
                                text: model.symbol === undefined ? "" : model.symbol
                                color: Style.text
                                font.pixelSize: Style.fontSizeBody
                                Layout.preferredWidth: 130
                            }
                            SelectableText {
                                // ExecutionReport serializes `final_status`,
                                // not `status`.
                                text: root.statusLabel(model.final_status)
                                color: root.statusColor(model.final_status === undefined
                                                        ? "" : model.final_status)
                                font.pixelSize: Style.fontSizeBody
                                Layout.preferredWidth: 90
                            }
                            SelectableText {
                                text: Format.price(model.avg_fill_price)
                                color: Style.text
                                font.pixelSize: Style.fontSizeBody
                                font.family: Style.monoFamily
                                horizontalAlignment: Text.AlignRight
                                Layout.preferredWidth: 110
                            }
                            SelectableText {
                                text: root.marketLabel(model.market_type)
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                Layout.preferredWidth: 90
                            }
                            SelectableText {
                                text: model.fill_time_str === undefined ? ""
                                      : model.fill_time_str
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                Layout.fillWidth: true
                            }
                        }
                    }
                }

                StateView {
                    anchors.fill: parent
                    state: root.listState(reportList.count)
                    title: {
                        if ("loading" === state) return qsTr("Loading recent fills…")
                        if ("error" === state) return qsTr("Recent fills are unavailable")
                        return qsTr("No recent fills")
                    }
                    message: {
                        if ("loading" === state) {
                            return qsTr("Waiting for the first execution report.")
                        }
                        if ("error" === state) {
                            return root.controller
                                   && root.controller.lastError.length > 0
                                   ? root.controller.lastError
                                   : qsTr("The control socket is disconnected.")
                        }
                        return qsTr("Gated fill reports are kept for the latest few orders; older fills are under History.")
                    }
                    actionText: "error" === state ? qsTr("Retry") : ""
                    onActionTriggered: if (root.controller) root.controller.refreshAll()
                }
            }
        }

        // -- Trade history --------------------------------------------------
        // Persisted fills from get_trade_history with the engine's whole-
        // window summary above the page-local one. The table is proportional
        // so it fits the minimum window without a horizontal scrollbar.
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: Style.pad
            Layout.rightMargin: Style.pad
            Layout.bottomMargin: Style.gapSmall
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                wrapMode: Text.WordWrap
                text: root.windowSummaryText
            }

            SelectableText {
                Layout.fillWidth: true
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
                wrapMode: Text.WordWrap
                text: root.pageSummaryText
            }

            // Inclusive time window. Each field opens a scroll-wheel picker;
            // the controller owns the state, so a field only displays it and
            // reports the confirmed instant. Either side may stay empty, which
            // makes the window half-open.
            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gapSmall

                SelectableText {
                    text: qsTr("From")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                DateTimeWheel {
                    Layout.preferredWidth: 156
                    epochMs: root.historyFromMs
                    fallbackMs: {
                        const start = new Date()
                        start.setHours(0, 0, 0, 0)
                        return start.getTime()
                    }
                    onPicked: function(ms) {
                        if (root.controller) {
                            root.controller.setHistoryRange(ms, root.historyToMs)
                        }
                    }
                }

                SelectableText {
                    text: qsTr("To")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                DateTimeWheel {
                    Layout.preferredWidth: 156
                    epochMs: root.historyToMs
                    fallbackMs: Date.now()
                    onPicked: function(ms) {
                        if (root.controller) {
                            root.controller.setHistoryRange(root.historyFromMs, ms)
                        }
                    }
                }

                MacButton {
                    text: qsTr("Clear range")
                    enabled: root.hasHistoryRange
                    onClicked: {
                        if (root.controller) root.controller.setHistoryRange(0, 0)
                    }
                }
                Item { Layout.fillWidth: true }
            }

            // Quick windows and the Daily P&L view. These buttons write the
            // same controller window the wheels above edit, so the two rows
            // can never disagree; the active window is highlighted.
            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gapSmall

                SelectableText {
                    text: qsTr("Quick range")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                MacButton {
                    text: qsTr("Today")
                    primary: 1 === root.quickRangeDays
                    onClicked: root.applyQuickRange(1)
                }
                MacButton {
                    text: qsTr("7D")
                    primary: 7 === root.quickRangeDays
                    onClicked: root.applyQuickRange(7)
                }
                MacButton {
                    text: qsTr("30D")
                    primary: 30 === root.quickRangeDays
                    onClicked: root.applyQuickRange(30)
                }
                MacButton {
                    text: qsTr("All")
                    primary: !root.hasHistoryRange
                    onClicked: root.applyQuickRange(0)
                }

                Item { Layout.fillWidth: true }

                MacButton {
                    text: qsTr("Daily P&L")
                    onClicked: dailyPnl.open()
                }
            }

            // The list and the state view share one plain Item: a ListView is
            // a Layout item with no intrinsic height, and a state placed
            // directly in a ColumnLayout is undefined behaviour. The wrapper
            // gives both a real box and lets the state centre over the
            // viewport instead of the list content.
            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

                ListView {
                    id: historyList
                    anchors.fill: parent
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    // Same ten-SelectableText row as the CFD history dialog;
                    // recycle delegates and keep a screen of rows cached so a
                    // wheel step reuses existing TextEdits instead of building
                    // a new set at the viewport edge.
                    reuseItems: true
                    cacheBuffer: 800

                    // Group by Beijing (UTC+8) day. Section headers make the
                    // per-day blocks obvious without leaving the table view,
                    // and let the row time stay "hh:mm:ss" (the day is on the
                    // header).
                    section.property: "dateKey"
                    section.criteria: ViewSection.FullString
                    section.delegate: Rectangle {
                        width: historyList.width
                        height: 28
                        color: Style.contentBackground

                        SelectableText {
                            anchors.left: parent.left
                            anchors.leftMargin: 4
                            anchors.verticalCenter: parent.verticalCenter
                            text: root.dateLabel(section)
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                            font.bold: true
                        }
                    }

                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                    header: Item {
                        id: historyHeader
                        width: historyList.width
                        height: 24

                        RowLayout {
                            anchors.fill: parent
                            spacing: Style.gapSmall
                            SelectableText { text: qsTr("Time"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[0]) }
                            SelectableText { text: qsTr("Symbol"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[1]) }
                            SelectableText { text: qsTr("Entry side"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[2]) }
                            SelectableText { text: qsTr("Entry qty"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   horizontalAlignment: Text.AlignRight
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[3]) }
                            SelectableText { text: qsTr("Entry → exit"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   horizontalAlignment: Text.AlignRight
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[4]) }
                            SelectableText { text: qsTr("Net PnL"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   horizontalAlignment: Text.AlignRight
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[5]) }
                            SelectableText { text: qsTr("Status"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[6]) }
                            SelectableText { text: qsTr("Fees"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   horizontalAlignment: Text.AlignRight
                                   Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[7]) }
                            SelectableText { text: qsTr("Strategy"); color: Style.labelText
                                   font.pixelSize: Style.fontSizeSmall
                                   Layout.fillWidth: true }
                        }

                        // Draggable separators: one after each fixed column
                        // (0..7). The last trades width with the flexible
                        // Strategy column; the others exchange width with
                        // their right neighbour. The total stays constant, so
                        // the table never needs a horizontal scrollbar.
                        Repeater {
                            model: root.historyRatios.length

                            delegate: Item {
                                property int boundary: index
                                property point pressPoint

                                x: root.historyBoundaryX(index)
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
                                        root.resizeHistoryColumn(
                                            boundary,
                                            (point.x - pressPoint.x)
                                                / root.historyAvailableWidth)
                                    }
                                }
                            }
                        }
                    }

                    // One row per ROUND TRIP. The fills behind it are paired
                    // in C++ by exchange_position_id, so a buy and its sell
                    // are one order; clicking expands the entry and exit legs.
                    delegate: Rectangle {
                        required property var modelData
                        required property int index

                        width: historyList.width
                        height: orderExpanded
                            ? 30 + order.legs.length * 24
                              + (order.unpaired ? 22 : 0) + 6
                            : 30
                        color: orderExpanded ? Style.controlBackgroundHover
                                             : "transparent"
                        radius: orderExpanded ? Style.radius : 0

                        readonly property var order: modelData
                        readonly property bool orderExpanded:
                            root.expandedKey === String(modelData.key)

                        ColumnLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 4
                            anchors.rightMargin: 4
                            spacing: 0

                            RowLayout {
                                Layout.fillWidth: true
                                Layout.preferredHeight: 30
                                spacing: Style.gapSmall

                                SelectableText {
                                    text: (orderExpanded ? "▾ " : "▸ ")
                                        + Format.time(Number(order.exit_time_ms)
                                                      || Number(order.entry_time_ms)
                                                      || 0)
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[0])
                                }
                                SelectableText {
                                    text: order.symbol
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[1])
                                }
                                SelectableText {
                                    text: order.orphan ? Format.dash : root.sideLabel(order.side)
                                    color: order.orphan
                                           ? Style.secondaryText
                                           : ("buy" === String(order.side)
                                              ? Style.upColor : Style.downColor)
                                    font.pixelSize: Style.fontSizeSmall
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[2])
                                }
                                SelectableText {
                                    // Show the base-currency amount behind a
                                    // contract quantity: "10 ×200" reads as
                                    // 2000 units and hides that 10 ETH
                                    // contracts are only 0.1 ETH — the PnL
                                    // then looks 100x off the price move.
                                    // Spot rows (quanto == 1) keep the old
                                    // quantity × leverage form.
                                    text: {
                                        const qty = Number(order.quantity || 0)
                                        const quanto = Number(order.quanto_multiplier || 1)
                                        const base = String(order.symbol || "").split("_")[0]
                                        const lev = Number(order.leverage || 0)
                                        if (quanto > 0 && quanto !== 1) {
                                            const levText = lev > 0 ? " ×" + lev : ""
                                            return Format.qty(qty) + " ("
                                                + Format.qty(qty * quanto) + " "
                                                + base + ")" + levText
                                        }
                                        return lev > 0
                                            ? Format.qty(qty) + " ×" + lev
                                            : Format.qty(qty)
                                    }
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                    horizontalAlignment: Text.AlignRight
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[3])
                                }
                                SelectableText {
                                    // Closed round trips show both prices so
                                    // the move is explicit; an open trip only
                                    // has its entry price. An orphan exit has
                                    // no known entry: show "— → exit" rather
                                    // than echoing the close price as entry.
                                    text: order.orphan
                                          ? Format.dash + " → "
                                            + Format.price(order.exit_price)
                                          : (order.status === "closed"
                                             ? Format.price(order.entry_price)
                                               + " → " + Format.price(order.exit_price)
                                             : Format.price(order.entry_price))
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                    horizontalAlignment: Text.AlignRight
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[4])
                                }
                                SelectableText {
                                    // Net of BOTH legs' fees. Only a closed
                                    // round trip has a realised result; an
                                    // open one must not read as a 0.00 win.
                                    text: order.status === "closed"
                                          ? Format.signed(order.net_pnl) : Format.dash
                                    color: Number(order.net_pnl || 0) >= 0
                                           ? Style.upColor : Style.downColor
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                    horizontalAlignment: Text.AlignRight
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[5])
                                }
                                SelectableText {
                                    text: order.unpaired
                                          ? qsTr("unpaired")
                                          : (order.status === "closed"
                                             ? qsTr("closed") : qsTr("open"))
                                    color: order.unpaired
                                           ? Style.warning
                                           : (order.status === "closed"
                                              ? Style.success : Style.accentText)
                                    font.pixelSize: Style.fontSizeSmall
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[6])
                                }
                                SelectableText {
                                    text: Format.fee(order.fees)
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                    horizontalAlignment: Text.AlignRight
                                    Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[7])
                                }
                                SelectableText {
                                    text: {
                                        const cid = String(order.client_order_id || "")
                                        if (cid.indexOf("xau_team:") === 0) {
                                            const parts = cid.split(":")
                                            if (parts.length > 1 && parts[1] !== "") {
                                                return parts[1]
                                            }
                                        }
                                        const raw = String(order.strategy || cid || "")
                                        if (raw.startsWith("ext_close")
                                            || raw.endsWith("_sync")) {
                                            return qsTr("Manual order")
                                        }
                                        return order.strategy || cid || Format.dash
                                    }
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                    Layout.fillWidth: true
                                }
                            }

                            // The two legs, revealed on click: buy time/price
                            // and sell time/price (order is chronological, so
                            // the entry leg always comes first). The legs are
                            // hidden while the row is collapsed — the delegate
                            // height is only 30 px then, so a visible leg
                            // would be painted on top of the next row. Each
                            // cell reuses the table column width so the legs
                            // stay under the header.
                            Repeater {
                                model: order.legs

                                delegate: RowLayout {
                                    Layout.fillWidth: true
                                    Layout.preferredHeight: 24
                                    visible: orderExpanded
                                    spacing: Style.gapSmall

                                    SelectableText {
                                        text: Format.time(Number(modelData.time_ms) || 0)
                                        color: Style.secondaryText
                                        font.pixelSize: Style.fontSizeSmall
                                        font.family: Style.monoFamily
                                        Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[0])
                                    }
                                    // Symbol is omitted on a leg: both legs are
                                    // the same instrument as the round trip.
                                    Item { Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[1]) }
                                    SelectableText {
                                        text: root.sideLabel(modelData.side)
                                        color: "buy" === String(modelData.side)
                                               ? Style.upColor : Style.downColor
                                        font.pixelSize: Style.fontSizeSmall
                                        font.bold: true
                                        Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[2])
                                    }
                                    SelectableText {
                                        text: {
                                            const qty = Number(modelData.quantity || 0)
                                            const quanto = Number(modelData.quanto_multiplier || 1)
                                            const base = String(modelData.symbol
                                                                || order.symbol || "").split("_")[0]
                                            if (quanto > 0 && quanto !== 1) {
                                                return "×" + Format.qty(qty) + " ("
                                                    + Format.qty(qty * quanto) + " "
                                                    + base + ")"
                                            }
                                            return "×" + Format.qty(qty)
                                        }
                                        color: Style.text
                                        font.pixelSize: Style.fontSizeSmall
                                        font.family: Style.monoFamily
                                        horizontalAlignment: Text.AlignRight
                                        Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[3])
                                    }
                                    SelectableText {
                                        text: Format.price(modelData.price)
                                        color: Style.text
                                        font.pixelSize: Style.fontSizeSmall
                                        font.family: Style.monoFamily
                                        horizontalAlignment: Text.AlignRight
                                        Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[4])
                                    }
                                    SelectableText {
                                        // PnL belongs to the exit leg only.
                                        text: modelData.is_exit === true
                                              ? Format.signed(modelData.pnl) : ""
                                        color: Number(modelData.pnl || 0) >= 0
                                               ? Style.upColor : Style.downColor
                                        font.pixelSize: Style.fontSizeSmall
                                        font.family: Style.monoFamily
                                        horizontalAlignment: Text.AlignRight
                                        Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[5])
                                    }
                                    Item { Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[6]) }
                                    SelectableText {
                                        text: Format.fee(modelData.fees)
                                        color: Style.secondaryText
                                        font.pixelSize: Style.fontSizeSmall
                                        font.family: Style.monoFamily
                                        horizontalAlignment: Text.AlignRight
                                        Layout.preferredWidth: root.historyColumnWidth(root.historyRatios[7])
                                    }
                                    SelectableText {
                                        text: String(modelData.order_id || "")
                                        color: Style.secondaryText
                                        font.pixelSize: Style.fontSizeCaption
                                        font.family: Style.monoFamily
                                        Layout.fillWidth: true
                                    }
                                }
                            }

                            SelectableText {
                                Layout.fillWidth: true
                                visible: orderExpanded && order.unpaired === true
                                text: qsTr("Legacy fill without a venue id — cannot be paired")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                            }
                        }

                        // Declared last so it sits above the SelectableText
                        // cells (a TextEdit consumes clicks). Clicking toggles
                        // the legs instead of opening a separate dialog.
                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                const key = String(modelData.key)
                                root.expandedKey =
                                    (root.expandedKey === key) ? "" : key
                            }
                        }
                    }
                }

                StateView {
                    anchors.fill: parent
                    state: root.historyState
                    title: {
                        if ("loading" === state) return qsTr("Loading trade history…")
                        if ("error" === state) return qsTr("Trade history is unavailable")
                        return root.canClearFilters
                               ? qsTr("No trades match these filters")
                               : qsTr("No trades recorded yet")
                    }
                    message: {
                        if ("loading" === state) {
                            return qsTr("Waiting for the first trade-history reply.")
                        }
                        if ("error" === state) {
                            return root.controller
                                   && root.controller.lastError.length > 0
                                   ? root.controller.lastError
                                   : qsTr("The control socket is disconnected.")
                        }
                        if (root.canClearFilters) {
                            return qsTr("Filters: %1. Clearing them shows every loaded row.")
                                .arg(root.filterSummary())
                        }
                        return qsTr("Fills appear here once the engine records a trade.")
                    }
                    actionText: "error" === state
                                ? qsTr("Retry")
                                : (root.canClearFilters ? qsTr("Clear filters") : "")
                    onActionTriggered: {
                        if ("error" === state) {
                            if (root.controller) {
                                root.controller.refreshAll()
                                root.controller.fetchTradeHistory()
                            }
                            return
                        }
                        root.clearFilters()
                    }
                }
            }

            MacButton {
                Layout.alignment: Qt.AlignHCenter
                visible: root.controller
                         && root.controller.canLoadOlderHistory
                text: qsTr("Load older")
                onClicked: {
                    if (root.controller) root.controller.fetchOlderTradeHistory()
                }
            }
        }
    }

    // Authoritative combo state. ComboBox assigns `currentIndex` itself on a
    // user pick, which would destroy a plain binding; a Binding element is
    // not destroyed by that write and re-applies whenever the filter or its
    // option list changes. `syncFilterCombos()` additionally re-asserts the
    // index when a model replacement resets it in the same event loop.
    Binding {
        target: strategyCombo
        property: "currentIndex"
        value: Math.max(0, root.strategyOptions.indexOf(root.strategyFilter))
        restoreMode: Binding.RestoreBindingOrValue
    }

    Binding {
        target: dateCombo
        property: "currentIndex"
        value: Math.max(0, root.dateKeys.indexOf(root.historyDate))
        restoreMode: Binding.RestoreBindingOrValue
    }

    // Re-assert both combo selections whenever their option list is rebuilt:
    // a ComboBox resets `currentIndex` on a model change, and the combos must
    // always display the filter that is actually applied.
    Connections {
        target: root.controller
        function onTradeHistoryChanged() {
            if (!root.controller) return
            Qt.callLater(function() { root.syncFilterCombos() })

            // An expanded row from the previous account must not linger: its
            // key is meaningless in the new engine's rows, and leaving it set
            // would silently expand whichever new row happened to match.
            if (root.expandedKey === "") return
            const orders = root.controller.mergedTradeHistory
            for (let i = 0; i < orders.length; ++i) {
                if (String(orders[i].key) === root.expandedKey) return
            }
            root.expandedKey = ""
        }

        function onHistoryDatesChanged() {
            if (!root.controller) return
            Qt.callLater(function() { root.syncFilterCombos() })

            // The controller empties the day list and forgets every poll
            // timestamp only when it drops the session to attach a different
            // engine. A normal answer with no rows keeps lastHistoryMs > 0, so
            // this pair identifies a session reset and not an empty dataset.
            if (root.controller.historyDates.length === 0
                && root.controller.lastHistoryMs <= 0) {
                root.pendingSessionReset = true
            }
        }

        // The history fetch is on-demand (segment click / Refresh) and is
        // dropped while the REST socket is still connecting. Retry once the
        // connection is ready, and apply the deferred session reset first so
        // the refetch is not bracketed by the previous engine's window.
        function onConnectionStateChanged() {
            if (!root.controller) return
            if (root.pendingSessionReset
                && root.controller.connectionState === EngineController.Ready) {
                root.pendingSessionReset = false
                root.applySessionReset()
            }
            if (viewStack.currentIndex === 2) {
                root.controller.fetchTradeHistory()
            }
        }
    }

    /// History is live data: keep the loaded page current while it is the
    /// visible segment. The hidden Team page also polls history, but this
    /// table must not depend on another page being constructed.
    Timer {
        interval: 5000
        running: root.visible && root.historyView && root.controller
                 && root.controller.connectionState === EngineController.Ready
        repeat: true
        onTriggered: if (root.controller) root.controller.fetchTradeHistory()
    }

    /// Per-day roll-up over exactly the rows the History table is showing:
    /// every filter above (strategy, market, time window) already applied.
    DailyPnlDialog {
        id: dailyPnl
        parentWindow: root.hostWindow
        controller: root.controller
        orders: root.filteredHistory
        scopeLabel: {
            const filters = root.filterSummary()
            return filters.length > 0 ? filters : qsTr("all loaded trades")
        }
    }
}
