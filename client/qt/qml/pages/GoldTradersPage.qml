import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Gold Traders — read-only view of the engine's XAUUSD strategy instances
/// and of the L7 dynamic-stop supervisor that protects their CFD positions.
///
/// The page answers "which gold traders exist, which one is selected, is the
/// supervisor actually protecting anything, and is anything attached to the
/// data feed". v1 has no write surface: it never calls set_strategy_param,
/// set_strategy_trading or any order method. Editing is deferred to the Gold
/// Trader Center.
///
/// The layout is a single-column Flickable rather than master/detail: at the
/// 860 px window floor the page is ~651 px wide, which cannot host two
/// readable columns, and a nested ListView inside this Flickable would fight
/// the outer scroll. The instance count is single-digit, so a Repeater is
/// enough.
Flickable {
    id: root

    property var controller
    property var dataServer

    readonly property var selected: root.controller ? root.controller.selectedStrategy : ({})
    readonly property bool hasSelection: !!root.selected && root.selected.id !== undefined
    readonly property var risk: root.controller ? root.controller.riskModel : null
    readonly property var paramsModel: root.controller ? root.controller.strategyParamsModel : null
    readonly property int goldCount: root.controller ? root.controller.goldStrategies.count : 0
    readonly property int totalCount: root.controller ? root.controller.strategiesModel.count : 0
    readonly property int hiddenCount: Math.max(0, root.totalCount - root.goldCount)
    readonly property var consumers: root.dataServer ? root.dataServer.clients : []

    /// get_gold_trader payload. It is deliberately not cleared on disconnect:
    /// the card keeps the last snapshot on screen, but every state below
    /// classifies a disconnected engine as failed/unavailable rather than
    /// armed, so a dropped socket can never present as live protection.
    readonly property var gold: root.controller ? root.controller.goldTrader : ({})
    readonly property var goldConfig: root.gold && root.gold.config ? root.gold.config : ({})
    readonly property var goldPositions:
        root.gold && root.gold.tracked_positions ? root.gold.tracked_positions : []
    readonly property double goldLastMs: root.controller ? root.controller.lastGoldMs : 0

    /// Operator-recorded manual hedges (list_hedge_orders). Empty until the
    /// first reply; the engine never manages these positions.
    readonly property var hedgeOrders:
        root.controller ? root.controller.hedgeOrders : []

    Component.onCompleted: if (root.controller) root.controller.fetchHedgeOrders()
    onControllerChanged: if (root.controller) root.controller.fetchHedgeOrders()

    /// True whenever the REST polls may have stopped answering. Connecting is
    /// treated like disconnected: the page has nothing fresh to guarantee yet.
    readonly property bool offline: !root.controller
                                    || root.controller.connectionState !== EngineController.Ready

    /// Four honest supervisor states, because an `armed` boolean cannot tell
    /// "protecting a position now" from "this was the state minutes ago":
    /// 1. unknown  — no get_gold_trader reply yet (startup, still arming);
    /// 2. armed    — the engine answered and the supervisor is running;
    /// 3. disabled — the supervisor is off by configuration; `reason` says why;
    /// 4. failed   — the socket dropped, or enabled but never armed.
    readonly property string supervisorState: {
        if (!root.controller || root.goldLastMs <= 0) {
            return "unknown"
        }
        if (root.offline) {
            return "failed"
        }
        if (root.gold && root.gold.enabled === false) {
            return "disabled"
        }
        if (root.gold && root.gold.armed === true) {
            return "armed"
        }
        return "failed"
    }

    readonly property string supervisorLabel: {
        if ("armed" === root.supervisorState) {
            return qsTr("Armed")
        }
        if ("disabled" === root.supervisorState) {
            return qsTr("Disabled")
        }
        if ("failed" === root.supervisorState) {
            return root.offline ? qsTr("Unavailable") : qsTr("Failed")
        }
        return qsTr("Waiting")
    }

    readonly property string supervisorTone: {
        if ("armed" === root.supervisorState) {
            return "success"
        }
        if ("failed" === root.supervisorState) {
            return "danger"
        }
        if ("disabled" === root.supervisorState) {
            return "warning"
        }
        return "neutral"
    }

    /// The engine's own explanation when it has one; otherwise a sentence that
    /// names the state instead of leaving a bare badge.
    readonly property string supervisorReason: {
        if ("armed" === root.supervisorState) {
            return ""
        }
        // A dropped socket outranks the last snapshot's reason: the stored
        // text would explain a state the engine is no longer in.
        if ("failed" === root.supervisorState && root.offline) {
            return qsTr("The control socket is disconnected — this is the last known state.")
        }
        if (root.gold && root.gold.reason
                && String(root.gold.reason).length > 0) {
            return String(root.gold.reason)
        }
        if ("unknown" === root.supervisorState) {
            return qsTr("Waiting for the first gold-trader status reply.")
        }
        return qsTr("The supervisor is enabled but not armed.")
    }

    /// Positions whose effective_stop is 0 or absent. The supervisor serialises
    /// "no stop" as 0.0, which is not a price and must never be printed as one.
    readonly property int positionsWithoutStop: {
        let count = 0
        for (let i = 0; i < root.goldPositions.length; ++i) {
            if (!root.hasStop(root.goldPositions[i].effective_stop)) {
                ++count
            }
        }
        return count
    }

    /// True only for a real, positive stop price. 0 means "no stop exists",
    /// not "stop at zero".
    function hasStop(value) {
        return value !== undefined && value !== null && isFinite(Number(value))
               && Number(value) > 0
    }

    /// pulse::ErrorCode values that can appear as a haltReason. The constants
    /// are duplicated here on purpose: the client never links engine code.
    function haltReasonLabel(code) {
        switch (code) {
        case 0:
            return qsTr("None")
        case 3001:
            return qsTr("Drawdown limit")
        case 3004:
            return qsTr("Stop loss")
        case 3005:
            return qsTr("Take profit")
        case 3007:
            return qsTr("Manual halt")
        case 3008:
            return qsTr("Inactive market")
        default:
            return qsTr("Code %1").arg(code)
        }
    }

    /// Engine parameter names are protocol identifiers, not UI text: display
    /// labels live here and an unknown key falls back to the raw name.
    function paramLabel(key) {
        switch (key) {
        case "order_quantity":
            return qsTr("Order quantity")
        case "min_confidence":
            return qsTr("Min confidence")
        case "ema_fast_period":
            return qsTr("EMA fast period")
        case "ema_slow_period":
            return qsTr("EMA slow period")
        case "bb_period":
            return qsTr("Bollinger period")
        case "bb_std_dev":
            return qsTr("Bollinger std dev")
        case "ob_imbalance_threshold":
            return qsTr("Order-book imbalance")
        case "ob_depth":
            return qsTr("Order-book depth")
        case "supertrend_period":
            return qsTr("Supertrend period")
        case "supertrend_multiplier":
            return qsTr("Supertrend multiplier")
        case "cooldown_seconds":
            return qsTr("Cooldown (s)")
        case "stop_loss_pct":
            return qsTr("Stop loss (%)")
        case "take_profit_pct":
            return qsTr("Take profit (%)")
        case "auto_trade":
            return qsTr("Auto trade")
        default:
            return key
        }
    }

    /// The risk model reports drawdowns as fractions of equity (0.05 = 5%).
    /// Format.percent expects an already-percentage value, so scale first and
    /// keep the value unsigned (a drawdown is a size, not a direction).
    function fmtPct(value) {
        if (value === undefined || value === null || !isFinite(value)) {
            return Format.dash
        }
        return Format.fixed(Number(value) * 100, 2) + "%"
    }

    /// USD amounts carry the unit because the same page also shows prices
    /// (per ounce) and periods, which are unitless in the threshold grid.
    function fmtUsd(value) {
        return Format.has(value) ? Format.money(value) + " USD" : Format.dash
    }

    function fmtSignedUsd(value) {
        return Format.has(value) ? Format.signed(value) + " USD" : Format.dash
    }

    function yesNo(value) {
        return value ? qsTr("Yes") : qsTr("No")
    }

    contentWidth: width
    contentHeight: page.implicitHeight + Style.pad
    clip: true

    ColumnLayout {
        id: page

        x: 0
        y: 0
        width: root.width
        spacing: Style.gap

        PageHeader {
            Layout.fillWidth: true
            title: qsTr("Gold Traders")
            subtitle: qsTr("%1 of %2 strategies · %3 managed position(s)")
                      .arg(Format.qty(root.goldCount))
                      .arg(Format.qty(root.totalCount))
                      .arg(Format.qty(root.goldPositions.length))
            // The mode is only authoritative once get_status has answered;
            // before that the controller holds the UI preference, which can
            // disagree with the engine during a paper/live switch.
            badges: root.controller && root.controller.lastStatusMs > 0
                    && root.controller.mode.length > 0
                    ? [ { text: root.controller.mode.toUpperCase(),
                          tone: root.controller.mode } ]
                    : []

            FreshnessLabel {
                lastUpdatedMs: root.goldLastMs
                prefix: qsTr("gold status")
            }

            MacButton {
                text: qsTr("Refresh")
                onClicked: if (root.controller) root.controller.refreshAll()
            }
        }

        /// Page-level stale banner. It sits outside the dimmed body so the
        /// reason for the dimming stays readable while the values do not.
        Rectangle {
            Layout.fillWidth: true
            Layout.leftMargin: Style.pad
            Layout.rightMargin: Style.pad
            visible: root.offline
            implicitHeight: staleNote.implicitHeight + 2 * Style.gapSmall
            radius: Style.radiusSmall
            color: Style.warningSurface

            SelectableText {
                id: staleNote

                anchors.fill: parent
                anchors.margins: Style.gapSmall
                text: qsTr("Showing the last known snapshot — the engine is not connected.")
                color: Style.warning
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }
        }

        ColumnLayout {
            id: body

            Layout.fillWidth: true
            Layout.leftMargin: Style.pad
            Layout.rightMargin: Style.pad
            spacing: Style.gap
            // Stale data must look stale at a glance, not only after reading
            // the supervisor badge.
            opacity: root.offline ? 0.6 : 1.0

            // -- L7 dynamic stop supervisor ----------------------------------
            //
            // The gold trader is an L7 exit supervisor, not a StrategyBase
            // instance, so it does not appear in the trader list below. This
            // card is its read-only status: the four-state supervisor badge,
            // why it is not armed when it is not, the configured USD
            // thresholds, and every XAUUSD CFD position it manages.
            Rectangle {
                id: goldCard

                Layout.fillWidth: true
                implicitHeight: goldStatusColumn.implicitHeight + 2 * Style.pad
                radius: Style.radius
                color: Style.contentBackground
                border.width: 1
                border.color: Style.separator

                ColumnLayout {
                    id: goldStatusColumn

                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gapSmall

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            text: qsTr("L7 dynamic stop")
                            color: Style.text
                            font.pixelSize: Style.sectionTitleSize
                            font.weight: Font.DemiBold
                        }

                        StatusPill {
                            text: root.supervisorLabel
                            tone: root.supervisorTone
                        }

                        SelectableText {
                            Layout.fillWidth: true
                            text: qsTr("XAUUSD CFD · USD thresholds")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }

                    // The engine's reason is free text and can be a full
                    // sentence, so it gets its own wrapped line instead of
                    // squeezing the header row.
                    SelectableText {
                        Layout.fillWidth: true
                        visible: root.supervisorReason.length > 0
                        text: root.supervisorReason
                        color: "failed" === root.supervisorState
                               ? Style.danger : Style.warning
                        font.pixelSize: Style.fontSizeSmall
                        wrapMode: TextEdit.Wrap
                    }

                    // Card-level alert: the condition the supervisor exists to
                    // prevent is a tracked position with no effective stop.
                    Rectangle {
                        Layout.fillWidth: true
                        visible: root.positionsWithoutStop > 0
                        implicitHeight: stopAlert.implicitHeight + 2 * Style.gapSmall
                        radius: Style.radiusSmall
                        color: Style.dangerSurface

                        SelectableText {
                            id: stopAlert

                            anchors.fill: parent
                            anchors.margins: Style.gapSmall
                            text: 1 === root.positionsWithoutStop
                                  ? qsTr("1 managed position has no effective stop.")
                                  : qsTr("%1 managed positions have no effective stop.")
                                        .arg(Format.qty(root.positionsWithoutStop))
                            color: Style.danger
                            font.pixelSize: Style.fontSizeSmall
                            wrapMode: TextEdit.Wrap
                        }
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        columns: 4
                        columnSpacing: Style.gap
                        rowSpacing: Style.gapSmall

                        SelectableText { text: qsTr("Hard stop"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: qsTr("Break-even after"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: qsTr("Peak give-back"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: qsTr("Give-back arms"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }

                        SelectableText {
                            text: Format.money(root.goldConfig.hard_stop_usd)
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            text: Format.money(root.goldConfig.breakeven_trigger_usd)
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            text: Format.money(root.goldConfig.peak_drawdown_usd)
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            text: Format.money(root.goldConfig.peak_trail_arm_usd)
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }

                        SelectableText { text: qsTr("SuperTrend"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: qsTr("ST buffer"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: qsTr("Contract volume"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: qsTr("Exchange stop"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }

                        SelectableText {
                            text: qsTr("%1 × %2")
                                      .arg(Format.qty(root.goldConfig.supertrend_period))
                                      .arg(Format.qty(root.goldConfig.supertrend_multiplier))
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            text: Format.money(root.goldConfig.supertrend_buffer_usd)
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            text: qsTr("%1 oz/lot").arg(Format.qty(root.goldConfig.contract_volume))
                            color: Style.text; font.pixelSize: Style.fontSize
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            text: root.goldConfig.exchange_stop ? qsTr("On") : qsTr("Off")
                            color: root.goldConfig.exchange_stop
                                   ? Style.success : Style.secondaryText
                            font.pixelSize: Style.fontSize
                        }
                    }

                    Rectangle {
                        Layout.fillWidth: true
                        implicitHeight: 1
                        color: Style.separator
                    }

                    SelectableText {
                        text: qsTr("Managed positions (%1)")
                                  .arg(Format.qty(root.goldPositions.length))
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        visible: 0 === root.goldPositions.length
                        text: qsTr("No open XAUUSD CFD position. The supervisor arms when one appears.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                        wrapMode: TextEdit.Wrap
                    }

                    Repeater {
                        model: root.goldPositions

                        delegate: ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 3

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Style.gap

                                SelectableText {
                                    Layout.fillWidth: true
                                    text: modelData.position_id === undefined
                                          ? "" : modelData.position_id
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    font.weight: Font.DemiBold
                                }
                                SelectableText {
                                    text: qsTr("%1 · %2 lots")
                                              .arg(modelData.side === undefined ? "" : modelData.side)
                                              .arg(Format.qty(modelData.quantity))
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    text: qsTr("entry %1 → %2")
                                              .arg(Format.price(modelData.entry_price))
                                              .arg(Format.price(modelData.mark_price))
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                }
                            }

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Style.gap

                                SelectableText {
                                    text: qsTr("PnL")
                                    color: Style.labelText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    text: root.fmtSignedUsd(modelData.unrealized_pnl)
                                    color: Number(modelData.unrealized_pnl) < 0
                                           ? Style.downColor : Style.upColor
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                }
                                SelectableText {
                                    text: qsTr("peak")
                                    color: Style.labelText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    text: root.fmtUsd(modelData.peak_pnl)
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                }

                                Item { Layout.fillWidth: true }

                                // A zero stop is "no stop", never a 0.00 price:
                                // the unprotected case must be visible in the
                                // warning colour, not read as a tight stop.
                                SelectableText {
                                    text: qsTr("stop")
                                    color: Style.labelText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    text: root.hasStop(modelData.effective_stop)
                                          ? Format.price(modelData.effective_stop)
                                          : qsTr("no stop")
                                    color: root.hasStop(modelData.effective_stop)
                                           ? Style.text : Style.warning
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                }
                                SelectableText {
                                    text: qsTr("exchange")
                                    color: Style.labelText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    text: root.hasStop(modelData.exchange_stop)
                                          ? Format.price(modelData.exchange_stop)
                                          : Format.dash
                                    color: root.hasStop(modelData.exchange_stop)
                                           ? Style.secondaryText : Style.warning
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                }
                            }
                        }
                    }
                }
            }

            // -- Operator manual hedge orders --------------------------------
            //
            // A hand-placed CFD hedge the engine must leave alone. Recording
            // its Gate id tags the position "hedge": every exit manager skips
            // it, close/modify refuse it, and the strategy open-side budget
            // ignores it. Nothing on this card places or cancels an order.
            Rectangle {
                id: hedgeCard

                Layout.fillWidth: true
                implicitHeight: hedgeColumn.implicitHeight + 2 * Style.pad
                radius: Style.radius
                color: Style.contentBackground
                border.width: 1
                border.color: Style.separator

                ColumnLayout {
                    id: hedgeColumn

                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gapSmall

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            text: qsTr("Manual hedge orders")
                            color: Style.text
                            font.pixelSize: Style.sectionTitleSize
                            font.weight: Font.DemiBold
                        }

                        SelectableText {
                            Layout.fillWidth: true
                            text: qsTr("XAUUSD CFD · the engine never closes or modifies them")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        text: qsTr("Paste the Gate order id, or a position id from the client (either the local Position id or the Exchange id). An unfilled order binds automatically once it fills; the strategy budget ignores the position meanwhile.")
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        wrapMode: TextEdit.Wrap
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gapSmall

                        MacTextField {
                            id: hedgeIdField

                            Layout.fillWidth: true
                            placeholderText: qsTr("Gate order id / position id")
                            onAccepted: hedgeVolumeField.forceActiveFocus()
                        }

                        MacTextField {
                            id: hedgeVolumeField

                            Layout.preferredWidth: 90
                            placeholderText: qsTr("lots")
                            inputMethodHints: Qt.ImhFormattedNumbersOnly
                            onAccepted: {
                                if (root.controller) {
                                    root.controller.addHedgeOrder(
                                        hedgeIdField.text,
                                        Number(hedgeVolumeField.text),
                                        hedgeNoteField.text)
                                }
                            }
                        }

                        MacButton {
                            text: qsTr("Add")
                            primary: true
                            enabled: hedgeIdField.text.trim().length > 0
                            onClicked: {
                                if (root.controller) {
                                    root.controller.addHedgeOrder(
                                        hedgeIdField.text,
                                        Number(hedgeVolumeField.text),
                                        hedgeNoteField.text)
                                }
                            }
                        }
                    }

                    MacTextField {
                        id: hedgeNoteField

                        Layout.fillWidth: true
                        placeholderText: qsTr("note (optional)")
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        visible: 0 === root.hedgeOrders.length
                        text: qsTr("No manual hedge recorded.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    Repeater {
                        model: root.hedgeOrders

                        delegate: RowLayout {
                            Layout.fillWidth: true
                            spacing: Style.gapSmall

                            SelectableText {
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                                color: Style.text
                                font.pixelSize: Style.fontSizeSmall
                                text: (modelData.id === undefined ? "" : modelData.id)
                                      + " · " + (modelData.kind === undefined ? "" : modelData.kind)
                                      + " · " + (modelData.status === undefined ? "" : modelData.status)
                                      + (modelData.volume !== undefined
                                         && Number(modelData.volume) > 0
                                         ? " · " + Format.qty(modelData.volume) + " lots"
                                         : "")
                            }

                            SelectableText {
                                visible: modelData.exchange_position_id !== undefined
                                         && String(modelData.exchange_position_id).length > 0
                                text: qsTr("venue %1").arg(modelData.exchange_position_id)
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                font.family: Style.monoFamily
                            }

                            // A pending record is NOT yet protected: the
                            // order has not been matched to a venue position.
                            SelectableText {
                                visible: "pending" === String(modelData.status || "")
                                text: qsTr("not bound yet — engine may still manage it")
                                color: Style.warning
                                font.pixelSize: Style.fontSizeSmall
                            }

                            MacButton {
                                text: qsTr("Remove")
                                onClicked: {
                                    if (root.controller) {
                                        root.controller.removeHedgeOrder(modelData.id)
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // -- Trader list --------------------------------------------------
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: tradersColumn.implicitHeight + 2 * Style.pad
                radius: Style.radius
                color: Style.contentBackground
                border.width: 1
                border.color: Style.separator

                ColumnLayout {
                    id: tradersColumn

                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gapSmall

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            text: qsTr("Engine XAUUSD strategies")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        Item { Layout.fillWidth: true }

                        SelectableText {
                            visible: root.hiddenCount > 0
                            text: qsTr("%1 non-gold hidden").arg(Format.qty(root.hiddenCount))
                            color: Style.tertiaryText
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            Layout.preferredWidth: 200
                            Layout.minimumWidth: 90
                            text: qsTr("Instance")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }
                        SelectableText {
                            Layout.preferredWidth: 130
                            Layout.minimumWidth: 70
                            text: qsTr("Strategy")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }
                        SelectableText {
                            Layout.preferredWidth: 80
                            Layout.minimumWidth: 50
                            text: qsTr("Symbol")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }
                        SelectableText {
                            Layout.preferredWidth: 70
                            Layout.minimumWidth: 45
                            text: qsTr("Poll")
                            color: Style.labelText
                            font.pixelSize: Style.fontSizeSmall
                        }
                        Item { Layout.fillWidth: true }
                    }

                    Repeater {
                        model: root.controller ? root.controller.goldStrategies : 0

                        delegate: Rectangle {
                            Layout.fillWidth: true
                            // ColumnLayout sizes children from implicitHeight /
                            // Layout.preferredHeight; a bare `height` is ignored.
                            Layout.preferredHeight: 44
                            radius: Style.radius
                            color: model.id === (root.controller
                                                 ? root.controller.selectedStrategyId : "")
                                   ? Style.controlBackgroundHover : "transparent"
                            border.width: 1
                            border.color: Style.separator

                            RowLayout {
                                anchors.fill: parent
                                anchors.leftMargin: 10
                                anchors.rightMargin: 10
                                spacing: Style.gap

                                SelectableText {
                                    Layout.preferredWidth: 200
                                    Layout.minimumWidth: 90
                                    text: model.id === undefined ? "" : model.id
                                    color: Style.text
                                    font.pixelSize: Style.fontSize
                                }
                                SelectableText {
                                    Layout.preferredWidth: 130
                                    Layout.minimumWidth: 70
                                    text: model.name === undefined ? "" : model.name
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    Layout.preferredWidth: 80
                                    Layout.minimumWidth: 50
                                    text: model.symbol === undefined ? "" : model.symbol
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    Layout.preferredWidth: 70
                                    Layout.minimumWidth: 45
                                    text: model.poll_interval_ms === undefined
                                          ? "" : qsTr("%1 ms").arg(Format.qty(model.poll_interval_ms))
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                    font.family: Style.monoFamily
                                }

                                Item { Layout.fillWidth: true }

                                SelectableText {
                                    visible: model.paused === true
                                    text: qsTr("paused")
                                    color: Style.warning
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    visible: model.auto_trade === true
                                    text: qsTr("auto")
                                    color: Style.accentText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                            }

                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: if (root.controller) root.controller.selectStrategy(model.id)
                            }
                        }
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        visible: 0 === root.goldCount
                        text: root.controller
                              ? qsTr("No XAUUSD strategies on this engine.")
                              : qsTr("Waiting for the engine.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        visible: 0 === root.goldCount && root.controller
                        text: qsTr("A client-launched engine configures BTC_USDT instances only.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                        wrapMode: TextEdit.Wrap
                    }
                }
            }

            // -- Identity & connection ----------------------------------------
            Rectangle {
                Layout.fillWidth: true
                visible: root.hasSelection
                implicitHeight: identityColumn.implicitHeight + 2 * Style.pad
                radius: Style.radius
                color: Style.contentBackground
                border.width: 1
                border.color: Style.separator

                ColumnLayout {
                    id: identityColumn

                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gapSmall

                    SelectableText {
                        text: qsTr("Identity & connection")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        columns: 2
                        columnSpacing: Style.gap
                        rowSpacing: Style.gap

                        SelectableText { text: qsTr("Instance"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: root.selected.id === undefined ? Format.dash : root.selected.id; color: Style.text; font.pixelSize: Style.fontSize }

                        SelectableText { text: qsTr("Strategy class"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: root.selected.name === undefined ? Format.dash : root.selected.name; color: Style.text; font.pixelSize: Style.fontSize }

                        SelectableText { text: qsTr("Symbol"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: root.selected.symbol === undefined ? Format.dash : root.selected.symbol; color: Style.text; font.pixelSize: Style.fontSize }

                        SelectableText { text: qsTr("Poll interval"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.selected.poll_interval_ms === undefined
                                  ? Format.dash
                                  : qsTr("%1 ms").arg(Format.qty(root.selected.poll_interval_ms))
                            color: Style.text
                            font.pixelSize: Style.fontSize
                        }

                        // list_strategies carries no market_type, so the market
                        // is reported engine-wide rather than inferred per instance.
                        SelectableText { text: qsTr("Market (engine-wide)"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.controller ? root.controller.activeMarket : Format.dash
                            color: Style.text
                            font.pixelSize: Style.fontSize
                        }

                        SelectableText { text: qsTr("Enabled"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: root.yesNo(root.selected.enabled === true); color: Style.text; font.pixelSize: Style.fontSize }

                        SelectableText { text: qsTr("Running"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText { text: root.yesNo(root.selected.running === true); color: Style.text; font.pixelSize: Style.fontSize }

                        SelectableText { text: qsTr("Paused"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.yesNo(root.selected.paused === true)
                            color: root.selected.paused === true ? Style.warning : Style.text
                            font.pixelSize: Style.fontSize
                        }

                        SelectableText { text: qsTr("Auto trade"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.yesNo(root.selected.auto_trade === true)
                            color: root.selected.auto_trade === true ? Style.accentText : Style.text
                            font.pixelSize: Style.fontSize
                        }

                        SelectableText { text: qsTr("Data server"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.dataServer
                                  ? qsTr("%1 / %2").arg(Format.qty(root.dataServer.connectedCount))
                                                  .arg(Format.qty(root.dataServer.maxClients))
                                  : Format.dash
                            color: Style.text
                            font.pixelSize: Style.fontSize
                        }

                        SelectableText { text: qsTr("Data feed"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.dataServer && root.dataServer.engineReady
                                  ? qsTr("ready") : qsTr("waiting")
                            color: root.dataServer && root.dataServer.engineReady
                                   ? Style.success : Style.warning
                            font.pixelSize: Style.fontSize
                        }
                    }

                    SelectableText {
                        Layout.topMargin: Style.gapSmall
                        text: qsTr("Attached consumers")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    Column {
                        Layout.fillWidth: true
                        spacing: 2
                        visible: root.dataServer && root.dataServer.connectedCount > 0

                        Repeater {
                            model: root.consumers

                            delegate: Row {
                                required property var modelData
                                width: parent.width
                                spacing: Style.gap

                                SelectableText {
                                    width: 140
                                    text: modelData.client_id
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    width: 160
                                    text: modelData.strategy && modelData.strategy.length > 0
                                          ? modelData.strategy : qsTr("(no strategy)")
                                    color: Style.secondaryText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    text: qsTr("last seen %1").arg(
                                              Format.time(modelData.last_seen_ms))
                                    color: Style.tertiaryText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    // The hello's strategy field is free text; the
                                    // gold bot sends the instance id it consumes.
                                    visible: modelData.strategy === root.controller.selectedStrategyId
                                    text: qsTr("linked")
                                    color: Style.accentText
                                    font.pixelSize: Style.fontSizeSmall
                                }
                            }
                        }
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        visible: !root.dataServer || root.dataServer.connectedCount === 0
                        text: qsTr("No consumers connected.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                    }
                }
            }

            // -- Parameters ---------------------------------------------------
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: paramsColumn.implicitHeight + 2 * Style.pad
                radius: Style.radius
                color: Style.contentBackground
                border.width: 1
                border.color: Style.separator

                ColumnLayout {
                    id: paramsColumn

                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gapSmall

                    SelectableText {
                        text: qsTr("Parameters")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    SelectableText {
                        visible: !root.hasSelection
                        text: qsTr("Select a trader to see its parameters.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        visible: root.hasSelection && root.paramsModel
                                 && root.paramsModel.error.length > 0
                        spacing: Style.gap

                        SelectableText {
                            Layout.fillWidth: true
                            text: root.paramsModel
                                  ? qsTr("Parameters unavailable: %1").arg(root.paramsModel.error)
                                  : ""
                            color: Style.danger
                            font.pixelSize: Style.fontSizeSmall
                            wrapMode: TextEdit.Wrap
                        }

                        MacButton {
                            text: qsTr("Retry")
                            primary: true
                            onClicked: if (root.controller) {
                                root.controller.selectStrategy(root.controller.selectedStrategyId)
                            }
                        }
                    }

                    SelectableText {
                        visible: root.paramsModel ? root.paramsModel.pending : false
                        text: qsTr("Loading…")
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    Column {
                        id: paramsGrid
                        Layout.fillWidth: true
                        visible: root.paramsModel ? root.paramsModel.present : false
                        spacing: 4

                        Repeater {
                            model: root.paramsModel ? root.paramsModel.params : []

                            delegate: Row {
                                required property var modelData
                                width: paramsGrid.width
                                spacing: Style.gap

                                SelectableText {
                                    width: 200
                                    text: root.paramLabel(modelData.key)
                                    color: Style.labelText
                                    font.pixelSize: Style.fontSizeSmall
                                }

                                SelectableText {
                                    text: modelData.value === undefined
                                          ? Format.dash : String(modelData.value)
                                    color: Style.text
                                    font.pixelSize: Style.fontSize
                                }
                            }
                        }
                    }

                    SelectableText {
                        visible: root.paramsModel ? root.paramsModel.present : false
                        Layout.topMargin: Style.gapSmall
                        text: qsTr("Read-only view. Changing parameters is not available in this version.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                        wrapMode: TextEdit.Wrap
                    }
                }
            }

            // -- Risk & execution ---------------------------------------------
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: riskColumn.implicitHeight + 2 * Style.pad
                radius: Style.radius
                color: Style.contentBackground
                border.width: 1
                border.color: Style.separator

                ColumnLayout {
                    id: riskColumn

                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gapSmall

                    SelectableText {
                        text: qsTr("Risk & execution")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        columns: 4
                        columnSpacing: Style.gap
                        rowSpacing: Style.gap

                        MetricTile {
                            Layout.fillWidth: true
                            label: qsTr("Trading halted")
                            // get_status owns this badge; get_risk carries the same
                            // flag and two sources for one badge invite drift.
                            // Presence is bound to a status reply so a disconnected
                            // engine cannot render a green "No".
                            value: root.controller && root.controller.lastStatusMs > 0
                                   ? root.yesNo(root.controller.tradingHalted) : Format.dash
                            present: root.controller !== null && root.controller !== undefined
                                     && root.controller.lastStatusMs > 0
                            valueColor: root.controller && root.controller.tradingHalted
                                        ? Style.danger : Style.success
                        }

                        MetricTile {
                            Layout.fillWidth: true
                            label: qsTr("Daily drawdown")
                            value: root.fmtPct(root.risk ? root.risk.dailyDrawdown : NaN)
                            present: root.risk ? root.risk.present : false
                        }

                        MetricTile {
                            Layout.fillWidth: true
                            label: qsTr("Max drawdown")
                            value: root.fmtPct(root.risk ? root.risk.maxDrawdown : NaN)
                            present: root.risk ? root.risk.present : false
                        }

                        MetricTile {
                            Layout.fillWidth: true
                            label: qsTr("Rate limiter")
                            // No capacity is published, so never render "x / y".
                            value: root.risk ? Format.qty(root.risk.rateLimiterTokens) : Format.dash
                            present: root.risk ? root.risk.present : false
                            valueColor: root.risk && root.risk.rateLimiterExhausted
                                        ? Style.warning : Style.text
                        }
                    }

                    SelectableText {
                        visible: root.risk ? root.risk.rateLimiterExhausted : false
                        text: qsTr("Order rate limiter exhausted")
                        color: Style.warning
                        font.pixelSize: Style.fontSizeSmall
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        visible: root.risk ? root.risk.portfolioPresent : false
                        columns: 2
                        columnSpacing: Style.gap
                        rowSpacing: 4

                        SelectableText { text: qsTr("Open positions"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.risk ? Format.qty(root.risk.portfolioOpenPositions) : Format.dash
                            color: Style.text
                            font.pixelSize: Style.fontSizeSmall
                        }

                        SelectableText { text: qsTr("Total notional"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.risk ? Format.money(root.risk.portfolioNotional) : Format.dash
                            color: Style.text
                            font.pixelSize: Style.fontSizeSmall
                            font.family: Style.monoFamily
                        }

                        SelectableText { text: qsTr("Unrealized PnL"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.risk ? Format.signed(root.risk.portfolioUnrealizedPnl) : Format.dash
                            color: root.risk && root.risk.portfolioUnrealizedPnl < 0
                                   ? Style.downColor : Style.upColor
                            font.pixelSize: Style.fontSizeSmall
                            font.family: Style.monoFamily
                        }

                        SelectableText { text: qsTr("Net exposure"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.risk ? Format.money(root.risk.portfolioNetExposure) : Format.dash
                            color: Style.text
                            font.pixelSize: Style.fontSizeSmall
                            font.family: Style.monoFamily
                        }

                        SelectableText { text: qsTr("Halt reason"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall }
                        SelectableText {
                            text: root.risk && root.risk.present
                                  ? root.haltReasonLabel(root.risk.haltReasonCode) : Format.dash
                            color: Style.text
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }
                }
            }
        }

        Item { Layout.fillHeight: true }
    }
}
