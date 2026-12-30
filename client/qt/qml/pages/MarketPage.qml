import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQml.Models
import Pulse.Client

/// Live market view: one symbol, one sample per second, 10-second candles.
///
/// Data path: MarketStream (C++) polls the engine's get_market method at 1 Hz,
/// folds the tickers into CandleAggregator buckets and exposes the candle list
/// as a QVariantList. The chart is drawn locally with Canvas, so the client
/// stays free of charting dependencies.
///
/// Feed state: the page derives an explicit idle/connecting/warming/live/
/// stale/failed state from the stream's own flags, the last sample arrival and
/// the controller's error. The old placeholder claimed it was collecting
/// samples whenever `streaming` was true, including while every poll failed.
///
/// Layout note: the toolbar is deliberately narrow (symbol picker, market
/// picker, period selector, Start/Stop) and the live price block lives inside
/// the chart card. The page also has to fit the 860 px minimum window, where
/// the page slot is only 651 px wide; a single row holding the price block
/// would push the controls off the right edge.
ColumnLayout {
    id: root

    property var controller
    property bool userStopped: false
    property bool showRaw: false
    /// Discreet work mode: hide the chart and print one line per tick instead.
    property bool terminalMode: false
    /// Guards the log against being cleared when the same symbol resumes.
    property string loggedSymbol: ""
    property string loggedMarket: ""

    /// The stream is owned by EngineController so it shares the control-socket
    /// endpoint and token without duplicating the login form state.
    readonly property var stream: root.controller ? root.controller.marketStream : null

    /// EMA periods and their line colours. The strip and the chart share both
    /// so a value always matches its curve.
    readonly property var emaPeriods: [7, 14, 30, 60, 200]
    readonly property var emaColors: ["#F5A623", "#4A90D9", "#7ED321", "#BD10E0", "#50E3C2"]

    /// Re-evaluated whenever the C++ candlesChanged signal fires.
    readonly property var candleData: (root.stream && root.stream.candles)
                                      ? root.stream.candles : []
    readonly property int candleCount: root.candleData.length

    readonly property string lastSampleText: root.stream
                                            ? Format.time(root.stream.lastSampleMs)
                                            : Format.dash

    // -- Feed state ---------------------------------------------------------
    //
    // One derived state, so every surface (header pill, chart placeholder,
    // retry action) agrees on whether the feed is actually working:
    // 1. idle       - never started, or the operator pressed Stop.
    // 2. failed     - the stream carries an error; it must be shown in full.
    // 3. connecting - streaming, but no ticker has produced a price yet.
    // 4. stale      - a ticker arrived, but the exchange stamp or the poll
    //                 cadence says it is older than the 5 s freshness window.
    // 5. warming    - fresh ticks arrive, but the first candle has not closed,
    //                 so the chart has no completed bar yet.
    // 6. live       - fresh ticks and at least one closed candle.
    readonly property bool hasClosedCandle: {
        for (let i = 0; i < root.candleCount; ++i) {
            if (root.candleData[i].closed) {
                return true
            }
        }
        return false
    }

    readonly property string feedState: {
        if (!root.stream || !root.stream.streaming) {
            return "idle"
        }
        if (root.stream.lastError.length > 0) {
            return "failed"
        }
        if (!root.stream.engineReady) {
            return "connecting"
        }
        if (root.stream.stale) {
            return "stale"
        }
        if (!root.hasClosedCandle) {
            return "warming"
        }
        return "live"
    }

    readonly property string feedLabel: {
        if ("live" === root.feedState) {
            return qsTr("LIVE")
        }
        if ("warming" === root.feedState) {
            return qsTr("WARMING")
        }
        if ("connecting" === root.feedState) {
            return qsTr("CONNECTING")
        }
        if ("stale" === root.feedState) {
            return qsTr("STALE")
        }
        if ("failed" === root.feedState) {
            return qsTr("FAILED")
        }
        return qsTr("STOPPED")
    }

    readonly property string feedTone: {
        if ("live" === root.feedState) {
            return "success"
        }
        if ("warming" === root.feedState) {
            return "accent"
        }
        if ("stale" === root.feedState) {
            return "warning"
        }
        if ("failed" === root.feedState) {
            return "danger"
        }
        return "neutral"
    }

    /// Symbol actually plotted: the live stream once it runs, the pending
    /// selection before that. The chart card itself does not name the
    /// instrument, so the header must.
    readonly property string activeSymbol: {
        if (root.stream && root.stream.symbol.length > 0) {
            return root.stream.symbol
        }
        return root.effectiveSymbol()
    }

    readonly property string activeMarketLabel: {
        if (root.stream && root.stream.streaming) {
            return root.stream.marketType.length > 0
                   ? root.stream.marketType : qsTr("auto")
        }
        return root.marketTypeValue().length > 0
               ? root.marketTypeValue() : qsTr("auto")
    }

    readonly property int periodSec: root.stream ? root.stream.candlePeriodSec : 10

    readonly property string marketSubtitle: {
        if (root.activeSymbol.length === 0) {
            return qsTr("No symbol selected")
        }
        return qsTr("%1 · %2 candles · %3")
                .arg(root.activeSymbol)
                .arg(root.periodSec + "s")
                .arg(root.activeMarketLabel)
    }

    /// Engine identity for the header pill. Before the first status reply the
    /// controller's persisted paper flag is the only trustworthy answer; using
    /// its `mode` default would label a paper attach as LIVE for the first
    /// second, the exact ambiguity this redesign removes.
    readonly property string engineModeLabel: {
        if (!root.controller) {
            return ""
        }
        if (root.controller.connectionState === EngineController.Ready) {
            return root.controller.mode
        }
        return root.controller.paperMode ? "paper" : "live"
    }

    /// Mode identity plus feed state: the two facts a screenshot of this page
    /// must never leave ambiguous.
    readonly property var headerBadges: {
        const badges = []
        if (root.engineModeLabel.length > 0) {
            badges.push({ text: root.engineModeLabel.toUpperCase(),
                          tone: root.engineModeLabel })
        }
        badges.push({ text: root.feedLabel, tone: root.feedTone })
        return badges
    }

    /// What the chart card shows when it has nothing usable to draw, mapped
    /// onto StateView's loading/empty/error/ready vocabulary. A failure always
    /// wins, because stale candles under an error message read as live data.
    readonly property string overlayState: {
        if ("failed" === root.feedState) {
            return "error"
        }
        // Warming already has a forming candle, but showing the progress
        // message until the first bar closes is the honest version of the old
        // "collecting samples" placeholder.
        if ("warming" === root.feedState) {
            return "loading"
        }
        if (root.candleCount > 0) {
            return "ready"
        }
        if ("idle" === root.feedState || "stale" === root.feedState) {
            return "empty"
        }
        return "loading"
    }

    readonly property string overlayTitle: {
        if ("failed" === root.feedState) {
            return qsTr("Market feed failed")
        }
        if ("stale" === root.feedState) {
            return qsTr("No fresh samples")
        }
        if ("idle" === root.feedState) {
            return qsTr("Market feed is stopped")
        }
        if ("warming" === root.feedState) {
            return qsTr("Collecting the first candle…")
        }
        return qsTr("Connecting to the market feed…")
    }

    readonly property string overlayMessage: {
        if ("failed" === root.feedState) {
            // The whole message, not the old clipped footer fragment: the
            // difference between a bad symbol and a dead socket is exactly
            // what the operator needs to read here.
            return root.stream ? root.stream.lastError : ""
        }
        if ("stale" === root.feedState) {
            return qsTr("The engine answers, but every sample is older than "
                        + "the 5 s freshness window. Check the feed's clock "
                        + "and the engine log.")
        }
        if ("idle" === root.feedState) {
            if (root.effectiveSymbol().length === 0) {
                return qsTr("Choose a symbol and press Start.")
            }
            if (root.controller && !root.controller.pollingEnabled) {
                return qsTr("Polling is disabled in Settings; enable it to "
                            + "stream the market.")
            }
            if (root.controller
                && root.controller.connectionState !== EngineController.Ready) {
                return qsTr("The engine is not connected yet. The feed starts "
                            + "as soon as the control socket is ready.")
            }
            return qsTr("Press Start to stream this market.")
        }
        if ("warming" === root.feedState) {
            return qsTr("Fresh ticks are arriving; the chart appears when the "
                        + "first candle closes.")
        }
        if (root.controller
            && root.controller.connectionState !== EngineController.Ready
            && root.controller.lastError.length > 0) {
            return root.controller.lastError
        }
        return qsTr("Waiting for the first ticker from the engine.")
    }

    spacing: 0

    /// Newest-first command-line log. Capped so a full workday cannot grow the
    /// model without bound.
    ListModel {
        id: tickerLog
    }

    // -- helpers ------------------------------------------------------------

    /// Price formatting shared by the chart, the overlay and the terminal log.
    /// Format.price owns precision and thousands grouping, so this instrument
    /// cannot print a different precision here than on the other pages; a
    /// non-positive price means "no value yet" and renders as the shared dash
    /// rather than a misleading 0.00.
    function fmtPrice(value) {
        if (!isFinite(value) || value <= 0) {
            return Format.dash
        }
        return Format.price(value)
    }

    /// One EMA value from the stream's 1-minute kline strip, or an em dash
    /// when the engine has not published enough closed bars yet.
    function emaText(period) {
        if (!root.stream || !root.stream.ema) {
            return Format.dash
        }
        const value = root.stream.ema[String(period)]
        if (!isFinite(value) || value <= 0) {
            return Format.dash
        }
        return root.fmtPrice(value)
    }

    /// Pad a cell to a fixed width so the monospace log columns stay aligned.
    function padRight(value, width) {
        let text = "" + value
        while (text.length < width) {
            text += " "
        }
        return text
    }

    /// Append one command-line-style line per tick. Newest stays at index 0;
    /// the list is capped at 200 lines.
    function appendTickerLine() {
        if (!root.stream || root.stream.lastPrice <= 0) {
            return
        }

        const change = Format.percent(root.stream.changePct)
        const line = root.padRight(Format.time(Date.now()), 9)
                     + root.padRight(root.stream.symbol, 13)
                     + root.padRight(root.fmtPrice(root.stream.lastPrice), 12)
                     + root.padRight(change, 9)
                     + root.padRight("bid " + root.fmtPrice(root.stream.bid), 15)
                     + "ask " + root.fmtPrice(root.stream.ask)
                     + (root.stream.stale ? "  stale" : "")

        tickerLog.insert(0, { "line": line, "up": root.stream.changePct >= 0 })
        if (tickerLog.count > 200) {
            tickerLog.remove(200, tickerLog.count - 200)
        }
        if (terminalList.atYBeginning) {
            terminalList.positionViewAtBeginning()
        }
    }

    function effectiveSymbol() {
        const typed = symbolField.text.trim()
        if (typed.length > 0) {
            return typed
        }
        return symbolBox.currentText ? symbolBox.currentText : ""
    }

    /// "auto" means "let the engine pick its active market", which is what an
    /// empty market_type does on the wire.
    function marketTypeValue() {
        return marketBox.currentIndex === 0 ? "" : marketBox.currentText
    }

    function startStream() {
        if (root.controller && !root.controller.pollingEnabled) {
            return
        }
        root.userStopped = false
        const symbol = root.effectiveSymbol()
        if (root.stream && symbol.length > 0) {
            root.stream.start(symbol, root.marketTypeValue())
        }
    }

    function stopStream() {
        root.userStopped = true
        if (root.stream) {
            root.stream.stop()
        }
    }

    /// Header Refresh / failure Retry.
    ///
    /// Restarting with the same symbol is a cheap resume inside MarketStream:
    /// it keeps the collected candles, clears the last error and polls again,
    /// so a failed feed recovers without discarding the chart history.
    function refreshStream() {
        if (!root.stream) {
            return
        }
        if (root.stream.streaming && root.stream.symbol.length > 0) {
            root.stream.start(root.stream.symbol, root.stream.marketType)
            return
        }
        root.startStream()
    }

    /// Auto-start only when the page is actually on screen, the engine is
    /// Ready, polling is enabled, and the user has not pressed Stop on this
    /// visit.
    function maybeAutoStart() {
        if (!root.visible || root.userStopped || !root.stream || !root.controller) {
            return
        }
        if (!root.controller.pollingEnabled) {
            return
        }
        if (root.controller.connectionState !== EngineController.Ready) {
            return
        }
        if (root.stream.streaming) {
            return
        }
        const symbol = root.effectiveSymbol()
        if (symbol.length === 0) {
            return
        }
        root.stream.start(symbol, root.marketTypeValue())
    }

    // -- page header ---------------------------------------------------------

    PageHeader {
        Layout.fillWidth: true
        title: qsTr("Market")
        subtitle: root.marketSubtitle
        badges: root.headerBadges

        FreshnessLabel {
            lastUpdatedMs: root.stream ? root.stream.lastSampleMs : 0
            // Match MarketStream::kStaleAfterMs: past it the feed itself calls
            // the data stale, so the label must not keep looking healthy.
            warningAfterMs: 5000
            prefix: qsTr("last sample")
        }

        MacButton {
            text: qsTr("Refresh")
            // Starting needs a symbol and active polling; when either is
            // missing the button would be a silent no-op.
            enabled: root.effectiveSymbol().length > 0
                     && (!root.controller || root.controller.pollingEnabled)
            onClicked: root.refreshStream()
        }
    }

    // -- toolbar ------------------------------------------------------------

    RowLayout {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.gap
        spacing: Style.gap

        MacComboBox {
            id: symbolBox
            Layout.preferredWidth: 150
            Layout.minimumWidth: 0
            model: root.controller ? root.controller.symbols : []

            onActivated: {
                // The combo is now the source of truth; a stale typed symbol
                // must not silently override every later dropdown choice.
                symbolField.text = ""
                if (root.stream && root.stream.streaming) {
                    root.startStream()
                }
            }
        }

        MacTextField {
            id: symbolField
            Layout.preferredWidth: 120
            Layout.minimumWidth: 0
            placeholderText: qsTr("or type a symbol")

            onAccepted: {
                if (root.stream && root.stream.streaming) {
                    root.startStream()
                }
            }
        }

        MacComboBox {
            id: marketBox
            Layout.preferredWidth: 92
            Layout.minimumWidth: 0
            model: [qsTr("auto"), "spot", "futures", "cfd"]

            onActivated: {
                if (root.stream && root.stream.streaming) {
                    root.startStream()
                }
            }
        }

        MacSegmentedControl {
            id: periodControl
            Layout.preferredWidth: 126
            Layout.minimumWidth: 0
            items: ["1s", "5s", "10s"]
            currentIndex: root.stream
                          ? (root.stream.candlePeriodSec === 1 ? 0
                             : root.stream.candlePeriodSec === 5 ? 1 : 2)
                          : 2

            onActivated: function (index) {
                if (root.stream) {
                    root.stream.candlePeriodSec = [1, 5, 10][index]
                }
            }
        }

        MacButton {
            text: (root.stream && root.stream.streaming) ? qsTr("Stop") : qsTr("Start")
            primary: !(root.stream && root.stream.streaming)
            enabled: root.controller
                     && root.controller.connectionState === EngineController.Ready
                     && root.controller.pollingEnabled
            onClicked: {
                if (root.stream && root.stream.streaming) {
                    root.stopStream()
                } else {
                    root.startStream()
                }
            }
        }

        Item { Layout.fillWidth: true }
    }

    // -- chart --------------------------------------------------------------

    Rectangle {
        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        radius: Style.radius
        color: Style.contentBackground
        border.width: 1
        border.color: Style.separator
        clip: true

        Canvas {
            id: chart
            anchors.fill: parent
            anchors.margins: 1
            visible: !root.terminalMode

            onPaint: {
                const ctx = getContext("2d")
                ctx.reset()

                const w = width
                const h = height
                if (w <= 1 || h <= 1) {
                    return
                }

                const candles = root.candleData
                const lastPrice = root.stream ? root.stream.lastPrice : 0
                const emaSeriesData = root.stream ? root.stream.emaSeries : null

                // Margins leave room for the price axis on the right, the
                // time labels at the bottom, and the live-price overlay at
                // the top-left.
                const padLeft = 10
                const padRight = 74
                const padTop = 64
                const padBottom = 26
                const plotWidth = Math.max(1, w - padLeft - padRight)
                const plotHeight = Math.max(1, h - padTop - padBottom)
                const gridColor = Style.dark ? "#2C2C2E" : "#E8E8EA"
                const axisColor = Style.secondaryText

                ctx.font = "11px 'Noto Sans'"
                ctx.textAlign = "right"
                ctx.textBaseline = "middle"

                if (candles.length === 0) {
                    return
                }

                // 1. Price range, padded so the newest wick never touches the
                //    card edge. The last price participates even before its
                //    candle closes.
                let lo = Infinity
                let hi = -Infinity
                for (let i = 0; i < candles.length; ++i) {
                    const candle = candles[i]
                    if (candle.l < lo) {
                        lo = candle.l
                    }
                    if (candle.h > hi) {
                        hi = candle.h
                    }
                }
                if (lastPrice > 0) {
                    lo = Math.min(lo, lastPrice)
                    hi = Math.max(hi, lastPrice)
                }
                // EMA curves may sit outside the candle range in a strong
                // trend; include them so no line is clipped.
                if (emaSeriesData) {
                    for (let k = 0; k < root.emaPeriods.length; ++k) {
                        const values = emaSeriesData[String(root.emaPeriods[k])]
                        if (!values) {
                            continue
                        }
                        for (let i = 0; i < values.length; ++i) {
                            const value = values[i]
                            if (isFinite(value) && value > 0) {
                                lo = Math.min(lo, value)
                                hi = Math.max(hi, value)
                            }
                        }
                    }
                }
                if (!isFinite(lo) || !isFinite(hi)) {
                    return
                }
                if (hi <= lo) {
                    const epsilon = Math.max(hi * 0.0005, 0.0001)
                    lo -= epsilon
                    hi += epsilon
                }
                const padding = (hi - lo) * 0.08
                lo -= padding
                hi += padding

                function yOf(price) {
                    return padTop + (hi - price) / (hi - lo) * plotHeight
                }

                // 2. Horizontal grid and price labels.
                const rows = 4
                for (let row = 0; row <= rows; ++row) {
                    const price = lo + (hi - lo) * row / rows
                    const y = yOf(price)
                    ctx.strokeStyle = gridColor
                    ctx.lineWidth = 1
                    ctx.beginPath()
                    ctx.moveTo(padLeft, y)
                    ctx.lineTo(w - padRight, y)
                    ctx.stroke()

                    ctx.fillStyle = axisColor
                    ctx.fillText(root.fmtPrice(price), w - 8, y)
                }

                // 3. Candles. Index-based x keeps the chart readable while the
                //    stream is still filling its first few bars.
                const slot = plotWidth / Math.max(1, candles.length)
                const bodyWidth = Math.max(2, Math.min(14, slot * 0.62))
                for (let i = 0; i < candles.length; ++i) {
                    const candle = candles[i]
                    const x = padLeft + (i + 0.5) * slot
                    const up = candle.c >= candle.o
                    const color = up ? Style.upColor : Style.downColor

                    // The forming candle is translucent so the newest bar is
                    // visually distinguishable from closed history.
                    ctx.globalAlpha = candle.closed ? 1.0 : 0.72
                    ctx.strokeStyle = color
                    ctx.lineWidth = 1
                    ctx.beginPath()
                    ctx.moveTo(x, yOf(candle.h))
                    ctx.lineTo(x, yOf(candle.l))
                    ctx.stroke()

                    const openY = yOf(candle.o)
                    const closeY = yOf(candle.c)
                    const top = Math.min(openY, closeY)
                    const bodyHeight = Math.max(1, Math.abs(closeY - openY))
                    ctx.fillStyle = color
                    ctx.fillRect(x - bodyWidth / 2, top, bodyWidth, bodyHeight)
                }
                ctx.globalAlpha = 1.0

                // 3b. EMA polylines. Each series is index-aligned with the
                //     candles; NaN marks the region before its seed, where the
                //     path is broken rather than drawn from zero.
                if (emaSeriesData) {
                    for (let k = 0; k < root.emaPeriods.length; ++k) {
                        const values = emaSeriesData[String(root.emaPeriods[k])]
                        if (!values || values.length !== candles.length) {
                            continue
                        }
                        ctx.strokeStyle = root.emaColors[k]
                        ctx.lineWidth = 1.2
                        ctx.beginPath()
                        let drawing = false
                        for (let i = 0; i < candles.length; ++i) {
                            const value = values[i]
                            if (!isFinite(value) || value <= 0) {
                                drawing = false
                                continue
                            }
                            const x = padLeft + (i + 0.5) * slot
                            const y = yOf(value)
                            if (drawing) {
                                ctx.lineTo(x, y)
                            } else {
                                ctx.moveTo(x, y)
                                drawing = true
                            }
                        }
                        ctx.stroke()
                    }
                }

                // 4. Last price marker. The filled tag covers the grid label
                //    at the same height, so the two never overprint.
                if (lastPrice > 0) {
                    const y = yOf(lastPrice)
                    ctx.strokeStyle = Style.accent
                    ctx.lineWidth = 1
                    ctx.beginPath()
                    ctx.moveTo(padLeft, y)
                    ctx.lineTo(w - padRight, y)
                    ctx.stroke()

                    ctx.fillStyle = Style.accent
                    ctx.fillRect(w - padRight + 2, y - 8, padRight - 10, 16)
                    ctx.fillStyle = "white"
                    ctx.textAlign = "left"
                    ctx.textBaseline = "middle"
                    ctx.fillText(root.fmtPrice(lastPrice), w - padRight + 6, y)
                }

                // 5. Time labels: first and newest bucket.
                ctx.fillStyle = axisColor
                ctx.textBaseline = "top"
                ctx.textAlign = "left"
                ctx.fillText(Format.time(candles[0].t), padLeft,
                             h - padBottom + 6)
                ctx.textAlign = "right"
                ctx.fillText(Format.time(candles[candles.length - 1].t),
                             w - padRight, h - padBottom + 6)
            }

            onWidthChanged: requestPaint()
            onHeightChanged: requestPaint()
            onVisibleChanged: {
                if (visible) {
                    requestPaint()
                }
            }
        }

        // Live price overlay. Keeping it inside the card is what lets the
        // toolbar fit the minimum window width.
        Column {
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.margins: 12
            spacing: 0
            visible: !root.terminalMode

            SelectableText {
                text: root.fmtPrice(root.stream ? root.stream.lastPrice : 0)
                color: (root.stream && root.stream.changePct < 0)
                       ? Style.downColor : Style.upColor
                font.pixelSize: Style.fontSizeDisplay
                font.bold: true
            }

            Row {
                spacing: Style.gap

                SelectableText {
                    text: qsTr("bid %1").arg(root.fmtPrice(root.stream ? root.stream.bid : 0))
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: qsTr("ask %1").arg(root.fmtPrice(root.stream ? root.stream.ask : 0))
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.stream ? Format.percent(root.stream.changePct)
                                      : Format.dash
                    color: (root.stream && root.stream.changePct < 0)
                           ? Style.downColor : Style.upColor
                    font.pixelSize: Style.fontSizeSmall
                }
                // The same derived state as the header pill: the old
                // LIVE/WAITING pair called a deliberate Stop and a dead feed
                // by one name, so a normal idle page looked like a fault.
                SelectableText {
                    text: "● " + root.feedLabel
                    color: {
                        if ("live" === root.feedState) {
                            return Style.success
                        }
                        if ("failed" === root.feedState) {
                            return Style.danger
                        }
                        if ("stale" === root.feedState) {
                            return Style.warning
                        }
                        if ("warming" === root.feedState) {
                            return Style.accentText
                        }
                        return Style.secondaryText
                    }
                    font.pixelSize: Style.fontSizeSmall
                }
            }

            // EMA strip: 1-minute kline EMAs, same periods as the gold data
            // feed (DATA IPC v1). Values update once per closed minute.
            Row {
                spacing: Style.gap
                Repeater {
                    model: root.emaPeriods

                    SelectableText {
                        required property int modelData
                        required property int index
                        text: "EMA" + modelData + " " + root.emaText(modelData)
                        color: root.emaColors[index]
                        font.pixelSize: Style.fontSizeSmall
                    }
                }
            }
        }

        // Failure covers the chart: the candles under an error describe a
        // feed that is no longer trusted, and the prices must not be read as
        // live. Other states draw no candles yet, so they need no backdrop;
        // leaving the warming chart and the live price visible is more useful
        // than hiding the first ticks behind a full-card overlay.
        Rectangle {
            anchors.fill: parent
            visible: !root.terminalMode
                     && "error" === root.overlayState
                     && root.candleCount > 0
            color: Style.contentBackground
            opacity: 0.94
        }

        StateView {
            anchors.fill: parent
            visible: !root.terminalMode && "ready" !== root.overlayState
            state: root.overlayState
            title: root.overlayTitle
            message: root.overlayMessage
            actionText: "failed" === root.feedState ? qsTr("Retry") : ""
            onActionTriggered: root.refreshStream()
        }

        // -- discreet terminal mode ----------------------------------------
        Item {
            anchors.fill: parent
            anchors.topMargin: 40
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            anchors.bottomMargin: 10
            visible: root.terminalMode

            SelectableText {
                id: terminalHeader
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                text: root.padRight("TIME", 9)
                      + root.padRight("SYMBOL", 13)
                      + root.padRight("LAST", 12)
                      + root.padRight("CHG%", 9)
                      + root.padRight("BID", 15)
                      + "ASK"
                color: Style.tertiaryText
                font.family: "monospace"
                font.pixelSize: Style.fontSizeSmall
            }

            ListView {
                id: terminalList
                anchors.top: terminalHeader.bottom
                anchors.topMargin: 6
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 44
                clip: true
                spacing: 2
                model: tickerLog

                delegate: SelectableText {
                    width: terminalList.width
                    text: model.line
                    color: model.up ? Style.upColor : Style.downColor
                    font.family: "monospace"
                    font.pixelSize: Style.fontSizeBody
                }
            }

            MacButton {
                anchors.bottom: parent.bottom
                anchors.right: parent.right
                text: qsTr("Show chart")
                onClicked: root.terminalMode = false
            }
        }

        // The one control that puts the page into the discreet mode. It stays
        // above the terminal list so it is reachable in both views.
        MacSwitch {
            id: modeSwitch
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 10
            text: qsTr("Terminal")
            checked: root.terminalMode
            onToggled: root.terminalMode = checked
        }
    }

    // -- footer -------------------------------------------------------------

    RowLayout {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.pad
        spacing: Style.gap

        SelectableText {
            text: qsTr("Samples %1").arg(root.stream ? root.stream.sampleCount : 0)
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
        }
        SelectableText {
            text: qsTr("Candles %1").arg(root.candleCount)
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
        }
        SelectableText {
            text: qsTr("Period %1s").arg(root.stream ? root.stream.candlePeriodSec : 10)
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
        }
        SelectableText {
            text: qsTr("Last %1").arg(root.lastSampleText)
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
        }

        StaleBadge {
            visible: root.stream && root.stream.streaming && root.stream.stale
        }

        // The error lives in the chart's StateView now: a full-width, wrapped
        // message with a Retry, instead of an 11 px right-aligned string that
        // was clipped before its first words on the minimum window.
        Item { Layout.fillWidth: true }

        MacSwitch {
            text: qsTr("Raw")
            checked: root.showRaw
            onToggled: root.showRaw = checked
        }

        // The requested bottom switch. The header switch does the same job;
        // this one stays at the bottom of the page for a quick toggle.
        MacButton {
            text: root.terminalMode ? qsTr("Chart") : qsTr("Terminal")
            onClicked: root.terminalMode = !root.terminalMode
        }
    }

    // -- optional raw ticker dump, kept for debugging -----------------------

    Rectangle {
        visible: root.showRaw
        Layout.preferredHeight: root.showRaw ? 140 : 0
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.pad
        color: Style.controlBackground
        radius: Style.radiusSmall
        border.width: 1
        border.color: Style.separator
        clip: true

        Flickable {
            anchors.fill: parent
            anchors.margins: 8
            contentWidth: rawText.implicitWidth
            contentHeight: rawText.implicitHeight
            clip: true

            SelectableText {
                id: rawText
                text: root.stream ? JSON.stringify(root.stream.rawTicker, null, 2) : ""
                color: Style.text
                font.family: "monospace"
                font.pixelSize: Style.fontSizeSmall
            }
        }
    }

    // -- lifecycle ----------------------------------------------------------

    Component.onCompleted: root.maybeAutoStart()

    onVisibleChanged: {
        if (root.visible) {
            root.maybeAutoStart()
        } else if (root.stream && root.stream.streaming) {
            // Leaving the page is not a user "Stop": coming back resumes and
            // keeps the collected candles.
            root.stream.stop()
        }
    }

    Connections {
        target: root.controller
        function onConnectionStateChanged() { root.maybeAutoStart() }
        function onStatusChanged() { root.maybeAutoStart() }
        function onPollingEnabledChanged() {
            if (!root.controller) {
                return
            }
            if (root.controller.pollingEnabled) {
                root.maybeAutoStart()
            } else if (root.stream) {
                root.stream.stop()
            }
        }
    }

    Connections {
        target: root.stream
        function onCandlesChanged() { chart.requestPaint() }
        function onEmaSeriesChanged() { chart.requestPaint() }
        function onTickerChanged() {
            chart.requestPaint()
            // Terminal mode keeps a rolling log; the chart does not need it,
            // but appending in both modes keeps the switch instant.
            root.appendTickerLine()
        }
        function onStreamingChanged() { chart.requestPaint() }
        function onStaleChanged() { chart.requestPaint() }

        function onSymbolChanged() {
            // A resume re-emits symbolChanged for the same instrument; only a
            // real symbol or market change should wipe the log.
            if (root.stream
                && (root.stream.symbol !== root.loggedSymbol
                    || root.stream.marketType !== root.loggedMarket)) {
                tickerLog.clear()
                root.loggedSymbol = root.stream.symbol
                root.loggedMarket = root.stream.marketType
            }
        }
    }

    Connections {
        target: Style
        function onDarkChanged() { chart.requestPaint() }
    }
}