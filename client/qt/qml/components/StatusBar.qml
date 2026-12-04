import QtQuick
import Pulse.Client

/// Connection state, engine identity and data age, rendered as one line.
///
/// The old version collapsed three transport states into "connected" and
/// "disconnected", so a retry looked like a dead engine. It also carried the
/// only paper badge in the whole app. This version:
/// 1. names all four states (Connected / Connecting / Reconnecting /
///    Disconnected) from the same source the pages poll,
/// 2. shows the mode as a tone-coloured pill with the control endpoint,
/// 3. shows the age of the last successful status poll, so a live-looking
///    dashboard cannot silently freeze.
Row {
    id: root

    property var controller
    /// Set once the first Ready arrived; afterwards a drop reads as
    /// "Reconnecting" rather than a first-connection "Disconnected".
    property bool everReady: false

    spacing: 8

    readonly property string mode: root.controller
        ? (root.controller.mode.length > 0
           ? root.controller.mode
           : (root.controller.paperMode ? "paper" : ""))
        : ""

    Connections {
        target: root.controller
        function onConnectionStateChanged() {
            if (root.controller
                && root.controller.connectionState === EngineController.Ready) {
                root.everReady = true
            }
        }
    }

    Rectangle {
        width: 8
        height: 8
        radius: 4
        anchors.verticalCenter: parent.verticalCenter
        color: {
            if (!root.controller) {
                return Style.tertiaryText
            }
            if (root.controller.connectionState === EngineController.Ready) {
                return Style.success
            }
            if (root.controller.connectionState === EngineController.Connecting) {
                return Style.warning
            }
            return Style.danger
        }
    }

    SelectableText {
        anchors.verticalCenter: parent.verticalCenter
        text: {
            if (!root.controller) {
                return qsTr("no controller")
            }
            if (root.controller.connectionState === EngineController.Ready) {
                return qsTr("Connected")
            }
            if (root.controller.connectionState === EngineController.Connecting) {
                return qsTr("Connecting…")
            }
            return root.everReady ? qsTr("Reconnecting…")
                                  : qsTr("Disconnected")
        }
        color: Style.secondaryText
        font.pixelSize: Style.fontSizeSmall
    }

    StatusPill {
        anchors.verticalCenter: parent.verticalCenter
        compact: true
        text: root.mode.toUpperCase()
        tone: root.mode
    }

    SelectableText {
        anchors.verticalCenter: parent.verticalCenter
        visible: root.controller && root.controller.endpoint.length > 0
        text: root.controller ? root.controller.endpoint : ""
        color: Style.tertiaryText
        font.pixelSize: 10
    }

    Rectangle {
        visible: root.controller && root.controller.tradingHalted
        width: haltedLabel.implicitWidth + 12
        height: 18
        radius: Style.radiusSmall
        anchors.verticalCenter: parent.verticalCenter
        color: Style.danger

        SelectableText {
            id: haltedLabel
            anchors.centerIn: parent
            text: qsTr("HALTED")
            color: "white"
            font.pixelSize: 10
            font.bold: true
        }
    }

    FreshnessLabel {
        anchors.verticalCenter: parent.verticalCenter
        lastUpdatedMs: root.controller ? root.controller.lastStatusMs : 0
        warningAfterMs: 8000
        prefix: qsTr("status")
    }

    SelectableText {
        anchors.verticalCenter: parent.verticalCenter
        visible: root.controller && root.controller.engineVersion.length > 0
        text: root.controller
              ? qsTr("v%1 · %2 · %3")
                    .arg(root.controller.engineVersion)
                    .arg(root.controller.network)
                    .arg(root.controller.activeMarket)
              : "—"
        color: Style.tertiaryText
        font.pixelSize: 10
    }
}
