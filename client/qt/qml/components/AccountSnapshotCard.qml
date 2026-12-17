import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// One engine's account at a glance: equity, unrealised PnL, open positions
/// and margin used. The dashboard renders two of these side by side, simulated
/// and live, both read-only.
///
/// Presence is explicit: a disconnected engine shows dashes, never 0.00, so
/// "no paper engine running" cannot be mistaken for "a flat paper account".
Rectangle {
    id: root

    property var controller
    /// Wallet leg this card reports. Empty keeps the original aggregate view
    /// over every leg; "cfd" scopes the card to the CFD account so a card
    /// never folds in spot/futures balances that are not part of it.
    property string market: ""
    /// Fallback identity while the engine has not reported its own mode.
    property string title: qsTr("LIVE")
    property string tone: "live"
    /// Fallback endpoint while disconnected.
    property string endpoint: "127.0.0.1:8081"
    /// One line telling the operator how to start this engine.
    property string hint: ""
    /// Show the account's own title even after the engine reports its mode.
    /// Real-account cards (the primary live account and [[real_accounts]]
    /// followers) report mode "live" alike, so they use the operator-facing
    /// remark name instead of the generic "LIVE" label; an empty remark keeps
    /// the LIVE fallback.
    property bool preferTitle: false
    /// Per-account follow controls (real accounts only; hidden by default).
    property bool showFollow: false
    property bool followEnabled: false
    property real lotMultiplier: 1.0
    /// Emitted when the operator asks for this engine's trade history. The
    /// dashboard owns the dialog (one dialog, many accounts).
    signal historyRequested()
    /// Emitted when the operator clicks the Follow button. The page confirms
    /// and persists the switch; the button text follows the pack control file.
    signal followToggled(bool enabled)

    readonly property var account: root.controller
                                   ? root.controller.accountModel : null
    readonly property bool ready: root.controller
        && root.controller.connectionState === EngineController.Ready
    /// A card scoped to one leg must report that leg only; otherwise the
    /// aggregate view sums every leg the engine returned.
    /// Human label for the scoped wallet leg, used by every field caption so
    /// an ETH futures card never reads "CFD". Empty = aggregate view.
    readonly property string marketLabel: {
        if ("cfd" === root.market) {
            return qsTr("CFD")
        }
        if ("futures" === root.market) {
            return qsTr("Futures")
        }
        if ("spot" === root.market) {
            return qsTr("Spot")
        }
        return ""
    }
    readonly property bool cfdOnly: "cfd" === root.market
    /// Futures-scoped card (the weekend ETH simulation). The paper ledger
    /// seeds every leg, so the card must report only the leg this engine
    /// trades or it would show three times the real paper balance.
    readonly property bool futuresOnly: "futures" === root.market
    /// The CFD leg settles in USD; the aggregate view has always been shown
    /// in USDT because the spot/futures legs are USDT-denominated.
    readonly property string equityUnit:
        root.cfdOnly && root.account && root.account.cfdCurrency.length > 0
        ? root.account.cfdCurrency
        : (root.cfdOnly ? "USD" : "USDT")
    /// True when this card's scope actually has a balance to show.
    readonly property bool anyPresent: root.account
        ? (root.cfdOnly ? root.account.cfdPresent
                        : root.futuresOnly ? root.account.futuresPresent
                        : (root.account.spotPresent || root.account.cfdPresent
                           || root.account.futuresPresent))
        : false

    readonly property double equity: !root.account ? 0.0
        : root.cfdOnly
          ? (root.account.cfdPresent ? root.account.cfdTotal : 0.0)
          : root.futuresOnly
            ? (root.account.futuresPresent ? root.account.futuresTotal : 0.0)
            : (root.account.spotPresent ? root.account.spotTotal : 0.0)
              + (root.account.cfdPresent ? root.account.cfdTotal : 0.0)
              + (root.account.futuresPresent ? root.account.futuresTotal : 0.0)
    readonly property double unrealised: !root.account ? 0.0
        : root.cfdOnly
          ? (root.account.cfdPresent ? root.account.cfdUnrealised : 0.0)
          : root.futuresOnly
            ? (root.account.futuresPresent
               ? root.account.futuresUnrealised : 0.0)
            : (root.account.cfdPresent ? root.account.cfdUnrealised : 0.0)
              + (root.account.futuresPresent
                 ? root.account.futuresUnrealised : 0.0)
    readonly property double marginUsed: !root.account ? 0.0
        : root.cfdOnly
          ? (root.account.cfdPresent ? root.account.cfdMargin : 0.0)
          : root.futuresOnly
            ? (root.account.futuresPresent
               ? root.account.futuresPositionMargin
                 + root.account.futuresOrderMargin
               : 0.0)
            : (root.account.cfdPresent ? root.account.cfdMargin : 0.0)
              + (root.account.futuresPresent
                 ? root.account.futuresPositionMargin
                   + root.account.futuresOrderMargin
                 : 0.0)

    /// `get_status` reports positions engine-wide, so a scoped card reads the
    /// market's filtered model instead. The count must be gated on the poll
    /// that supplies it — a fresh get_status reply must not make an absent
    /// get_positions reply read as "0 open". -1 renders as a dash.
    readonly property int openPositionCount: {
        if (!root.ready) {
            return -1
        }

        if (root.cfdOnly && root.controller.cfdPositions) {
            return root.controller.lastPositionsMs > 0
                   ? root.controller.cfdPositions.count
                   : -1
        }

        if (root.futuresOnly && root.controller.futuresPositions) {
            return root.controller.lastPositionsMs > 0
                   ? root.controller.futuresPositions.count
                   : -1
        }

        return root.controller.lastStatusMs > 0
               ? root.controller.openPositions
               : -1
    }

    /// Connected and polled, but this card's scope has no balance in the
    /// engine's reply: the dashes need an explanation instead of reading as
    /// a flat account.
    readonly property bool scopeMissing: root.ready && root.controller
        && root.controller.lastAccountMs > 0 && !root.anyPresent

    /// The engine reports its own mode in get_status. Until that reply lands,
    /// the card's configured title is the only trustworthy identity: a
    /// secondary controller still carries the persisted paper flag even while
    /// it is attaching to the live port.
    readonly property bool modeKnown: root.controller
        && root.controller.lastStatusMs > 0
        && root.controller.mode.length > 0
    readonly property string effectiveTitle:
        root.preferTitle ? root.title
        : (root.modeKnown ? root.controller.mode.toUpperCase() : root.title)
    readonly property string effectiveTone:
        root.preferTitle ? root.tone
        : (root.modeKnown ? root.controller.mode : root.tone)
    readonly property string effectiveEndpoint:
        root.controller && root.controller.endpoint.length > 0
        ? root.controller.endpoint : root.endpoint

    readonly property string statusText: {
        if (!root.controller) {
            return qsTr("No controller")
        }
        if (root.ready) {
            return qsTr("Connected")
        }
        if (root.controller.connectionState === EngineController.Connecting) {
            return qsTr("Connecting…")
        }
        return qsTr("Not running")
    }

    implicitHeight: body.implicitHeight + 2 * Style.pad
    radius: Style.radius
    color: Style.contentBackground
    border.width: 1
    border.color: root.ready ? Style.separator : Style.disabledBorder

    ColumnLayout {
        id: body

        anchors.fill: parent
        anchors.margins: Style.pad
        spacing: Style.gapSmall

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            StatusPill {
                text: root.effectiveTitle
                tone: root.effectiveTone
                compact: true
            }

            // Scope tag: the dashboard's cards are CFD-only while the gold
            // desk is the only active business line. Uppercase because the
            // engine's market identifiers are lowercase.
            SelectableText {
                visible: root.market.length > 0
                text: root.market.toUpperCase()
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            SelectableText {
                text: root.statusText
                color: root.ready ? Style.success : Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            Item { Layout.fillWidth: true }

            MacButton {
                text: qsTr("History")
                onClicked: root.historyRequested()
            }

            SelectableText {
                text: root.effectiveEndpoint
                color: Style.tertiaryText
                font.pixelSize: 10
            }
        }

        GridLayout {
            Layout.fillWidth: true
            columns: 2
            columnSpacing: Style.gapLarge
            rowSpacing: Style.gapSmall

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: root.marketLabel.length > 0
                          ? qsTr("%1 equity").arg(root.marketLabel)
                          : qsTr("Equity (approx.)")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.anyPresent
                          ? ((root.cfdOnly || root.futuresOnly)
                             ? "%1 %2".arg(Format.money(root.equity))
                                         .arg(root.equityUnit)
                             : "≈ %1 USDT".arg(Format.money(root.equity)))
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
                    text: qsTr("Unrealised PnL")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.anyPresent ? Format.signed(root.unrealised)
                                          : Format.dash
                    color: !root.anyPresent ? Style.secondaryText
                           : (root.unrealised >= 0 ? Style.upColor
                                                   : Style.downColor)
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
                    text: -1 === root.openPositionCount
                          ? Format.dash : String(root.openPositionCount)
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1

                SelectableText {
                    text: root.marketLabel.length > 0
                          ? qsTr("%1 margin used").arg(root.marketLabel)
                          : qsTr("Margin used")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.anyPresent ? Format.money(root.marginUsed)
                                          : Format.dash
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall
            visible: root.showFollow

            MacButton {
                id: followButton
                text: root.followEnabled ? qsTr("Following") : qsTr("Paused")
                primary: root.followEnabled
                onClicked: root.followToggled(!root.followEnabled)
            }

            SelectableText {
                text: qsTr("×%1").arg(root.lotMultiplier.toFixed(2))
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                font.family: Style.monoFamily
            }

            SelectableText {
                Layout.fillWidth: true
                text: root.followEnabled
                      ? qsTr("Follows simulated opens (global direction applies)")
                      : qsTr("Not following simulated opens")
                color: root.followEnabled ? Style.success : Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
                elide: Text.ElideRight
            }
        }

        // Reserve the follow-row height when the controls are absent (the SIM
        // card is the follow source and has no follow row). Without this
        // placeholder the SIM card is one MacButton row shorter than every
        // real-account card and the dashboard grid looks ragged. The bound
        // height follows the same MacButton that sets the visible row height.
        Item {
            Layout.fillWidth: true
            visible: !root.showFollow
            implicitHeight: followButton.implicitHeight
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                visible: !root.ready && root.hint.length > 0
                text: root.hint
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
                elide: Text.ElideRight
            }

            // A connected engine whose reply carries no balance for this
            // scope would otherwise show four unexplained dashes.
            SelectableText {
                Layout.fillWidth: true
                visible: root.scopeMissing
                text: root.marketLabel.length > 0
                      ? qsTr("The engine did not report a %1 balance yet.")
                            .arg(root.marketLabel)
                      : qsTr("The engine did not report a balance yet.")
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                elide: Text.ElideRight
            }

            FreshnessLabel {
                visible: root.ready
                lastUpdatedMs: root.controller
                               ? root.controller.lastAccountMs : 0
                prefix: qsTr("balances")
                warningAfterMs: 15000
            }
        }
    }
}
