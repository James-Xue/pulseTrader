import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// One engine's account at a glance: equity, unrealised PnL, open positions
/// and margin used. The dashboard renders two of these side by side, live and
/// paper, both read-only.
///
/// Presence is explicit: a disconnected engine shows dashes, never 0.00, so
/// "no paper engine running" cannot be mistaken for "a flat paper account".
Rectangle {
    id: root

    property var controller
    /// Fallback identity while the engine has not reported its own mode.
    property string title: qsTr("LIVE")
    property string tone: "live"
    /// Fallback endpoint while disconnected.
    property string endpoint: "127.0.0.1:8081"
    /// One line telling the operator how to start this engine.
    property string hint: ""

    readonly property var account: root.controller
                                   ? root.controller.accountModel : null
    readonly property bool ready: root.controller
        && root.controller.connectionState === EngineController.Ready
    readonly property bool anyPresent: root.account
        ? (root.account.spotPresent || root.account.cfdPresent
           || root.account.futuresPresent)
        : false

    readonly property double equity: !root.account ? 0.0
        : (root.account.spotPresent ? root.account.spotTotal : 0.0)
          + (root.account.cfdPresent ? root.account.cfdTotal : 0.0)
          + (root.account.futuresPresent ? root.account.futuresTotal : 0.0)
    readonly property double unrealised: !root.account ? 0.0
        : (root.account.cfdPresent ? root.account.cfdUnrealised : 0.0)
          + (root.account.futuresPresent ? root.account.futuresUnrealised : 0.0)
    readonly property double marginUsed: !root.account ? 0.0
        : (root.account.cfdPresent ? root.account.cfdMargin : 0.0)
          + (root.account.futuresPresent
             ? root.account.futuresPositionMargin
               + root.account.futuresOrderMargin
             : 0.0)

    /// The engine reports its own mode in get_status. Until that reply lands,
    /// the card's configured title is the only trustworthy identity: a
    /// secondary controller still carries the persisted paper flag even while
    /// it is attaching to the live port.
    readonly property bool modeKnown: root.controller
        && root.controller.lastStatusMs > 0
        && root.controller.mode.length > 0
    readonly property string effectiveTitle:
        root.modeKnown ? root.controller.mode.toUpperCase() : root.title
    readonly property string effectiveTone:
        root.modeKnown ? root.controller.mode : root.tone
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

            SelectableText {
                text: root.statusText
                color: root.ready ? Style.success : Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            Item { Layout.fillWidth: true }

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
                    text: qsTr("Equity (approx.)")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.anyPresent ? "≈ %1 USDT".arg(
                              Format.money(root.equity)) : Format.dash
                    color: Style.text
                    font.pixelSize: 18
                    font.weight: Font.DemiBold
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
                    font.pixelSize: 18
                    font.weight: Font.DemiBold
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
                    text: root.ready && root.controller.lastStatusMs > 0
                          ? String(root.controller.openPositions) : Format.dash
                    color: Style.text
                    font.pixelSize: 18
                    font.weight: Font.DemiBold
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
                    text: root.anyPresent ? Format.money(root.marginUsed)
                                          : Format.dash
                    color: Style.text
                    font.pixelSize: 18
                    font.weight: Font.DemiBold
                    font.family: Style.monoFamily
                }
            }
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
