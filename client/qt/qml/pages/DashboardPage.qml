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
            }

            AccountSnapshotCard {
                Layout.fillWidth: true
                controller: root.paperController
                market: "cfd"
                title: qsTr("PAPER")
                tone: "paper"
                endpoint: "127.0.0.1:8082"
                hint: qsTr("Start the paper engine from Settings or run ./run.sh paper.")
            }
        }

        Item { Layout.fillHeight: true }
    }
}
