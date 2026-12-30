import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Latest strategy signal per source, with the aggregator consensus pinned
/// above the board.
///
/// The engine keeps one entry per strategy forever, so "no rows" and "stale
/// rows" must never look the same: this page combines the controller's
/// connection state, per-kind freshness timestamp and last error to tell
/// loading, empty, failed and disconnected apart, dims the list when the board
/// is unreachable and shows the consensus object that used to be discarded.
ColumnLayout {
    id: root

    property var controller

    spacing: 0

    /// A signal older than two minutes is no longer safe to act on; the same
    /// threshold applies to the consensus card and every SignalCard.
    readonly property int staleAfterMs: 120000

    /// One clock for the page-level consensus card. The cards run their own
    /// timers so a list-only change does not restart this one.
    property double nowMs: Date.now()

    readonly property int signalCount: root.controller
                                       ? root.controller.signalsModel.count : 0

    readonly property var aggregate: root.controller
                                     ? root.controller.signalAggregate : ({})
    /// SignalBoard always emits `ts_ms` with a published aggregate; the
    /// controller hands over an empty map for the `aggregate: null` case.
    ///
    /// The row count is part of the test because reconnecting clears the
    /// controller's aggregate without emitting a change: requiring a
    /// current-session row hides the previous engine's consensus until the new
    /// board publishes one (a consensus cannot exist without a strategy row).
    readonly property bool hasConsensus: root.signalCount > 0
                                         && root.aggregate
                                         && undefined !== root.aggregate.ts_ms

    readonly property double consensusTsMs: {
        if (!root.hasConsensus) {
            return 0
        }
        const value = Number(root.aggregate.ts_ms)
        return Format.has(value) && value > 0 ? value : 0
    }
    readonly property double consensusAgeMs: root.consensusTsMs > 0
                                             ? Math.max(0, root.nowMs - root.consensusTsMs)
                                             : -1
    readonly property bool consensusStale: root.consensusAgeMs > root.staleAfterMs

    readonly property real consensusConfidence: root.hasConsensus
                                                && undefined !== root.aggregate.confidence
                                                ? Number(root.aggregate.confidence)
                                                : NaN
    readonly property real consensusThreshold: root.hasConsensus
                                               && undefined !== root.aggregate.threshold
                                               ? Number(root.aggregate.threshold)
                                               : NaN
    /// Direction is lowercase on the wire; the tone names the colour through
    /// Style so the red-up/green-down convention stays centralised.
    readonly property string consensusDirection: {
        if (!root.hasConsensus) {
            return ""
        }
        const type = String(root.aggregate.type || "").toLowerCase()
        return type.length > 0 ? type.toUpperCase() : ""
    }
    readonly property string consensusTone: {
        const type = root.hasConsensus
                     ? String(root.aggregate.type || "").toLowerCase() : ""
        if ("buy" === type) {
            return "up"
        }
        if ("sell" === type) {
            return "down"
        }
        return "neutral"
    }
    /// The aggregator only publishes above its configured threshold, so this
    /// verdict is usually "meets threshold"; it still renders honestly if the
    /// threshold was raised after the aggregate was published.
    readonly property string consensusVerdict: {
        if (!Format.has(root.consensusConfidence)
                || !Format.has(root.consensusThreshold)) {
            return ""
        }
        return root.consensusConfidence >= root.consensusThreshold
               ? qsTr("meets threshold") : qsTr("below threshold")
    }
    readonly property string consensusVerdictTone: "below threshold" === root.consensusVerdict
                                                   ? "warning" : "success"

    readonly property bool connected: root.controller
                                      && root.controller.connectionState === EngineController.Ready
    readonly property bool connecting: root.controller
                                       && root.controller.connectionState === EngineController.Connecting
    /// Age of the signals poll itself, used to decide whether `lastError`
    /// actually concerns this page. The controller retains the newest
    /// outstanding error across every poll kind, so a failing account poll must
    /// not label a healthy, ten-second-old signal board as failed.
    readonly property double signalsAgeMs: root.controller
                                           && root.controller.lastSignalsMs > 0
                                           ? Math.max(0, root.nowMs
                                                      - root.controller.lastSignalsMs)
                                           : -1
    readonly property bool signalsPollStale: root.signalsAgeMs > 30000

    /// Disconnected or a failed signals poll while rows are still on screen:
    /// keep the last snapshot visible but say exactly how old it is.
    readonly property string staleNote: {
        if (!root.controller || root.signalCount <= 0) {
            return ""
        }
        if (root.connecting) {
            return qsTr("Reconnecting — showing signals last updated %1")
                    .arg(Format.time(root.controller.lastSignalsMs))
        }
        if (!root.connected) {
            return qsTr("Disconnected — showing signals last updated %1")
                    .arg(Format.time(root.controller.lastSignalsMs))
        }
        if (root.controller.lastError.length > 0 && root.signalsPollStale) {
            return qsTr("Last refresh failed — showing signals last updated %1")
                    .arg(Format.time(root.controller.lastSignalsMs))
        }
        return ""
    }

    /// "No rows" only means "empty" once a fetch has succeeded; loading,
    /// failure and disconnection each need their own state.
    readonly property string dataState: {
        if (!root.controller) {
            return "loading"
        }
        if (root.signalCount > 0) {
            return "ready"
        }
        if (root.connecting) {
            return "loading"
        }
        if (!root.connected) {
            return "error"
        }
        if (root.controller.lastSignalsMs <= 0) {
            return root.controller.lastError.length > 0 ? "error" : "loading"
        }
        if (root.controller.lastError.length > 0 && root.signalsPollStale) {
            return "error"
        }
        return "empty"
    }

    PageHeader {
        Layout.fillWidth: true
        title: qsTr("Signals")
        subtitle: root.controller
                  ? qsTr("%1 sources · consensus %2 · updated %3")
                        .arg(root.signalCount)
                        .arg(root.hasConsensus ? root.consensusDirection
                                               : qsTr("none"))
                        .arg(Format.time(root.controller.lastSignalsMs))
                  : qsTr("No engine attached")
        badges: root.controller
                ? [ { text: root.controller.mode.toUpperCase(),
                      tone: root.controller.mode } ]
                : []

        FreshnessLabel {
            lastUpdatedMs: root.controller
                           ? root.controller.lastSignalsMs : 0
            // Signals poll every 10 s; warn only after three missed polls so a
            // single slow reply is not reported as a dead socket.
            warningAfterMs: 30000
            prefix: qsTr("signals")
        }

        MacButton {
            text: qsTr("Refresh")
            // Polling a disconnected controller is a no-op; a dead button that
            // silently does nothing is the exact defect this page replaces.
            enabled: root.connected
            onClicked: if (root.controller) root.controller.refreshAll()
        }
    }

    // -- Aggregator consensus ---------------------------------------------
    //
    // The consensus is the page's single most actionable row, so it is pinned
    // above the scrolling list rather than competing with per-source cards.
    // It gets an accent tint instead of the card surface to read as a summary,
    // not as another strategy signal.
    Rectangle {
        id: consensusCard

        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.gap
        visible: root.hasConsensus
        implicitHeight: consensusColumn.implicitHeight + 2 * Style.pad
        radius: Style.radius
        color: Qt.rgba(Style.accent.r, Style.accent.g, Style.accent.b,
                       Style.dark ? 0.12 : 0.07)
        border.width: 1
        border.color: Qt.rgba(Style.accent.r, Style.accent.g, Style.accent.b, 0.45)

        ColumnLayout {
            id: consensusColumn

            anchors.fill: parent
            anchors.margins: Style.pad
            spacing: Style.gapSmall

            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gapSmall

                SelectableText {
                    text: qsTr("Aggregator consensus")
                    color: Style.text
                    font.pixelSize: Style.sectionTitleSize
                    font.weight: Font.DemiBold
                }

                StatusPill {
                    visible: root.consensusDirection.length > 0
                    text: root.consensusDirection
                    tone: root.consensusTone
                    compact: true
                }

                SelectableText {
                    text: root.aggregate && root.aggregate.symbol
                          ? String(root.aggregate.symbol) : ""
                    color: Style.text
                    font.pixelSize: Style.fontSizeSmall
                    font.family: Style.monoFamily
                    Layout.maximumWidth: consensusCard.width * 0.35
                }

                StatusPill {
                    visible: !!(root.aggregate && root.aggregate.market_type)
                    text: root.aggregate && root.aggregate.market_type
                          ? String(root.aggregate.market_type).toUpperCase() : ""
                    tone: "neutral"
                    compact: true
                }

                Item { Layout.fillWidth: true }

                StaleBadge { visible: root.consensusStale }

                SelectableText {
                    visible: root.consensusTsMs > 0
                    text: "now" === Format.age(root.consensusAgeMs)
                          ? qsTr("updated just now")
                          : qsTr("updated %1 ago").arg(
                                Format.age(root.consensusAgeMs))
                    color: root.consensusStale ? Style.warning : Style.tertiaryText
                    font.pixelSize: Style.fontSizeCaption
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gap

                RowLayout {
                    spacing: 4

                    SelectableText {
                        text: qsTr("confidence")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeCaption
                    }
                    SelectableText {
                        text: Format.fixed(root.consensusConfidence, 2)
                        color: Style.text
                        font.pixelSize: Style.fontSizeBody
                        font.family: Style.monoFamily
                    }
                }

                // The threshold is optional on the wire; hide the pair rather
                // than printing a dash next to a label.
                RowLayout {
                    spacing: 4

                    visible: Format.has(root.consensusThreshold)
                    SelectableText {
                        text: qsTr("threshold")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeCaption
                    }
                    SelectableText {
                        text: Format.fixed(root.consensusThreshold, 2)
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeBody
                        font.family: Style.monoFamily
                    }
                }

                StatusPill {
                    visible: root.consensusVerdict.length > 0
                    text: root.consensusVerdict
                    tone: root.consensusVerdictTone
                    compact: true
                }

                Item { Layout.fillWidth: true }

                RowLayout {
                    spacing: 4

                    SelectableText {
                        text: qsTr("price")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeCaption
                    }
                    SelectableText {
                        text: Format.price(root.aggregate
                                           && undefined !== root.aggregate.price
                                           ? Number(root.aggregate.price) : NaN)
                        color: Style.text
                        font.pixelSize: Style.fontSizeBody
                        font.family: Style.monoFamily
                    }
                }
            }

            SelectableText {
                Layout.fillWidth: true
                visible: text.length > 0
                text: root.aggregate && root.aggregate.reason
                      ? String(root.aggregate.reason) : ""
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }

            SelectableText {
                Layout.fillWidth: true
                visible: text.length > 0
                text: root.aggregate && root.aggregate.ts_str
                      ? String(root.aggregate.ts_str) : ""
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeCaption
                clip: true
            }
        }
    }

    // Quiet line for engines that never publish an aggregate (threshold not
    // reached since start, or aggregator disabled). It must not look like a
    // card with missing content.
    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.gap
        visible: !root.hasConsensus
        spacing: Style.gapSmall

        SelectableText {
            text: qsTr("Aggregator consensus")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
            font.weight: Font.DemiBold
        }

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("consensus not published yet")
            color: Style.tertiaryText
            font.pixelSize: Style.fontSizeSmall
            clip: true
        }
    }

    // Stale banner: rows stay readable but are explicitly dated to the last
    // successful signals reply, which is the operator's only cue that the
    // socket dropped while the rest of the window still looks connected.
    Rectangle {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.gapSmall
        visible: root.staleNote.length > 0
        implicitHeight: staleRow.implicitHeight + 2 * Style.gapSmall
        radius: Style.radiusSmall
        color: Style.warningSurface
        border.width: 1
        border.color: Qt.rgba(Style.warning.r, Style.warning.g,
                              Style.warning.b, 0.45)

        RowLayout {
            id: staleRow

            anchors.fill: parent
            anchors.leftMargin: Style.gap
            anchors.rightMargin: Style.gap
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                text: root.staleNote
                color: Style.warning
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }
        }
    }

    Item {
        id: listArea

        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.bottomMargin: Style.pad

        ListView {
            id: list

            anchors.fill: parent
            spacing: 8
            clip: true
            model: root.controller ? root.controller.signalsModel : null
            // Dim, do not hide: the rows are still the operator's last known
            // picture, but they must not read as live while disconnected.
            opacity: root.staleNote.length > 0 ? 0.55 : 1.0

            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

            delegate: SignalCard {
                // The view's width already excludes the overlay scrollbar.
                width: ListView.view ? ListView.view.width : 0
                source: model.source === undefined ? "" : model.source
                signalType: model.type === undefined ? "" : model.type
                confidence: model.confidence === undefined
                            ? NaN : Number(model.confidence)
                price: model.price === undefined ? NaN : Number(model.price)
                reason: model.reason === undefined ? "" : model.reason
                symbol: model.symbol === undefined ? "" : model.symbol
                marketType: model.market_type === undefined
                            ? "" : model.market_type
                publishedAtMs: model.ts_ms === undefined
                               ? 0 : Number(model.ts_ms)
                publishedAt: model.ts_str === undefined ? "" : model.ts_str
            }
        }

        StateView {
            anchors.fill: parent
            state: root.dataState
            title: {
                if ("loading" === root.dataState) {
                    return qsTr("Loading signals…")
                }
                if ("error" === root.dataState) {
                    return root.connected ? qsTr("Signals are unavailable")
                                          : qsTr("Disconnected")
                }
                return qsTr("No signals published yet")
            }
            message: {
                if ("loading" === root.dataState) {
                    return root.connecting
                           ? qsTr("Connecting to the engine…")
                           : qsTr("Waiting for the first signals reply.")
                }
                if ("error" === root.dataState) {
                    if (!root.connected) {
                        return root.controller
                                && root.controller.lastError.length > 0
                               ? root.controller.lastError
                               : qsTr("The control socket is disconnected, so "
                                      + "the signal board cannot be read.")
                    }
                    return root.controller.lastError.length > 0
                           ? root.controller.lastError
                           : qsTr("The last get_signals request failed.")
                }
                return qsTr("Strategies publish to the board when their "
                            + "conditions fire, even while trading is off.")
            }
            // Retry only when the socket is up; a disconnected controller has
            // nothing to poll, and a dead button is worse than none.
            actionText: "error" === root.dataState && root.connected
                        ? qsTr("Retry") : ""
            onActionTriggered: if (root.controller) root.controller.refreshAll()
        }
    }

    Timer {
        interval: 1000
        repeat: true
        running: true
        onTriggered: root.nowMs = Date.now()
    }
}
