import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// External team view.
///
/// PT is the execution hand: the GT runtime places orders with
/// client_order_id `xau_team:<member>:<seq>`, and the engine records that as
/// the position's strategy_id. This page groups the engine's positions and
/// trade history by that prefix, and seeds the enabled members from the GT
/// runner's team JSON so a trader with no fills yet is visible.
///
/// The table is responsive: every column is a Layout.fillWidth item with a
/// relative weight and minimumWidth 0, so the whole roster fits the window at
/// any width. A fixed-width table overflowed the content area and clipped the
/// right-hand columns with no visible scrollbar.
ColumnLayout {
    id: root

    property var controller

    /// ETH mode replaces the GT/XAU roster with the engine's own eth_* pack.
    readonly property bool ethMode: root.controller
                                    && root.controller.paperProfile === "eth"
    /// ETH mode backed by the GT Python roster (team.eth.paper.json) rather
    /// than the C++ eth_* strategy table.
    readonly property bool ethGtTeam: root.ethMode
                                      && root.summary.eth_gt_team === true
    readonly property bool ethRosterPresent: root.ethMode && root.rows.length > 0

    /// Member/mode staged by the mirror checkboxes while the confirmation
    /// dialog is open; the write happens only on confirm.
    property string pendingMember: ""
    property string pendingMode: ""

    readonly property var rows: root.controller ? root.controller.teamRows : []
    readonly property var summary: root.controller ? root.controller.teamSummary : ({})

    /// Rebuilt by the controller on every positions poll, so this is also the
    /// timestamp of the roster/aggregate snapshot shown here.
    readonly property bool summaryPresent:
        root.controller ? root.controller.lastPositionsMs > 0 : false

    /// The roster alone can fill rows before the first positions reply (the
    /// controller seeds configured members), so the member count is available
    /// separately from the exposure aggregates.
    readonly property bool rosterPresent:
        root.controller && root.summary.members !== undefined

    /// get_status answers whether the engine has a paper venue at all; the
    /// ledger figures and the mode both come from that reply.
    readonly property bool statusPresent:
        root.controller ? root.controller.lastStatusMs > 0 : false

    /// The equity/cash/fees figures come from get_status.paper, which the
    /// engine only includes in paper mode. Outside it they arrive as 0.0 and
    /// must be reported as "not reported", never as a measured zero.
    readonly property bool paperLedgerPresent:
        root.statusPresent && "paper" === root.summary.mode

    /// Embedded GT runtime status (get_gt_status). Process-global: P4 pins the
    /// runtime to the simulated stack, so this is where the operator sees
    /// whether the in-process team runner and XAU pack executor are alive.
    readonly property var gt: root.controller ? root.controller.gtStatus : ({})
    readonly property bool gtPresent:
        root.controller ? root.controller.lastGtMs > 0 : false
    readonly property bool gtConfigured:
        root.gtPresent && (root.gt.enabled === true || root.gt.available === true)

    /// Four states instead of one "No team traders" label: the list is empty
    /// before the first reply, after a disconnect and after a successful empty
    /// reply for three different reasons.
    readonly property string dataState: {
        // The ETH GT roster is available as soon as the config loads; keep
        // the member table visible even when no member has an open position.
        if (root.ethGtTeam && root.rosterPresent) {
            return "ready"
        }
        if (root.ethMode && !root.ethGtTeam) {
            // ETH rows come from list_strategies, not from the positions feed.
            if (root.ethRosterPresent) {
                return "ready"
            }
            if (!root.controller) {
                return "loading"
            }
            if (root.controller.connectionState
                === EngineController.Disconnected
                && root.controller.lastPositionsMs <= 0) {
                return "error"
            }
            if (root.controller.connectionState !== EngineController.Ready) {
                return "error"
            }
            return "loading"
        }
        if (!root.controller) {
            return "loading"
        }
        if (root.rows.length > 0) {
            return "ready"
        }
        // Disconnected before any reply is an error, not a slow first poll;
        // otherwise the loading state hides the Retry path forever.
        if (root.controller.connectionState === EngineController.Disconnected
            && root.controller.lastPositionsMs <= 0) {
            return "error"
        }
        if (root.controller.lastPositionsMs <= 0) {
            return "loading"
        }
        if (root.controller.connectionState !== EngineController.Ready) {
            return "error"
        }
        return "empty"
    }

    /// Relative column weights, shared by the header and every row. Nine
    /// columns could not survive the 860 px window; budget and risk/trade are
    /// merged into one two-line cell, and symbols moved under the member name.
    /// The mirror cell holds the master switch and both direction boxes on one
    /// line (~196 px at the small font), so it takes a larger share than the
    /// numeric columns; these weights keep the three boxes on one line at the
    /// 860 px floor while still leaving the amounts enough room.
    readonly property var weights: [1.5, 1.55, 2.65, 0.55, 0.7, 1.05, 0.95, 1.1]

    /// Effective real-mirror mode for one roster row.
    /// 1. An explicit `members` entry (sync/reverse/off) always wins.
    /// 2. Otherwise the two global switches decide, so an untouched roster
    ///    shows exactly what the executor will do.
    /// 3. An empty mode means off (the leader never mirrors). A disabled
    ///    master switch additionally makes the member effectively off in the
    ///    executor while the direction below is preserved.
    function memberMode(row) {
        if (!row || "leader" === row.role || !row.member) {
            return ""
        }
        var explicitMode = pack.memberModes[row.member]
        if (explicitMode !== undefined) {
            return explicitMode
        }
        if (pack.reverse) {
            return "reverse"
        }
        if (pack.syncReal) {
            return "sync"
        }
        return ""
    }

    /// Whether this member's real mirror is switched on (master switch).
    /// Missing member or missing `members_enabled` entry means enabled, which
    /// is the executor's default. The map is read first so the checkboxes'
    /// bindings re-evaluate whenever the control file changes; the C++ accessor
    /// then applies the default for an absent entry.
    function memberEnabled(row) {
        if (!row || "leader" === row.role || !row.member) {
            return false
        }
        var declared = pack.membersEnabled[row.member]
        return declared === undefined ? pack.memberEnabled(row.member)
                                      : declared === true
    }

    /// One of the two per-member DIRECTION checkboxes was toggled (the "On"
    /// master switch writes directly and never calls this). Enabling places
    /// real orders from the member's next open, so it is confirmed first;
    /// disabling is immediate and writes an explicit "off" (which overrides an
    /// enabled global switch). The checkbox binding re-syncs from the control
    /// file.
    function requestMemberMode(row, mode, checked) {
        if (!row || "leader" === row.role || !row.member) {
            return
        }
        if (checked) {
            root.pendingMember = row.member
            root.pendingMode = mode
            memberMirrorConfirm.open()
        } else if (mode === root.memberMode(row)) {
            pack.setMemberMode(row.member, "off")
        }
    }

    /// The leader row is identified by role; its budget/risk cells are dashes
    /// because it allocates capital instead of trading.
    function memberLabel(row) {
        if (!row) {
            return Format.dash
        }
        if ("leader" === row.role) {
            return qsTr("Leader")
        }
        return row.member
    }

    /// Budget in USDT, or an explicit "not in roster" for a fill-only member.
    /// Such a member is attributed by the engine but absent from the team
    /// JSON, so showing 0.00 would invent a configured zero allocation.
    function budgetText(row) {
        if (!row || "leader" === row.role) {
            return Format.dash
        }
        if (!row.configured) {
            return qsTr("not in roster")
        }
        return Format.money(row.budget) + " USDT"
    }

    function budgetColor(row) {
        if (!row || "leader" === row.role) {
            return Style.labelText
        }
        return row.configured ? Style.text : Style.warning
    }

    /// Exposure against the member's budget, as a percentage. The controller
    /// does not expose a "budget consumed" figure, so open position notional is
    /// the closest available proxy; it includes leverage and can exceed 100%.
    /// Returns -1 when no ratio can be computed.
    function utilisationPercent(row) {
        if (!row || "leader" === row.role || !row.configured) {
            return -1
        }
        const budget = Number(row.budget)
        const notional = Number(row.notional)
        if (!isFinite(budget) || budget <= 0 || !isFinite(notional)) {
            return -1
        }
        return Math.round(notional / budget * 100)
    }

    function utilisationText(row) {
        if (!row || "leader" === row.role || !row.configured) {
            return ""
        }
        const risk = qsTr("risk %1").arg(Format.money(row.risk_per_trade))
        const percent = root.utilisationPercent(row)
        const free = Number(row.free_usdt)
        const freeText = isFinite(free)
                         ? qsTr(", free %1").arg(Format.money(free)) : ""
        // A member configured with no budget still has a risk/trade figure;
        // only the ratio is unavailable.
        if (percent < 0) {
            return risk + freeText
        }
        return qsTr("%1 · %2 used%3").arg(risk).arg(percent + "%").arg(freeText)
    }

    function utilisationColor(row) {
        return root.utilisationPercent(row) > 100 ? Style.warning : Style.labelText
    }

    /// Paper-ledger figure: a formatted amount in paper mode, an explicit
    /// "not reported" elsewhere. `present` is the presence flag, not the value.
    function ledgerText(value, present) {
        return present ? Format.money(value) + " USDT" : qsTr("not reported")
    }

    /// Live engine figure (notional / PnL), which exists whenever positions
    /// have been reported but may legitimately be zero.
    function moneyText(value, present) {
        return present ? Format.money(value) + " USDT" : Format.dash
    }

    /// One of: running | stopped | failed | disabled | unknown.
    function gtState() {
        if (!root.gtPresent) {
            return "unknown"
        }
        if (root.gt.available !== true) {
            return root.gt.enabled === true ? "failed" : "disabled"
        }
        return root.gt.running === true ? "running" : "stopped"
    }

    function gtStateLabel() {
        switch (root.gtState()) {
        case "running":
            return qsTr("GT running")
        case "stopped":
            return qsTr("GT stopped")
        case "failed":
            return qsTr("GT failed")
        case "disabled":
            return qsTr("GT disabled")
        default:
            return qsTr("GT unknown")
        }
    }

    function gtStateTone() {
        switch (root.gtState()) {
        case "running":
            return "success"
        case "stopped":
            return "warning"
        case "failed":
            return "danger"
        default:
            return "neutral"
        }
    }

    function gtEnabledText(value) {
        return value === true ? qsTr("enabled") : qsTr("disabled")
    }

    /// ETH row status: enabled + running + paused from list_strategies.
    function ethStatus(row) {
        if (!row || !row.enabled) {
            return qsTr("Off")
        }
        if (row.paused) {
            return qsTr("Paused")
        }
        if (row.running) {
            return qsTr("Running")
        }
        return qsTr("Stopped")
    }

    spacing: 0

    Component.onCompleted: {
        if (!root.controller) {
            return
        }
        root.controller.fetchTradeHistory()
        if (root.ethMode) {
            root.controller.fetchStrategyPerformance()
        }
    }

    // The page is built before the REST socket is Ready, so the first fetch is
    // dropped. Retry when the connection comes up (the controller de-dupes).
    Connections {
        target: root.controller
        function onConnectionStateChanged() {
            if (root.controller) {
                root.controller.fetchTradeHistory()
                if (root.ethMode) {
                    root.controller.fetchStrategyPerformance()
                }
            }
        }
    }

    // Positions poll at 500 ms, but Entries / Last entry come from the trade
    // history, which is fetched on demand. Without this timer a fill that
    // happens while the page is open stays invisible until Refresh is clicked.
    Timer {
        interval: 10000
        running: true
        repeat: true
        onTriggered: {
            if (!root.controller) {
                return
            }
            root.controller.fetchTradeHistory()
            if (root.ethMode) {
                root.controller.fetchStrategyPerformance()
            }
        }
    }

    PageHeader {
        Layout.fillWidth: true
        title: root.ethMode ? qsTr("ETH strategy team") : qsTr("Team")
        subtitle: root.ethMode && !root.ethGtTeam
                  ? (root.ethRosterPresent
                     ? qsTr("%1 strategies · %2 open · %3 trades")
                           .arg(Format.qty(root.summary.members))
                           .arg(Format.qty(root.summary.open_positions))
                           .arg(Format.qty(root.summary.entries))
                     : qsTr("Waiting for the ETH strategy list"))
                  : (root.summaryPresent
                     ? qsTr("%1 members · %2 open · %3 entries")
                           .arg(Format.qty(root.summary.members))
                           .arg(Format.qty(root.summary.open_positions))
                           .arg(Format.qty(root.summary.entries))
                     : (root.rosterPresent
                        ? qsTr("%1 members · waiting for positions")
                              .arg(Format.qty(root.summary.members))
                        : qsTr("Waiting for the first positions reply")))
        // The mode is only authoritative once get_status has answered; before
        // that the controller holds the UI preference, which can disagree with
        // the engine during a paper/live switch.
        badges: {
            var items = []
            if (root.statusPresent && root.controller.mode.length > 0) {
                items.push({ text: root.controller.mode.toUpperCase(),
                             tone: root.controller.mode })
            }
            if (root.gtConfigured) {
                items.push({ text: root.gtStateLabel(),
                             tone: root.gtStateTone() })
            }
            return items
        }

        FreshnessLabel {
            lastUpdatedMs: root.controller ? root.controller.lastPositionsMs : 0
            prefix: qsTr("positions")
        }

        // Entries and Last entry lag the positions poll: history is fetched on
        // a slower cadence, so it needs its own age.
        FreshnessLabel {
            lastUpdatedMs: root.controller ? root.controller.lastHistoryMs : 0
            prefix: qsTr("history")
            warningAfterMs: 25000
        }

        FreshnessLabel {
            visible: !root.ethMode
            lastUpdatedMs: root.controller ? root.controller.lastGtMs : 0
            prefix: qsTr("GT")
            warningAfterMs: 10000
        }

        MacButton {
            text: qsTr("Refresh")
            onClicked: {
                if (!root.controller) {
                    return
                }
                root.controller.refreshAll()
                root.controller.fetchTradeHistory()
                if (root.ethMode) {
                    root.controller.fetchStrategyPerformance()
                }
            }
        }
    }

    // The list and the state view share one box. The ListView owns the header
    // so the header scrolls with the rows.
    Item {
        Layout.fillWidth: true
        Layout.fillHeight: true

        ListView {
            id: list
            anchors.fill: parent
            anchors.margins: Style.pad
            visible: !root.ethMode || root.ethGtTeam
            clip: true
            spacing: 6
            model: root.rows

            header: Item {
                width: list.width
                height: 26

                // Match the row delegate's 10 px side margins so each label
                // sits over its own column instead of 10 px to the left.
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    spacing: Style.gapSmall

                    SelectableText {
                        text: qsTr("Member")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[0]
                        Layout.minimumWidth: 0
                    }
                    SelectableText {
                        text: qsTr("Budget / risk")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[1]
                        Layout.minimumWidth: 0
                    }
                    // Order matches the row: the "On" master switch, then the
                    // direction boxes, which only take effect while it is on.
                    SelectableText {
                        text: qsTr("Real mirror")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[2]
                        Layout.minimumWidth: 0
                    }
                    SelectableText {
                        text: qsTr("Open")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[3]
                        Layout.minimumWidth: 0
                    }
                    SelectableText {
                        text: qsTr("Entries")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[4]
                        Layout.minimumWidth: 0
                    }
                    SelectableText {
                        text: qsTr("Notional")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[5]
                        Layout.minimumWidth: 0
                    }
                    SelectableText {
                        text: qsTr("uPnL")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[6]
                        Layout.minimumWidth: 0
                    }
                    SelectableText {
                        text: qsTr("Last entry")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[7]
                        Layout.minimumWidth: 0
                    }
                }
            }

            delegate: Rectangle {
                width: list.width
                height: 46
                radius: Style.radius
                color: Style.contentBackground

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    spacing: Style.gapSmall

                    // Member name on the first line, traded symbols on the
                    // second: a ninth column for two short symbols could not be
                    // read at the window floor.
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[0]
                        Layout.minimumWidth: 0
                        spacing: 1

                        SelectableText {
                            Layout.fillWidth: true
                            text: root.memberLabel(modelData)
                            color: Style.text
                            font.pixelSize: Style.fontSize

                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    memberDialog.member = modelData
                                    memberDialog.mode = 0
                                    memberDialog.open()
                                }
                            }
                        }
                        SelectableText {
                            Layout.fillWidth: true
                            visible: modelData.symbols !== undefined
                                     && String(modelData.symbols).length > 0
                            text: modelData.symbols === undefined ? "" : modelData.symbols
                            color: Style.tertiaryText
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }

                    // Budget on the first line, risk and exposure against the
                    // budget on the second. Both lines share one column so the
                    // amounts keep the USDT unit without a clipped header.
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[1]
                        Layout.minimumWidth: 0
                        spacing: 1

                        SelectableText {
                            Layout.fillWidth: true
                            text: root.budgetText(modelData)
                            color: root.budgetColor(modelData)
                            font.pixelSize: Style.fontSizeSmall
                            font.family: Style.monoFamily
                        }
                        SelectableText {
                            Layout.fillWidth: true
                            visible: root.utilisationText(modelData).length > 0
                            text: root.utilisationText(modelData)
                            color: root.utilisationColor(modelData)
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }

                    // Per-member real mirror: one master switch followed by
                    // the two mutually exclusive direction checkboxes. An
                    // unchecked "On" makes the member effectively off in the
                    // executor while its direction is preserved (greyed but
                    // still checked) for when it is re-enabled. With the master
                    // on, neither direction checked = this member's mirror is
                    // explicitly off, which overrides an enabled global switch.
                    // Existing mirror positions are never re-oriented by a
                    // change here (only new opens follow the new mode).
                    // The three boxes share one row instead of a 2x2 grid so
                    // the row height stays uniform; the weights above reserve
                    // the width they need at the 860 px floor.
                    GridLayout {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.ethMode ? 0 : root.weights[2]
                        Layout.minimumWidth: 0
                        columns: 3
                        columnSpacing: 4
                        rowSpacing: 0
                        // The ETH team has no gold mirror: On/Sync/Reverse
                        // would write the XAU pack control file.
                        visible: !root.ethMode && "leader" !== modelData.role

                        MacCheckBox {
                            id: memberOnBox
                            text: qsTr("On")
                            // One pixel smaller and a tighter indicator gap so
                            // the three boxes fit side by side at the 860 px
                            // window floor without wrapping.
                            font.pixelSize: Style.fontSizeSmall - 1
                            spacing: 6
                            // The master switch is the safe/unsafe gate, not
                            // a direction: it writes immediately and needs no
                            // confirmation. Its binding re-syncs from the poll.
                            onToggled: pack.setMemberEnabled(modelData.member,
                                                             checked)

                            Binding {
                                target: memberOnBox
                                property: "checked"
                                value: root.memberEnabled(modelData)
                                restoreMode: Binding.RestoreBindingOrValue
                            }
                        }

                        MacCheckBox {
                            id: syncMirrorBox
                            text: qsTr("Sync")
                            font.pixelSize: Style.fontSizeSmall - 1
                            spacing: 6
                            // A disabled master greys the direction boxes but
                            // keeps their checked state readable, so the stored
                            // direction is not lost while the member is off.
                            enabled: root.memberEnabled(modelData)
                            onToggled: {
                                root.requestMemberMode(modelData, "sync", checked)
                                if (checked) {
                                    // The dialog is the only commit point:
                                    // revert the click, otherwise the other
                                    // direction's box stays checked beside
                                    // this one while the dialog is open and a
                                    // cancelled dialog leaves this box lying.
                                    syncMirrorBox.checked = false
                                }
                            }

                            // The boxes mirror the control file, not the
                            // click: an explicit member entry wins, otherwise
                            // the global switches decide. Binding (not a
                            // plain expression) keeps them live across table
                            // refreshes and after a user click breaks the
                            // initial binding.
                            Binding {
                                target: syncMirrorBox
                                property: "checked"
                                value: "sync" === root.memberMode(modelData)
                                restoreMode: Binding.RestoreBindingOrValue
                            }
                        }

                        MacCheckBox {
                            id: reverseMirrorBox
                            text: qsTr("Reverse")
                            font.pixelSize: Style.fontSizeSmall - 1
                            spacing: 6
                            enabled: root.memberEnabled(modelData)
                            onToggled: {
                                root.requestMemberMode(modelData, "reverse", checked)
                                if (checked) {
                                    reverseMirrorBox.checked = false
                                }
                            }

                            Binding {
                                target: reverseMirrorBox
                                property: "checked"
                                value: "reverse" === root.memberMode(modelData)
                                restoreMode: Binding.RestoreBindingOrValue
                            }
                        }
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[3]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.qty(modelData.open_positions)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[4]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.qty(modelData.entries)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[5]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.money(modelData.notional)
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[6]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.signed(modelData.unrealized_pnl)
                        color: Number(modelData.unrealized_pnl || 0) < 0
                               ? Style.downColor : Style.upColor
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.preferredWidth: root.weights[7]
                        Layout.minimumWidth: 0
                        horizontalAlignment: Text.AlignRight
                        text: Format.time(modelData.last_entry_ms)
                        color: Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                }
            }
        }

        // ETH mode: one row per engine eth_* instance. No budget/risk/mirror
        // columns — those belong to the external GT roster, not the pack.
        ListView {
            id: ethList
            anchors.fill: parent
            anchors.margins: Style.pad
            visible: root.ethMode && !root.ethGtTeam
            clip: true
            spacing: 6
            model: root.rows

            header: Item {
                width: ethList.width
                height: 26

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    spacing: Style.gapSmall

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 150
                        text: qsTr("Strategy")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.preferredWidth: 56
                        text: qsTr("On")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.preferredWidth: 60
                        text: qsTr("Run")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.preferredWidth: 84
                        text: qsTr("Status")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.preferredWidth: 60
                        text: qsTr("Trades")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 64
                        text: qsTr("Win rate")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 90
                        text: qsTr("Net PnL")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 70
                        text: qsTr("Fees")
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
                        Layout.preferredWidth: 100
                        text: qsTr("Notional")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 90
                        text: qsTr("uPnL")
                        color: Style.labelText
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                }
            }

            delegate: Rectangle {
                width: ethList.width
                height: 40
                radius: Style.radius
                color: Style.contentBackground

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 10
                    spacing: Style.gapSmall

                    SelectableText {
                        Layout.fillWidth: true
                        Layout.minimumWidth: 150
                        text: modelData.member === undefined ? "" : modelData.member
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        elide: Text.ElideRight
                    }
                    // Two real controls, unlike the gold roster's On/Sync/
                    // Reverse: ETH has no mirror, so "sync a direction to the
                    // real account" does not exist here. On = auto_trade;
                    // Run = the strategy thread is not paused.
                    MacCheckBox {
                        id: ethOnBox
                        Layout.preferredWidth: 56
                        text: qsTr("On")
                        font.pixelSize: Style.fontSizeSmall - 1
                        spacing: 6
                        onToggled: {
                            if (root.controller) {
                                root.controller.setStrategyTrading(
                                    modelData.id, checked)
                            }
                        }

                        Binding {
                            target: ethOnBox
                            property: "checked"
                            value: modelData.auto_trade === true
                            restoreMode: Binding.RestoreBindingOrValue
                        }
                    }
                    MacCheckBox {
                        id: ethRunBox
                        Layout.preferredWidth: 60
                        text: qsTr("Run")
                        font.pixelSize: Style.fontSizeSmall - 1
                        spacing: 6
                        onToggled: {
                            if (root.controller) {
                                root.controller.setStrategyPaused(
                                    modelData.id, !checked)
                            }
                        }

                        Binding {
                            target: ethRunBox
                            property: "checked"
                            value: modelData.paused !== true
                            restoreMode: Binding.RestoreBindingOrValue
                        }
                    }
                    SelectableText {
                        Layout.preferredWidth: 84
                        text: root.ethStatus(modelData)
                        color: modelData.running ? Style.upColor : Style.secondaryText
                        font.pixelSize: Style.fontSizeSmall
                    }
                    SelectableText {
                        Layout.preferredWidth: 60
                        text: Format.qty(Number(modelData.trades || 0))
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 64
                        text: (Number(modelData.win_rate || 0) * 100).toFixed(1) + "%"
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 90
                        text: Format.signed(Number(modelData.net_pnl || 0))
                        color: Number(modelData.net_pnl || 0) >= 0
                               ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 70
                        text: Format.money(Number(modelData.fees || 0))
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 50
                        text: Format.qty(Number(modelData.open_positions || 0))
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 100
                        text: Format.money(Number(modelData.notional || 0))
                        color: Style.text
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                    SelectableText {
                        Layout.preferredWidth: 90
                        text: Format.signed(Number(modelData.unrealized_pnl || 0))
                        color: Number(modelData.unrealized_pnl || 0) >= 0
                               ? Style.upColor : Style.downColor
                        font.pixelSize: Style.fontSizeSmall
                        horizontalAlignment: Text.AlignRight
                    }
                }
            }
        }

        StateView {
            anchors.fill: parent
            state: root.dataState
            title: {
                if (root.ethMode) {
                    if ("loading" === root.dataState) {
                        return qsTr("Loading ETH strategies…")
                    }
                    if ("error" === root.dataState) {
                        return qsTr("ETH team data is unavailable")
                    }
                    return qsTr("No ETH strategies loaded")
                }
                if ("loading" === root.dataState) {
                    return qsTr("Loading team rows…")
                }
                if ("error" === root.dataState) {
                    return qsTr("Team data is unavailable")
                }
                return qsTr("No attributed team entries")
            }
            message: {
                if (root.ethMode) {
                    if ("loading" === root.dataState) {
                        return qsTr("Waiting for list_strategies from the engine.")
                    }
                    if ("error" === root.dataState) {
                        return root.controller && root.controller.lastError.length > 0
                               ? root.controller.lastError
                               : qsTr("The control socket is disconnected.")
                    }
                    return qsTr("The ETH pack appears here once the engine reports its strategy instances.")
                }
                if ("loading" === root.dataState) {
                    return qsTr("Waiting for the first positions reply from the engine.")
                }
                if ("error" === root.dataState) {
                    return root.controller && root.controller.lastError.length > 0
                           ? root.controller.lastError
                           : qsTr("The control socket is disconnected.")
                }
                return root.ethGtTeam
                       ? qsTr("Orders tagged eth_team:<member>:<seq> appear here once the ETH team runner trades.")
                       : qsTr("Orders tagged xau_team:<member>:<seq> appear here once the GT runtime trades.")
            }
            actionText: "error" === root.dataState ? qsTr("Retry") : ""
            onActionTriggered: {
                if (!root.controller) {
                    return
                }
                root.controller.refreshAll()
                root.controller.fetchTradeHistory()
                if (root.ethMode) {
                    root.controller.fetchStrategyPerformance()
                }
            }
        }
    }

    // Embedded GT runtime (P4). Process-global; the runtime is pinned to the
    // simulated account, so this card is the operator's in-client proof that
    // the team runner and XAU pack executor are actually running.
    SectionCard {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        visible: root.gtConfigured
        title: qsTr("GT runtime")
        subtitle: root.gtPresent
                  ? qsTr("Embedded Python team and XAU pack executor — process-global, simulated account")
                  : qsTr("Waiting for the engine status")

        GridLayout {
            Layout.fillWidth: true
            columns: 3
            columnSpacing: Style.gapLarge
            rowSpacing: Style.gapSmall

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Runtime")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.gtStateLabel()
                    color: "failed" === root.gtState()
                           ? Style.danger
                           : ("running" === root.gtState()
                              ? Style.success : Style.secondaryText)
                    font.pixelSize: Style.fontSize
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Stack")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.gt.stack ? String(root.gt.stack) : Format.dash
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Uptime")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.gt.running === true
                          ? Format.qty(root.gt.uptime_sec) + qsTr(" s")
                          : Format.dash
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Team runner")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.gtEnabledText(root.gt.team_enabled)
                    color: Style.text
                    font.pixelSize: Style.fontSize
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("XAU pack")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.gtEnabledText(root.gt.xau_pack_enabled)
                    color: Style.text
                    font.pixelSize: Style.fontSize
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Snapshot age")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: Number(root.gt.snapshot_age_ms) >= 0
                          ? Format.qty(root.gt.snapshot_age_ms) + qsTr(" ms")
                          : qsTr("not reported")
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: Style.gap
            spacing: Style.gapSmall
            visible: !!(root.gt.snapshot && root.gt.snapshot.components !== undefined)

            SelectableText {
                text: qsTr("Components")
                color: Style.labelText
                font.pixelSize: Style.fontSizeSmall
            }

            Repeater {
                model: root.gt.snapshot && root.gt.snapshot.components
                       ? root.gt.snapshot.components : []

                delegate: StatusPill {
                    text: modelData.name + ": "
                          + (modelData.alive === true
                             ? qsTr("alive") : qsTr("down"))
                    tone: modelData.alive === true ? "success" : "danger"
                    compact: true
                }
            }
        }

        SelectableText {
            Layout.fillWidth: true
            Layout.topMargin: Style.gap
            visible: text.length > 0
            text: root.gt.last_error ? String(root.gt.last_error) : ""
            color: Style.danger
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }

        MacButton {
            Layout.topMargin: Style.gap
            text: qsTr("GT history")
            enabled: !!(root.gt.snapshot && root.gt.snapshot.team
                        && root.gt.snapshot.team.ledger !== undefined)
            onClicked: {
                gtHistory.status = root.gt
                gtHistory.open()
            }
        }
    }

    SectionCard {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        title: root.ethMode ? qsTr("ETH ledger & exposure")
                            : qsTr("Team ledger & exposure")
        subtitle: !root.statusPresent
                  ? qsTr("Waiting for the engine status")
                  : (root.paperLedgerPresent
                     ? qsTr("Paper ledger")
                     : qsTr("Paper ledger not reported by this engine"))

        // Three cells per row so the card still fits the 860 px window; the
        // old inline "Label: value" row clipped on the right.
        GridLayout {
            Layout.fillWidth: true
            columns: 3
            columnSpacing: Style.gapLarge
            rowSpacing: Style.gapSmall

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Paper equity")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.ledgerText(root.summary.equity, root.paperLedgerPresent)
                    color: root.paperLedgerPresent ? Style.text : Style.secondaryText
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Paper cash")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.ledgerText(root.summary.cash, root.paperLedgerPresent)
                    color: root.paperLedgerPresent ? Style.text : Style.secondaryText
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Fees paid")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.ledgerText(root.summary.fees, root.paperLedgerPresent)
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Team notional")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.moneyText(root.summary.notional, root.summaryPresent)
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Team uPnL")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.summaryPresent
                          ? Format.signed(root.summary.unrealized_pnl) + " USDT"
                          : Format.dash
                    color: !root.summaryPresent
                           ? Style.secondaryText
                           : (Number(root.summary.unrealized_pnl) < 0
                              ? Style.downColor : Style.upColor)
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Open positions")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.summaryPresent
                          ? Format.qty(root.summary.open_positions) : Format.dash
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: qsTr("Margin used")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.ledgerText(root.summary.margin_used, root.paperLedgerPresent)
                    color: root.paperLedgerPresent ? Style.text : Style.secondaryText
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: !root.ethMode
                spacing: 1

                SelectableText {
                    text: qsTr("Team capital")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.moneyText(root.summary.capital_usdt,
                                         root.summary.envelope_present)
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: !root.ethMode
                spacing: 1

                SelectableText {
                    text: qsTr("Risk envelope")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    Layout.fillWidth: true
                    text: root.summary.envelope_present
                          ? qsTr("DL %1 · DD %2 · Kill %3")
                                .arg(Format.money(root.summary.daily_loss_usdt))
                                .arg(Format.money(root.summary.max_drawdown_usdt))
                                .arg(Format.money(root.summary.kill_usdt))
                          : Format.dash
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }
        }

        // The roster envelope (capital_usdt, daily_loss_usdt,
        // max_drawdown_usdt, kill_usdt) and max_open_positions come from the
        // team config via the leader row; Used compares open notional with the
        // member budget and Free is what remains.
        SelectableText {
            Layout.fillWidth: true
            Layout.topMargin: Style.gap
            text: root.ethMode
                  ? qsTr("Amounts in USDT. Open notional is the sum of the ETH futures positions; trades and PnL are the engine's last-7-day per-strategy aggregates.")
                  : qsTr("Amounts in USDT. Used compares open notional with the member budget; Free = budget − used. The risk envelope is the leader's daily-loss / peak-drawdown / kill brakes.")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }
    }


    // File bridge for the per-member mirror modes. This is the same control
    // file the Dashboard's global switches edit; both objects poll it, so a
    // change made on either surface reaches the executor within ~1 s.
    PackControl {
        id: pack
    }

    /// Confirmation for arming one member's real mirror. Named per member so
    /// a mis-click cannot silently start real trading for the wrong strategy.
    ConfirmDialog {
        id: memberMirrorConfirm
        title: "reverse" === root.pendingMode
               ? qsTr("Enable reverse opening for %1?").arg(root.pendingMember)
               : qsTr("Enable same-direction mirroring for %1?")
                     .arg(root.pendingMember)
        message: qsTr("From this member's next open, the real account (8081) "
                      + "will mirror its simulated orders. Positions already "
                      + "mirrored keep their current direction. Real money "
                      + "will be used.")
        confirmText: qsTr("Enable")
        destructive: true

        onConfirmed: {
            if (root.pendingMember.length > 0) {
                pack.setMemberMode(root.pendingMember, root.pendingMode)
            }
        }
    }

    // Skill-card details: click a member name to open it.
    TeamMemberDialog {
        id: memberDialog
    }

    // Closed-trip history from the embedded GT ledger.
    GtHistoryDialog {
        id: gtHistory
    }
}
