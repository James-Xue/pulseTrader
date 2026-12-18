import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import Pulse.Client

/// Account overview: the simulated CFD account beside the live CFD account.
///
/// The operator is trading gold CFD exclusively for now, so this page
/// deliberately drops the per-market tab bar and the spot/futures legs.
/// Both cards are snapshots of one engine each; dashes mean the engine is not
/// running or did not report that leg, never "a flat account". The position
/// tables carry one write action — a confirmed full close per row — and are
/// otherwise read-only. Positions, orders and engine telemetry keep their
/// dedicated pages.
Flickable {
    id: root

    /// Top-level window hosting this page, passed to the auxiliary
    /// DialogWindows as their transient parent.
    readonly property var hostWindow: Window.window

    property var controller
    /// The two sides of the comparison. Both may be connected at once; the
    /// dashboard never switches between them, it renders both.
    property var liveController
    property var paperController
    /// Follower account controllers ([[real_accounts]]): one per extra bound
    /// Gate account. The primary account remains liveController.
    property var accountControllers
    readonly property var followerControllers:
        root.accountControllers ? root.accountControllers.controllers : []
    /// Operator-facing remark of the primary (live) account, from the vault
    /// profile. Main.qml binds it from AccountService::profileName so renaming
    /// the account on the Accounts page updates the dashboard live. Empty
    /// keeps the historical LIVE label (older vaults never set a name).
    property string primaryAccountName: ""
    /// Card and positions-table title for the primary real account: its remark
    /// when configured, otherwise LIVE. Real follower cards already show
    /// their account name, so the primary account must not be the odd one out.
    readonly property string primaryTitle: {
        const name = root.primaryAccountName.trim()
        return name.length > 0 ? name : qsTr("LIVE")
    }
    /// Pending close request while the confirmation dialog is open. Stored as
    /// a plain object so the dialog still describes the row if the positions
    /// model refreshes underneath it.
    property var pendingClose: null
    /// Pending follow-switch confirmation ({id, title}).
    property var pendingFollow: null
    /// One-line outcome of the most recent close (engine error or order id).
    property string closeStatus: ""
    property bool closeStatusOk: false
    /// True when the client runs the weekend ETH paper profile.
    property bool ethPaperActive: false
    /// Emitted when the operator changes the External orders master gate from
    /// the dashboard. Main.qml owns the fan-out to the primary and every
    /// follower so the startup prompt and this switch share one answer.
    signal externalOrdersRequested(bool enabled)
    /// True only when the primary and every follower are Ready and report the
    /// external-order gate armed.
    property bool externalOrdersAllActive: false
    /// True while any real controller's set_external_orders write is pending.
    property bool externalOrdersBusy: false
    /// External LIVE monitor process (real futures account) used by ETH mode.
    property var monitorLauncher
    readonly property string monitorError: root.monitorLauncher
                                           ? root.monitorLauncher.lastError : ""
    /// Trading-mode switch callbacks, owned by Main.qml (they need the vault,
    /// launcher and controller together).
    property var switchToEthPaper
    property var switchToGoldLive

    /// Live quote for the instrument the operator is actually trading.
    ///
    /// The operator asked that the gold price NOT be identifiable at a glance
    /// on this page (a labelled card, a large price and a LIVE pill all read
    /// as "this person is watching gold"). The stream itself is the LIVE
    /// controller's MarketStream — the same one the Market page uses, so this
    /// costs no extra control-socket connection. The UI deliberately renders
    /// only the bare number as muted metadata (see the page header); this page
    /// makes sure the stream is running while visible and never stops it on
    /// hide, because navigating between pages must not tear down the other
    /// page's feed.
    /// The controller whose market this page renders. Live mode uses the live
    /// engine; the embedded ETH paper mode has no live stack attached, so the
    /// primary paper controller is the one with data.
    readonly property var activeController: {
        // ETH mode: the primary paper engine is in-process (local
        // dispatchers); prefer it for the shared quote stream. The LIVE
        // monitor still renders through its own card and positions table.
        if (root.ethPaperActive && root.paperController
            && root.paperController.connectionState === EngineController.Ready) {
            return root.paperController
        }
        if (root.liveController
            && root.liveController.connectionState === EngineController.Ready) {
            return root.liveController
        }
        if (root.paperController
            && root.paperController.connectionState === EngineController.Ready) {
            return root.paperController
        }
        return root.liveController ? root.liveController
                                   : root.paperController
    }
    /// Active market of that controller: "cfd" for the gold profile,
    /// "futures" for the ETH simulation. Empty until the first status reply.
    readonly property string dashboardMarket: {
        if (root.activeController
            && root.activeController.activeMarket.length > 0) {
            return root.activeController.activeMarket
        }
        // The ETH simulation is futures by construction; fall back to it
        // before the first status reply so no CFD label flashes.
        return root.ethPaperActive ? "futures" : "cfd"
    }
    readonly property var quoteStream: root.activeController
                                      ? root.activeController.marketStream
                                      : null
    readonly property bool quoteHasPrice: root.quoteStream !== null
                                          && root.quoteStream.lastPrice > 0

    /// Start the shared quote stream once the LIVE controller is Ready and
    /// polling is on. The symbol comes from the engine's own symbol list, so
    /// the dashboard follows the configured instrument instead of hardcoding
    /// it; "cfd" is explicit because this page is CFD-only.
    function ensureQuoteStream() {
        if (!root.visible || !root.quoteStream || !root.activeController) {
            return
        }
        if (!root.activeController.pollingEnabled) {
            return
        }
        if (root.activeController.connectionState !== EngineController.Ready) {
            return
        }
        if (root.quoteStream.streaming) {
            return
        }
        let symbol = ""
        if (root.activeController.symbols
            && root.activeController.symbols.length > 0) {
            symbol = root.activeController.symbols[0]
        }
        if (symbol.length === 0) {
            return
        }
        root.quoteStream.start(symbol, root.dashboardMarket)
    }

    /// Wallet leg one card reports: the engine's active market, with the
    /// historical CFD default while a controller is still attaching.
    function marketFor(controller) {
        if (controller && controller.activeMarket.length > 0) {
            return controller.activeMarket
        }
        return "cfd"
    }

    /// Per-market position model for one card. `get_positions` returns every
    /// market; the card must read the filtered model that matches its wallet.
    function positionsFor(controller) {
        if (!controller) {
            return null
        }
        // ETH simulation is futures even before its first status reply.
        const market = root.ethPaperActive ? "futures"
                                           : root.marketFor(controller)
        if ("futures" === market) {
            return controller.futuresPositions
        }
        if ("spot" === market) {
            return controller.spotPositions
        }
        return controller.cfdPositions
    }

    /// Uppercase market label for a positions-table header ("FUTURES").
    function marketLabelFor(controller) {
        if (root.ethPaperActive) {
            return "FUTURES"
        }
        if (controller && controller.activeMarket.length > 0) {
            return controller.activeMarket.toUpperCase()
        }
        return qsTr("CFD")
    }

    /// Wallet leg an account card reports. ETH simulation scopes the paper
    /// card to futures immediately; gold keeps the controller's own market.
    function cardMarket(controller) {
        if (root.ethPaperActive) {
            return "futures"
        }
        return root.marketFor(controller)
    }

    contentWidth: width
    contentHeight: content.implicitHeight + 2 * Style.pad
    clip: true

    /// Open the CFD trade-history dialog for one of the two accounts. The
    /// controller already owns the get_trade_history data; the dialog only
    /// filters it to CFD and never writes anything.
    function openHistory(controller, title, tone, endpoint) {
        historyDialog.controller = controller
        historyDialog.accountTitle = title
        historyDialog.tone = tone
        historyDialog.endpoint = endpoint
        // The dialog filters to one market; the ETH simulation must show its
        // futures fills instead of an empty CFD history.
        historyDialog.marketFilter = root.ethPaperActive ? "futures" : "cfd"
        // Re-clicking the same history button must restore a minimized or
        // backgrounded window, not silently do nothing: Popup.open() on an
        // already-open popup is a no-op.
        if (historyDialog.opened) {
            historyDialog.bringToFront()
        } else {
            historyDialog.open()
            // The popup window exists only after the open has been processed.
            Qt.callLater(function () { historyDialog.bringToFront() })
        }
    }

    /// Endpoint string for a follower card while its controller is detached.
    function followerEndpoint(controller) {
        if (!controller) {
            return ""
        }
        if (controller.endpoint.length > 0) {
            return controller.endpoint
        }
        return "127.0.0.1:" + controller.accountPort
    }

    /// PackControl-backed follow lookups. Reading `pack.accounts` inside the
    /// binding makes QML re-evaluate when the control file changes.
    function followEnabledFor(id) {
        const accounts = pack.accounts
        return accounts ? pack.accountEnabled(id) : false
    }

    function followMultiplierFor(id) {
        const accounts = pack.accounts
        return accounts ? pack.accountLotMultiplier(id) : 1.0
    }

    /// Enable requires confirmation because real orders will be placed;
    /// disabling is immediate and always allowed.
    function requestFollow(id, title, enabled) {
        if (enabled) {
            root.pendingFollow = { id: id, title: title }
            followConfirm.open()
        } else {
            pack.setAccountEnabled(id, false)
        }
    }

    /// Per-account cards for the positions grid: SIM, LIVE, then followers.
    function positionCards() {
        const cards = [
            { controller: root.paperController, title: qsTr("SIM"), tone: "paper" },
            { controller: root.liveController, title: root.primaryTitle,
              tone: "live" }
        ]
        if (!root.ethPaperActive) {
            const followers = root.followerControllers
            for (let i = 0; i < followers.length; ++i) {
                cards.push({ controller: followers[i],
                             title: followers[i].accountName,
                             tone: "live" })
            }
        }
        return cards
    }

    /// Stage a full close and ask first. The engine treats a missing quantity
    /// as "close everything", which is the only mode this dashboard offers;
    /// partial closes stay in the CLI/MCP. The controller that owns the card
    /// also owns the endpoint, so LIVE and SIM can never cross.
    function requestClose(controller, position, accountTitle, accountTone) {
        if (!controller || !position) {
            return
        }
        root.closeStatus = ""
        // Snapshot only the fields the dialog and the request need: the
        // positions model replaces its row objects on every poll, and the
        // confirmation must not depend on the delegate's model wrapper.
        root.pendingClose = {
            controller: controller,
            position: {
                position_id: position.position_id,
                symbol: position.symbol,
                side: position.side,
                quantity: position.quantity,
                unrealized_pnl: position.unrealized_pnl
            },
            accountTitle: accountTitle,
            accountTone: accountTone
        }
        closeConfirm.open()
    }

    /// Both real-account switches must never flip on a single click: revert
    /// the box and ask first. Disabling is immediate.
    function onSyncRealToggled(checked) {
        if (checked) {
            syncRealBox.checked = false
            syncRealConfirm.open()
        } else {
            // Q_PROPERTY WRITE accessors are not callable from QML as
            // methods; assign the property so the C++ setter runs.
            pack.syncReal = false
        }
    }

    /// "Reverse" is the opposite-direction real mirror. It is mutually
    /// exclusive with "Sync real" — the C++ setters clear the other switch
    /// as well, but the boxes are updated here first for a single repaint.
    function onReverseToggled(checked) {
        if (checked) {
            reverseBox.checked = false
            reverseConfirm.open()
        } else {
            pack.reverse = false
        }
    }

    /// Every real-account controller on this page: the primary LIVE stack and
    /// the bound followers. The External orders gate is a master switch for
    /// all of them — no stack falls back to an open default.
    function allRealControllers() {
        var list = []
        if (root.liveController) {
            list.push(root.liveController)
        }
        var followers = root.followerControllers
        for (var i = 0; i < followers.length; ++i) {
            list.push(followers[i])
        }
        return list
    }

    /// True only when every real stack is Ready and reports its gate armed.
    function externalOrdersAllEnabled() {
        var list = root.allRealControllers()
        if (list.length === 0) {
            return false
        }
        for (var i = 0; i < list.length; ++i) {
            if (list[i].connectionState !== EngineController.Ready
                || !list[i].externalOrdersEnabled) {
                return false
            }
        }
        return true
    }

    function externalOrdersAnyInFlight() {
        var list = root.allRealControllers()
        for (var i = 0; i < list.length; ++i) {
            if (list[i].externalOrdersInFlight) {
                return true
            }
        }
        return false
    }

    /// Re-read the master switch from the engines. The box mirrors the
    /// authoritative state, and updates pause while a write is in flight so an
    /// older status reply cannot flip it under the operator's finger.
    function syncExternalOrdersBox() {
        if (!externalOrdersBox) {
            return
        }
        var busy = root.externalOrdersAnyInFlight()
        root.externalOrdersBusy = busy
        if (busy) {
            return
        }
        var allOn = root.externalOrdersAllEnabled()
        root.externalOrdersAllActive = allOn
        externalOrdersBox.checked = allOn
    }

    /// The engine's external-order gate is the master switch behind both
    /// mirror modes: while it is OFF the engine rejects every
    /// caller-authoritative open at the top of open_order, so "Sync real" and
    /// "Reverse" look armed while nothing reaches the exchange (2026-12-10:
    /// a mirror open was refused this way). The primary and every follower
    /// share the gate; enabling it places real orders on all of them, so it is
    /// confirmed first; disabling is immediate and always allowed.
    function onExternalOrdersToggled(checked) {
        if (checked) {
            externalOrdersBox.checked = false
            externalOrdersConfirm.open()
        } else {
            root.externalOrdersRequested(false)
        }
    }

    /// The LIVE and SIM cards are two independent controllers, each with its
    /// own timers started when its sockets became ready. Phase-lock them once
    /// both are Ready (and whenever polling is re-enabled) so both accounts
    /// are fetched on the same tick and their cards update together instead
    /// of drifting apart by their connection start times.
    function alignAccountPolling() {
        if (!root.liveController || !root.paperController) {
            return
        }
        if (root.liveController.connectionState === EngineController.Ready
            && root.paperController.connectionState === EngineController.Ready) {
            root.liveController.alignPolling()
            root.paperController.alignPolling()
        }
    }

    ColumnLayout {
        id: content
        x: Style.pad
        y: Style.pad
        width: root.width - 2 * Style.pad
        spacing: Style.gap

        PageHeader {
            Layout.fillWidth: true
            title: qsTr("Dashboard")
            subtitle: root.ethPaperActive
                      ? qsTr("ETH futures · live and paper accounts")
                      : qsTr("Live and paper CFD accounts")
            badges: root.controller
                    ? ([]).concat(
                        root.controller.mode.length > 0
                        ? [ { text: root.controller.mode.toUpperCase(),
                              tone: root.controller.mode } ] : [],
                        root.controller.activeMarket.length > 0
                        ? [ { text: qsTr("Active %1").arg(
                                root.controller.activeMarket),
                              tone: "neutral" } ] : [])
                    : []

            // Discreet live quote. The operator asked that the gold price not
            // be identifiable at a glance: no instrument label, no card, no
            // change colour, no status pill — just one muted monospace number
            // among the header's metadata. It is still one glance away for the
            // operator, which is why it stays on screen instead of hiding
            // behind a hover or a click.
            SelectableText {
                visible: root.quoteHasPrice
                text: root.quoteHasPrice
                      ? Format.price(root.quoteStream.lastPrice) : ""
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
                font.family: Style.monoFamily
            }

            FreshnessLabel {
                lastUpdatedMs: root.controller
                               ? root.controller.lastPositionsMs : 0
                prefix: qsTr("positions")
            }

            // The money tiles come from get_account on a separate, slow
            // socket with a 120 s timeout. Without its own age the operator
            // could see fresh positions stamped next to frozen balances.
            FreshnessLabel {
                lastUpdatedMs: root.controller
                               ? root.controller.lastAccountMs : 0
                prefix: qsTr("balances")
                warningAfterMs: 15000
            }

            // Team lives in its own window: the GT roster and per-member
            // ledger are one click away without leaving the account
            // comparison or switching the sidebar page.
            MacButton {
                text: qsTr("Team")
                enabled: root.controller !== null
                         && root.controller !== undefined
                onClicked: teamDialog.open()
            }

            // Weekend mode switch. One click, one confirmation: the action
            // stops a live engine, so it is not a silent toggle like the
            // display preferences elsewhere on this page.
            MacButton {
                visible: !root.ethPaperActive
                text: qsTr("ETH simulation")
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Stop the live gold engine and start the 100 USDT ETH futures simulation.")
                onClicked: ethSwitchConfirm.open()
            }

            MacButton {
                visible: root.ethPaperActive
                text: qsTr("Back to gold")
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Stop the ETH simulation and restore the gold live profile (requires a client restart).")
                onClicked: {
                    if (root.switchToGoldLive) {
                        root.switchToGoldLive()
                    }
                }
            }

            MacButton {
                text: qsTr("Refresh")
                // Both account cards are separate controllers on separate
                // sockets; one Refresh must update both, not only the page's
                // primary controller.
                onClicked: {
                    if (root.liveController) root.liveController.refreshAll()
                    if (root.paperController) root.paperController.refreshAll()
                }
            }
        }

        // -- Simulated vs live, CFD only -------------------------------------
        //
        // The engine side has always allowed a live engine (8081) and a paper
        // engine (8082) to run together — they take different lock files.
        // The client attaches to the primary engine and mirrors the other
        // port, so both CFD accounts are visible at once. SIM leads because
        // the simulated stack is the one running the strategies; LIVE sits
        // beside it for account comparison, with followers below.
        GridLayout {
            Layout.fillWidth: true
            columns: root.width < 760 ? 1 : 2
            columnSpacing: Style.gap
            rowSpacing: Style.gap

            AccountSnapshotCard {
                Layout.fillWidth: true
                Layout.fillHeight: true
                controller: root.paperController
                market: root.cardMarket(root.paperController)
                title: qsTr("SIM")
                tone: "paper"
                endpoint: "127.0.0.1:8082"
                hint: root.ethPaperActive
                      ? qsTr("ETH futures simulation on 127.0.0.1:8082.")
                      : qsTr("Runs inside the live engine on port 8082.")
                onHistoryRequested: root.openHistory(root.paperController,
                                                     qsTr("SIM"), "paper",
                                                     "127.0.0.1:8082")
            }

            AccountSnapshotCard {
                Layout.fillWidth: true
                Layout.fillHeight: true
                controller: root.liveController
                market: root.cardMarket(root.liveController)
                // The primary real account leads with its vault remark name
                // (falling back to LIVE), mirroring the follower cards.
                title: root.primaryTitle
                preferTitle: true
                tone: "live"
                endpoint: "127.0.0.1:8081"
                hint: root.ethPaperActive
                      ? (root.monitorError.length > 0
                         ? root.monitorError
                         : qsTr("Read-only real futures account (ETH monitor)."))
                      : qsTr("Start the live engine from the connection profile.")
                showFollow: !root.ethPaperActive
                followEnabled: root.followEnabledFor("live")
                lotMultiplier: root.followMultiplierFor("live")
                onFollowToggled: function(enabled) {
                    root.requestFollow("live", root.primaryTitle, enabled)
                }
                onHistoryRequested: root.openHistory(root.liveController,
                                                     root.primaryTitle, "live",
                                                     "127.0.0.1:8081")
            }

            Repeater {
                model: root.ethPaperActive ? [] : root.followerControllers

                delegate: AccountSnapshotCard {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    controller: modelData
                    market: "cfd"
                    title: modelData.accountName
                    preferTitle: true
                    tone: "live"
                    endpoint: root.followerEndpoint(modelData)
                    hint: qsTr("Follower stack is not running. Restart the client after adding or editing accounts.")
                    showFollow: true
                    followEnabled: root.followEnabledFor(modelData.accountId)
                    lotMultiplier: root.followMultiplierFor(modelData.accountId)
                    onFollowToggled: function(enabled) {
                        root.requestFollow(modelData.accountId,
                                           modelData.accountName, enabled)
                    }
                    onHistoryRequested: root.openHistory(
                        modelData, modelData.accountName, "live",
                        root.followerEndpoint(modelData))
                }
            }
        }

        // -- XAU strategy pack switches --------------------------------------
        //
        // Both default OFF and write the executor's control file
        // (gold-trader-mind/data/xau_pack/control.json); the executor picks a
        // change up within a second. The simulated account always follows the
        // strategy; the switches only choose the real-account mirror: "Sync
        // real" mirrors in the same direction, "Reverse" mirrors the opposite
        // side. Both place real orders, so they are mutually exclusive and
        // enabling either is confirmed first.
        RowLayout {
            Layout.fillWidth: true
            // The gold mirror controls are meaningless while the live engine
            // is stopped for the ETH simulation; hiding them also removes a
            // path to accidentally re-arm real gold orders.
            visible: !root.ethPaperActive
            spacing: Style.gap

            SelectableText {
                text: qsTr("XAU strategy pack")
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            // Both switches place real orders, so each needs the same
            // confirmation and they clear one another.
            MacCheckBox {
                id: syncRealBox
                text: qsTr("Sync real")
                font.pixelSize: Style.fontSizeSmall
                onToggled: root.onSyncRealToggled(checked)
            }

            MacCheckBox {
                id: reverseBox
                text: qsTr("Reverse")
                font.pixelSize: Style.fontSizeSmall
                onToggled: root.onReverseToggled(checked)
            }

            // The master gate: written to the LIVE engine through
            // set_external_orders, not to the pack's control file. Disabled
            // until the live controller is ready, and during a pending write.
            MacCheckBox {
                id: externalOrdersBox
                text: qsTr("External orders")
                font.pixelSize: Style.fontSizeSmall
                enabled: root.liveController
                         && root.liveController.connectionState === EngineController.Ready
                         && !root.externalOrdersBusy
                onToggled: root.onExternalOrdersToggled(checked)
            }

            Item { Layout.fillWidth: true }

            // Both mirror modes are inert while any real account's gate is
            // closed; say so instead of promising real orders that will be
            // refused on that account. `mirrorArmed` is the executor's
            // effective state: explicit per-member directions can keep the
            // mirror live even when both global boxes are unchecked.
            SelectableText {
                visible: pack.mirrorArmed
                text: root.externalOrdersAllActive
                      ? qsTr("Real orders will be placed")
                      : qsTr("External orders are OFF on at least one real account — mirror opens will be rejected")
                color: Style.danger
                font.pixelSize: Style.fontSizeSmall
            }

            SelectableText {
                visible: pack.mirrorArmed && !pack.syncReal && !pack.reverse
                text: qsTr("Per-member mirror switches are still on — see the Team page")
                color: Style.warning
                font.pixelSize: Style.fontSizeSmall
            }

            SelectableText {
                visible: pack.lastError.length > 0
                text: pack.lastError
                color: Style.warning
                font.pixelSize: Style.fontSizeSmall
                elide: Text.ElideRight
            }
        }

        // -- CFD positions per engine ----------------------------------------
        //
        // The cards above answer "how much money"; these tables answer "what
        // is open". Each engine gets its own table because the two accounts
        // are deliberately compared side by side. The grid keeps the same
        // account order as the cards above: SIM first, then LIVE, followers
        // after. The only write action is the per-row Close button, which
        // closes the whole position on the card's own engine after
        // confirmation. The rows come from the controller's CFD-filtered
        // positions model, so they cost no extra request, and the count is
        // only shown once get_positions has replied (a dash means "not known
        // yet", never "flat").
        GridLayout {
            Layout.fillWidth: true
            // Two columns only when a full position row fits inside one card.
            // Symbol is a compact fixed column; Strategy takes the remaining
            // width so member names such as "xau_supertrend_1m_v2" are not
            // clipped. The fixed part is ~494 px and Strategy needs at least
            // ~140 px, so the card body must be ~634 px. The card body is
            // about root.width/2 - 54, so the comparison needs a page of
            // roughly 1400 px. Below that the cards stack: a squeezed row
            // would push the per-row Close button outside the card, and that
            // button is the dashboard's only write action.
            columns: root.width < 1400 ? 1 : 2
            columnSpacing: Style.gap
            rowSpacing: Style.gap

            Repeater {
                model: root.positionCards()

                delegate: Rectangle {
                    id: positionsCard
                    Layout.fillWidth: true
                    implicitHeight: positionsBody.implicitHeight + 2 * Style.pad
                    radius: Style.radius
                    color: Style.contentBackground
                    border.width: 1
                    border.color: Style.separator

                    readonly property var controller: modelData.controller
                    /// Account label/tone for the close confirmation. Kept on
                    /// the card because the inner position repeater's
                    /// modelData is the position row, not the account entry.
                    readonly property string accountTitle: modelData.title
                    readonly property string accountTone: modelData.tone
                    readonly property var positions:
                        positionsCard.controller
                        ? root.positionsFor(positionsCard.controller) : null
                    readonly property bool ready:
                        positionsCard.controller
                        && positionsCard.controller.connectionState
                           === EngineController.Ready
                    readonly property bool known:
                        positionsCard.ready
                        && positionsCard.controller.lastPositionsMs > 0
                    readonly property int count:
                        positionsCard.positions ? positionsCard.positions.count : 0

                    ColumnLayout {
                        id: positionsBody
                        anchors.fill: parent
                        anchors.margins: Style.pad
                        spacing: Style.gapSmall

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Style.gapSmall

                            StatusPill {
                                text: modelData.title
                                tone: modelData.tone
                                compact: true
                            }

                            SelectableText {
                                text: qsTr("Positions · %1 (%2)")
                                      .arg(root.marketLabelFor(
                                               positionsCard.controller))
                                      .arg(positionsCard.known
                                           ? String(positionsCard.count) : "—")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                            }

                            Item { Layout.fillWidth: true }

                            FreshnessLabel {
                                lastUpdatedMs: positionsCard.controller
                                               ? positionsCard.controller.lastPositionsMs
                                               : 0
                                prefix: qsTr("positions")
                                warningAfterMs: 15000
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Style.gapSmall

                            SelectableText {
                                Layout.preferredWidth: 100
                                Layout.minimumWidth: 80
                                text: qsTr("Symbol")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                            }
                            // Which strategy opened the position: the
                            // source attribution when the engine reports one
                            // (account mirror), else the client order tag
                            // reduced to its strategy segment. This is the
                            // flexible column: a fixed 100 px cell clipped
                            // member names such as "xau_supertrend_1m_v2".
                            SelectableText {
                                Layout.fillWidth: true
                                Layout.minimumWidth: 140
                                Layout.preferredWidth: 180
                                text: qsTr("Strategy")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                            }
                            SelectableText {
                                Layout.preferredWidth: 48
                                text: qsTr("Side")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                            }
                            SelectableText {
                                Layout.preferredWidth: 110
                                text: positionsCard.market === "futures"
                                      ? qsTr("Qty (contracts)")
                                      : qsTr("Qty (lots)")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                horizontalAlignment: Text.AlignRight
                            }
                            SelectableText {
                                Layout.preferredWidth: 88
                                text: qsTr("Entry")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                horizontalAlignment: Text.AlignRight
                            }
                            SelectableText {
                                Layout.preferredWidth: 88
                                text: qsTr("uPnL")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                horizontalAlignment: Text.AlignRight
                            }
                            // Action column: one full-close button per row.
                            // The header is right-aligned so the label sits
                            // above the buttons rather than above the table gap.
                            SelectableText {
                                Layout.preferredWidth: 64
                                text: qsTr("Action")
                                color: Style.secondaryText
                                font.pixelSize: Style.fontSizeSmall
                                horizontalAlignment: Text.AlignRight
                            }
                        }

                        Repeater {
                            model: positionsCard.positions ? positionsCard.positions : []

                            delegate: RowLayout {
                                Layout.fillWidth: true
                                spacing: Style.gapSmall

                                SelectableText {
                                    Layout.preferredWidth: 100
                                    Layout.minimumWidth: 80
                                    text: model.symbol === undefined ? "" : model.symbol
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    elide: Text.ElideRight
                                }
                                SelectableText {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 140
                                    Layout.preferredWidth: 180
                                    // A registered manual hedge is operator
                                    // property: label it instead of the dash
                                    // an empty strategy_id would produce.
                                    text: "hedge" === String(model.origin || "")
                                          ? qsTr("MANUAL HEDGE")
                                          : (positionsCard.controller
                                             ? positionsCard.controller.strategyLabel(
                                                   model.attribution === undefined
                                                   ? "" : model.attribution,
                                                   model.strategy_id === undefined
                                                   ? "" : model.strategy_id)
                                             : "")
                                    color: "hedge" === String(model.origin || "")
                                           ? Style.warning : Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    elide: Text.ElideRight
                                }
                                SelectableText {
                                    Layout.preferredWidth: 48
                                    text: model.side === undefined ? "" : model.side
                                    color: "buy" === model.side
                                           ? Style.upColor : Style.downColor
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    Layout.preferredWidth: 110
                                    // Contract count, formatted (a legacy
                                    // fractional position printed 14 decimals).
                                    // The header spells out the unit.
                                    text: model.quantity === undefined
                                          ? "" : Format.qty(model.quantity, 4)
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    horizontalAlignment: Text.AlignRight
                                }
                                SelectableText {
                                    Layout.preferredWidth: 88
                                    text: model.entry_price === undefined
                                          ? "" : String(model.entry_price)
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    horizontalAlignment: Text.AlignRight
                                }
                                SelectableText {
                                    Layout.preferredWidth: 88
                                    text: model.unrealized_pnl === undefined
                                          ? "" : Number(model.unrealized_pnl).toFixed(2)
                                    color: Number(model.unrealized_pnl) >= 0
                                           ? Style.upColor : Style.downColor
                                    font.pixelSize: Style.fontSizeSmall
                                    horizontalAlignment: Text.AlignRight
                                }
                                // Manual close. The whole position is closed
                                // with a market order after the confirmation
                                // dialog; the owning controller decides which
                                // account (LIVE 8081 or SIM 8082) receives it.
                                MacButton {
                                    Layout.preferredWidth: 64
                                    implicitHeight: 22
                                    /// The engine refuses a hedge close without
                                    /// an explicit override; disabling the
                                    /// button here makes that rule visible.
                                    readonly property bool isHedge:
                                        "hedge" === String(model.origin || "")
                                    text: positionsCard.controller
                                          && positionsCard.controller.closePositionInFlight
                                          ? qsTr("Closing…")
                                          : (isHedge ? qsTr("Hedge")
                                                     : qsTr("Close"))
                                    enabled: positionsCard.ready
                                             && String(model.position_id || "").length > 0
                                             && !positionsCard.controller.closePositionInFlight
                                             && !isHedge
                                    onClicked: root.requestClose(
                                                   positionsCard.controller,
                                                   model,
                                                   positionsCard.accountTitle,
                                                   positionsCard.accountTone)
                                }
                            }
                        }

                        SelectableText {
                            Layout.fillWidth: true
                            visible: positionsCard.known && 0 === positionsCard.count
                            text: qsTr("No open positions on this market")
                            color: Style.tertiaryText
                            font.pixelSize: Style.fontSizeSmall
                        }
                    }
                }
            }
        }

        // Outcome of the last close. Engine errors are shown verbatim so an
        // operator can tell "position not found" from a transport failure.
        SelectableText {
            Layout.fillWidth: true
            visible: root.closeStatus.length > 0
            text: root.closeStatus
            color: root.closeStatusOk ? Style.success : Style.warning
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }

        Item { Layout.fillHeight: true }
    }

    TradeHistoryDialog {
        id: historyDialog
        parentWindow: root.hostWindow
    }

    /// The Team page as a separate window, opened from the dashboard header.
    TeamDialog {
        id: teamDialog
        parentWindow: root.hostWindow
        controller: root.controller
    }

    /// Close confirmation. The message follows the staged request, so a LIVE
    /// close always says "real money" and a SIM close names the paper ledger.
    /// Cancel is the default action; only the red button sends the order.
    ConfirmDialog {
        id: closeConfirm

        title: qsTr("Close position?")
        message: {
            if (!root.pendingClose) {
                return ""
            }
            const p = root.pendingClose.position
            const side = String(p.side || "").toUpperCase()
            const symbol = String(p.symbol || "")
            const qty = Format.qty(p.quantity)
            const pnl = Format.signed(p.unrealized_pnl)
            if ("live" === root.pendingClose.accountTone) {
                return qsTr("Send a market close for %1 %2 (qty %3, uPnL %4) on the %5 account. Real money: the position closes immediately and cannot be restored.")
                        .arg(side).arg(symbol).arg(qty).arg(pnl)
                        .arg(String(root.pendingClose.accountTitle || "LIVE"))
            }
            return qsTr("Close %1 %2 (qty %3, uPnL %4) on the SIM account? Only the simulated ledger is affected.")
                    .arg(side).arg(symbol).arg(qty).arg(pnl)
        }
        confirmText: qsTr("Close position")
        destructive: true

        onConfirmed: {
            if (!root.pendingClose) {
                return
            }
            const request = root.pendingClose
            root.pendingClose = null
            root.closeStatus = ""
            // 0 = full close: the controller omits `quantity` and the engine
            // closes the position's whole remaining size.
            request.controller.closePosition(
                String(request.position.position_id || ""), 0)
        }
    }

    /// Replies land on the controller that owns the account; both cards share
    /// the one status line because only one close can be in flight at a time.
    Connections {
        target: root.liveController

        function onClosePositionFinished(ok, message) {
            root.closeStatusOk = ok
            root.closeStatus = message
            closeStatusTimer.restart()
        }
    }

    Connections {
        target: root.paperController

        function onClosePositionFinished(ok, message) {
            root.closeStatusOk = ok
            root.closeStatus = message
            closeStatusTimer.restart()
        }
    }

    /// Follower controllers report through AccountControllers, which forwards
    /// every controller's closePositionFinished to one signal.
    Connections {
        target: root.accountControllers

        function onCloseFinished(ok, message) {
            root.closeStatusOk = ok
            root.closeStatus = message
            closeStatusTimer.restart()
        }
        /// Keep the master External orders switch in step with follower
        /// readiness, gate state and in-flight writes.
        function onExternalOrdersChanged() { root.syncExternalOrdersBox() }
        function onChanged() { root.syncExternalOrdersBox() }
    }

    Timer {
        id: closeStatusTimer

        interval: 10000
        repeat: false
        onTriggered: root.closeStatus = ""
    }

    /// File bridge for the two pack switches; see src/pack/PackControl.hpp.
    PackControl {
        id: pack

        onChanged: {
            reverseBox.checked = pack.reverse
            syncRealBox.checked = pack.syncReal
        }
    }

    /// Keep the two account cards on one refresh phase (see
    /// alignAccountPolling above). Both controllers run the same cadence
    /// constants, so restarting their timers in the same event-loop turn
    /// locks the LIVE/SIM polls together.
    Connections {
        target: root.liveController
        function onConnectionStateChanged() {
            root.alignAccountPolling()
            root.ensureQuoteStream()
            root.syncExternalOrdersBox()
        }
        function onPollingEnabledChanged() {
            root.alignAccountPolling()
            if (!root.liveController) {
                return
            }
            if (root.liveController.pollingEnabled) {
                root.ensureQuoteStream()
            } else if (root.quoteStream) {
                root.quoteStream.stop()
            }
        }
        function onExternalOrdersInFlightChanged() {
            root.syncExternalOrdersBox()
        }
        // The gate switch mirrors the engines, not the click. syncExternal-
        // OrdersBox pauses while any write is in flight so a status poll that
        // still carries the old value cannot flip the box under the
        // operator's finger; the reply (success or failure) emits
        // statusChanged once the write is no longer in flight.
        function onStatusChanged() {
            root.syncExternalOrdersBox()
            // The symbol list arrives with the first status reply; retry the
            // lazy start here in case the page appeared before it was known.
            root.ensureQuoteStream()
        }
    }

    Connections {
        target: root.paperController
        function onConnectionStateChanged() { root.alignAccountPolling() }
        function onPollingEnabledChanged() { root.alignAccountPolling() }
    }

    Component.onCompleted: {
        reverseBox.checked = pack.reverse
        syncRealBox.checked = pack.syncReal
        root.syncExternalOrdersBox()
        root.alignAccountPolling()
        root.ensureQuoteStream()
    }

    /// Returning to the dashboard must restore the quote even if the user had
    /// pressed Stop on the Market page: the dashboard's job is to show the
    /// instrument while it is on screen. Leaving explicitly does NOT stop the
    /// stream — that would tear down the Market page's chart on navigation.
    onVisibleChanged: {
        if (root.visible) {
            root.ensureQuoteStream()
        }
    }

    ConfirmDialog {
        id: followConfirm
        title: qsTr("Enable following?")
        message: root.pendingFollow
                 ? qsTr("Let %1 follow the simulated account's opens, SL/TP changes and closes. Real money will be used on that Gate account. The global Sync real / Reverse direction and member switches also apply.")
                       .arg(root.pendingFollow.title)
                 : ""
        confirmText: qsTr("Follow")
        destructive: true

        onConfirmed: {
            if (root.pendingFollow) {
                pack.setAccountEnabled(root.pendingFollow.id, true)
                root.pendingFollow = null
            }
        }
        onRejected: root.pendingFollow = null
    }

    ConfirmDialog {
        id: syncRealConfirm
        title: qsTr("Enable real-account sync?")
        message: qsTr("The XAU pack executor mirrors simulated opens, modifies "
                      + "and closes onto the real account (8081) in the SAME "
                      + "direction. Real money will be used.")
        confirmText: qsTr("Enable")
        destructive: true

        onConfirmed: {
            pack.reverse = false
            pack.syncReal = true
        }
    }

    ConfirmDialog {
        id: reverseConfirm
        title: qsTr("Enable reverse opening?")
        message: qsTr("The simulated account keeps following the strategy "
                      + "unchanged. On the real account (8081) the XAU pack "
                      + "executor opens the OPPOSITE side, with stop and "
                      + "target reflected around the entry. Real money will "
                      + "be used.")
        confirmText: qsTr("Enable")
        destructive: true

        onConfirmed: {
            pack.syncReal = false
            pack.reverse = true
        }
    }

    /// Engine-side master gate for caller-authoritative orders. Separate from
    /// the pack's control file: those switches choose the mirror direction,
    /// this one decides whether the engines will execute ANY external open.
    /// The primary and every follower are armed/disarmed together, and the
    /// gate resets to OFF on every stack whenever the engine restarts.
    ConfirmDialog {
        id: externalOrdersConfirm
        title: qsTr("Enable external orders?")
        message: qsTr("Allow caller-sized external orders on every real account "
                      + "(primary and followers): the GT runtime and the "
                      + "simulated-account mirror will place REAL orders. "
                      + "Manual engine-sized orders and position closes keep "
                      + "working either way.")
        confirmText: qsTr("Enable")
        destructive: true

        onConfirmed: {
            root.externalOrdersRequested(true)
        }
    }

    /// Weekend ETH simulation. The confirmation names every side effect
    /// because the action stops a live engine and disarms the gold mirror.
    ConfirmDialog {
        id: ethSwitchConfirm
        title: qsTr("Switch to ETH simulation?")
        message: qsTr("This stops the live gold engine (the GT team and gold "
                      + "sim stop with it) and disarms the gold mirror, then "
                      + "starts the ETH_USDT futures simulation with a 100 "
                      + "USDT paper ledger and five auto-trading strategies. "
                      + "Existing live positions are not closed.")
        confirmText: qsTr("Switch to ETH")
        destructive: true

        onConfirmed: {
            if (root.switchToEthPaper) {
                root.switchToEthPaper()
            }
        }
    }
}
