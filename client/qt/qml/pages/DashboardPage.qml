import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// Account overview: the live CFD account beside the paper CFD account.
///
/// The operator is trading gold CFD exclusively for now, so this page
/// deliberately drops the per-market tab bar and the spot/futures legs.
/// Both cards are read-only snapshots of one engine each; dashes mean the
/// engine is not running or did not report that leg, never "a flat account".
/// Positions, orders and engine telemetry keep their dedicated pages.
Flickable {
    id: root

    property var controller
    /// The two sides of the comparison. Both may be connected at once; the
    /// dashboard never switches between them, it renders both.
    property var liveController
    property var paperController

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
        historyDialog.open()
    }

    /// The real-account switch must never flip on a single click: revert the
    /// box and ask first. Disabling is immediate.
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

    ColumnLayout {
        id: content
        x: Style.pad
        y: Style.pad
        width: root.width - 2 * Style.pad
        spacing: Style.gap

        PageHeader {
            Layout.fillWidth: true
            title: qsTr("Dashboard")
            subtitle: qsTr("Live and paper CFD accounts")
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

            MacButton {
                text: qsTr("Refresh")
                onClicked: if (root.controller) root.controller.refreshAll()
            }
        }

        // -- Live vs paper, CFD only -----------------------------------------
        //
        // The engine side has always allowed a live engine (8081) and a paper
        // engine (8082) to run together — they take different lock files.
        // The client attaches to the primary engine and mirrors the other
        // port, so both CFD accounts are visible at once.
        GridLayout {
            Layout.fillWidth: true
            columns: root.width < 760 ? 1 : 2
            columnSpacing: Style.gap
            rowSpacing: Style.gap

            AccountSnapshotCard {
                Layout.fillWidth: true
                controller: root.liveController
                market: "cfd"
                title: qsTr("LIVE")
                tone: "live"
                endpoint: "127.0.0.1:8081"
                hint: qsTr("Start the live engine from the connection profile.")
                onHistoryRequested: root.openHistory(root.liveController,
                                                     qsTr("LIVE"), "live",
                                                     "127.0.0.1:8081")
            }

            AccountSnapshotCard {
                Layout.fillWidth: true
                controller: root.paperController
                market: "cfd"
                title: qsTr("SIM")
                tone: "paper"
                endpoint: "127.0.0.1:8082"
                hint: qsTr("Runs inside the live engine on port 8082.")
                onHistoryRequested: root.openHistory(root.paperController,
                                                     qsTr("SIM"), "paper",
                                                     "127.0.0.1:8082")
            }
        }

        // -- XAU strategy pack switches --------------------------------------
        //
        // Both default OFF and write the executor's control file
        // (gold-trader-mind/data/xau_pack/control.json); the executor picks a
        // change up within a second. "Sync real" mirrors orders onto the real
        // account, so enabling it is confirmed first.
        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gap

            SelectableText {
                text: qsTr("XAU strategy pack")
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            // "Sync real" sits first (left) because it is the switch with the
            // real-money consequence; "Reverse" is the pack-level mirror.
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
                onToggled: pack.reverse = checked
            }

            Item { Layout.fillWidth: true }

            SelectableText {
                visible: pack.syncReal
                text: qsTr("Real orders will be placed")
                color: Style.danger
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
        // is open". Each engine gets its own read-only table because the two
        // accounts are deliberately compared side by side. The rows come from
        // the controller's CFD-filtered positions model, so they cost no extra
        // request, and the count is only shown once get_positions has replied
        // (a dash means "not known yet", never "flat").
        GridLayout {
            Layout.fillWidth: true
            columns: root.width < 900 ? 1 : 2
            columnSpacing: Style.gap
            rowSpacing: Style.gap

            Repeater {
                model: [
                    { controller: root.liveController,
                      title: qsTr("LIVE"), tone: "live" },
                    { controller: root.paperController,
                      title: qsTr("SIM"), tone: "paper" }
                ]

                delegate: Rectangle {
                    id: positionsCard
                    Layout.fillWidth: true
                    implicitHeight: positionsBody.implicitHeight + 2 * Style.pad
                    radius: Style.radius
                    color: Style.contentBackground
                    border.width: 1
                    border.color: Style.separator

                    readonly property var controller: modelData.controller
                    readonly property var positions:
                        positionsCard.controller
                        ? positionsCard.controller.cfdPositions : null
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
                                      .arg(qsTr("CFD"))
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
                                Layout.fillWidth: true
                                Layout.minimumWidth: 80
                                text: qsTr("Symbol")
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
                                Layout.preferredWidth: 70
                                text: qsTr("Qty")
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
                        }

                        Repeater {
                            model: positionsCard.positions ? positionsCard.positions : []

                            delegate: RowLayout {
                                Layout.fillWidth: true
                                spacing: Style.gapSmall

                                SelectableText {
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 80
                                    text: model.symbol === undefined ? "" : model.symbol
                                    color: Style.text
                                    font.pixelSize: Style.fontSizeSmall
                                    elide: Text.ElideRight
                                }
                                SelectableText {
                                    Layout.preferredWidth: 48
                                    text: model.side === undefined ? "" : model.side
                                    color: "buy" === model.side
                                           ? Style.success : Style.danger
                                    font.pixelSize: Style.fontSizeSmall
                                }
                                SelectableText {
                                    Layout.preferredWidth: 70
                                    text: model.quantity === undefined
                                          ? "" : String(model.quantity)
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

        Item { Layout.fillHeight: true }
    }

    TradeHistoryDialog {
        id: historyDialog
    }

    /// File bridge for the two pack switches; see src/pack/PackControl.hpp.
    PackControl {
        id: pack

        onChanged: {
            reverseBox.checked = pack.reverse
            syncRealBox.checked = pack.syncReal
        }
    }

    Component.onCompleted: {
        reverseBox.checked = pack.reverse
        syncRealBox.checked = pack.syncReal
    }

    ConfirmDialog {
        id: syncRealConfirm
        title: qsTr("Enable real-account sync?")
        message: qsTr("The XAU pack executor mirrors simulated opens, modifies "
                      + "and closes onto the real account (8081). Real money "
                      + "will be used.")
        confirmText: qsTr("Enable")
        destructive: true

        onConfirmed: {
            pack.syncReal = true
            syncRealBox.checked = true
        }
    }
}
