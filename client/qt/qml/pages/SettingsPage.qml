import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Connection summary, polling controls and the sign-out action.
///
/// The connection itself is configured on the profile page before the engine
/// starts; this page only reports it and offers a clean shutdown (stop the
/// engine process, detach the sockets, wipe the vault key).
Flickable {
    id: root

    property var controller
    property var account
    property var launcher
    property var dataServer
    /// The profile page owns connectRequested; sign-out and the engine
    /// switch go through it so the shell latch is always released.
    property var profile
    /// Paper process owner and the controller attached to it (the dashboard's
    /// PAPER side).
    property var paperLauncher
    property var paperController

    readonly property bool paperAttached: root.paperController
        && root.paperController.connectionState === EngineController.Ready
    readonly property bool paperConnecting: root.paperController
        && root.paperController.connectionState === EngineController.Connecting
    readonly property string paperStateText: root.paperAttached
        ? qsTr("ATTACHED")
        : (root.paperConnecting ? qsTr("CONNECTING") : qsTr("NOT RUNNING"))
    readonly property string paperStateTone: root.paperAttached ? "success"
        : (root.paperConnecting ? "warning" : "neutral")
    readonly property string paperStateDetail: {
        if (root.paperAttached) {
            return qsTr("The dashboard SIM card is live.")
        }
        if (root.paperConnecting) {
            return qsTr("Waiting for the paper engine on 127.0.0.1:8082.")
        }
        if (root.paperLauncher && root.paperLauncher.running) {
            return qsTr("Started by this client; waiting for the control socket.")
        }
        return qsTr("Start it here or run ./run.sh paper.")
    }

    // The page content is taller than the 521 px viewport at the minimum
    // window; without a scroll container the action row (switch engine /
    // sign out) lands below the window edge and cannot be reached.
    contentWidth: width
    contentHeight: content.implicitHeight
    clip: true

    ColumnLayout {
    id: content
    width: root.width
    spacing: Style.gap

    PageHeader {
        Layout.fillWidth: true
        title: qsTr("Settings")
        subtitle: qsTr("Connection, data endpoints and display preferences")
    }

    // The spot-holdings preference is owned by EngineController (persisted as
    // [dashboard] spotHoldings) so the Dashboard switch and this page stay in
    // sync without a second copy of the setting.

    GridLayout {
        Layout.fillWidth: true
        Layout.margins: Style.pad
        columns: 2
        columnSpacing: Style.gap
        rowSpacing: Style.gap

        SelectableText { text: qsTr("Exchange"); color: Style.secondaryText; font.pixelSize: Style.fontSizeBody }
        SelectableText { text: qsTr("Gate.io"); color: Style.text; font.pixelSize: Style.fontSize }

        SelectableText { text: qsTr("Network"); color: Style.secondaryText; font.pixelSize: Style.fontSizeBody }
        SelectableText {
            text: root.account ? root.account.profileNetwork : "—"
            color: Style.text
            font.pixelSize: Style.fontSize
        }

        SelectableText { text: qsTr("Market"); color: Style.secondaryText; font.pixelSize: Style.fontSizeBody }
        SelectableText {
            text: root.account ? root.account.profileMarket : "—"
            color: Style.text
            font.pixelSize: Style.fontSize
        }

        SelectableText { text: qsTr("Engine process"); color: Style.secondaryText; font.pixelSize: Style.fontSizeBody }
        SelectableText {
            // In paper mode no local process is launched: the client attaches
            // to the team's engine. Reporting "stopped" there was technically
            // true and practically misleading.
            text: root.controller && root.controller.paperMode
                  ? (root.controller.connectionState === EngineController.Ready
                     ? qsTr("attached to the paper engine")
                     : qsTr("paper engine not attached"))
                  : (root.launcher && root.launcher.running
                     ? qsTr("running") : qsTr("stopped"))
            color: root.controller
                   && root.controller.connectionState === EngineController.Ready
                   ? Style.success
                   : (root.launcher && root.launcher.running
                      ? Style.success : Style.secondaryText)
            font.pixelSize: Style.fontSize
        }

        SelectableText { text: qsTr("Control socket"); color: Style.secondaryText; font.pixelSize: Style.fontSizeBody }
        RowLayout {
            spacing: Style.gapSmall

            SelectableText {
                text: qsTr("State: %1").arg(root.controller
                      ? (root.controller.connectionState === EngineController.Ready
                         ? qsTr("ready") : qsTr("not ready"))
                      : qsTr("no controller"))
                color: Style.secondaryText
                font.pixelSize: Style.fontSize
            }

            SelectableText {
                visible: root.controller && root.controller.endpoint.length > 0
                text: root.controller ? root.controller.endpoint : ""
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeBody
            }
        }
    }

    // -- Local account ------------------------------------------------------
    //
    // The vault password is local to this machine and protects the saved
    // Gate.io API credentials; changing it re-encrypts the vault in place.
    SectionCard {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad

        title: qsTr("Local account")
        subtitle: qsTr("Password for the encrypted vault on this machine")

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                text: root.account
                      ? qsTr("Vault user: %1").arg(root.account.username)
                      : qsTr("No local account")
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
            }

            MacButton {
                text: qsTr("Change password")
                enabled: root.account !== null && root.account !== undefined
                         && root.account.unlocked
                onClicked: changePasswordDialog.open()
            }
        }
    }

    // -- Paper engine -------------------------------------------------------
    //
    // The engine side already allows a live and a paper engine to run at the
    // same time (they take different lock files). This card owns the paper
    // process the client can start itself and reports whether the dashboard's
    // PAPER card is actually attached.
    SectionCard {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad

        title: qsTr("Paper engine")
        subtitle: qsTr("Simulated venue on 127.0.0.1:8082, beside the live engine.")

        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            StatusPill {
                compact: true
                text: root.paperStateText
                tone: root.paperStateTone
            }

            SelectableText {
                Layout.fillWidth: true
                text: root.paperStateDetail
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                elide: Text.ElideRight
            }

            MacButton {
                // The embedded build hosts live+sim in one process: the sim
                // stack already exists in live mode and the paper engine is
                // started from the profile page in paper mode. A separate
                // start/stop here would fight that single engine.
                visible: !(root.paperLauncher && root.paperLauncher.embedded)
                         && !root.paperAttached && !root.paperConnecting
                         && !(root.paperLauncher && root.paperLauncher.running)
                text: qsTr("Start paper engine")
                onClicked: if (root.paperLauncher) root.paperLauncher.startPaper()
            }

            MacButton {
                visible: !(root.paperLauncher && root.paperLauncher.embedded)
                         && root.paperLauncher && root.paperLauncher.running
                text: qsTr("Stop paper engine")
                destructive: true
                onClicked: if (root.paperLauncher) root.paperLauncher.stop()
            }
        }

        SelectableText {
            Layout.fillWidth: true
            visible: root.paperLauncher
                     && root.paperLauncher.lastError.length > 0
            text: root.paperLauncher ? root.paperLauncher.lastError : ""
            color: Style.danger
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("Uses trading.paper.toml; live credentials are never written for it. Closing the client stops an engine it started.")
            color: Style.tertiaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }
    }

    // -- Data server --------------------------------------------------------
    //
    // The local market-data endpoint for downstream consumers. It listens on
    // loopback only, so this card is the only place the operator sees whether
    // a bot is actually attached and whether the engine feed is live.
    Rectangle {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        Layout.preferredHeight: dataCard.implicitHeight + (Style.pad * 2)
        color: Style.controlBackground
        radius: Style.radius
        border.width: 1
        border.color: Style.separator

        ColumnLayout {
            id: dataCard
            anchors.fill: parent
            anchors.margins: Style.pad
            spacing: Style.gapSmall

            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gapSmall

                Rectangle {
                    width: 8
                    height: 8
                    radius: Style.radiusXSmall
                    color: !root.dataServer
                           ? Style.tertiaryText
                           : (root.dataServer.listening ? Style.success
                                                        : Style.danger)
                }

                SelectableText {
                    text: qsTr("Data server")
                    color: Style.text
                    font.pixelSize: Style.sectionTitleSize
                    font.weight: Font.DemiBold
                }

                Item { Layout.fillWidth: true }

                SelectableText {
                    text: !root.dataServer
                          ? qsTr("unavailable")
                          : (root.dataServer.listening
                             ? qsTr("listening on 127.0.0.1:%1").arg(root.dataServer.port)
                             : qsTr("stopped"))
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                }
            }

            GridLayout {
                Layout.fillWidth: true
                columns: 4
                columnSpacing: Style.gapLarge
                rowSpacing: 2

                SelectableText {
                    text: qsTr("Engine feed")
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.dataServer && root.dataServer.engineReady
                          ? qsTr("ready") : qsTr("waiting")
                    color: root.dataServer && root.dataServer.engineReady
                           ? Style.success : Style.warning
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: qsTr("Consumers")
                    color: Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                }
                SelectableText {
                    text: root.dataServer
                          ? qsTr("%1 / %2").arg(root.dataServer.connectedCount)
                                          .arg(root.dataServer.maxClients)
                          : "—"
                    color: Style.text
                    font.pixelSize: Style.fontSizeSmall
                }
            }

            SelectableText {
                Layout.fillWidth: true
                text: qsTr("XAUUSD · CFD · 1m · 500 candles · updates at 2 Hz")
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
                wrapMode: Text.WordWrap
            }

            // One row per attached consumer: the identity it presented in its
            // hello plus the last time any frame arrived from it.
            Column {
                Layout.fillWidth: true
                spacing: 2
                visible: root.dataServer && root.dataServer.connectedCount > 0

                Repeater {
                    model: root.dataServer ? root.dataServer.clients : []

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
                            text: modelData.strategy.length > 0
                                  ? modelData.strategy : qsTr("(no strategy)")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }
                        SelectableText {
                            text: qsTr("last seen %1").arg(
                                      Qt.formatTime(new Date(modelData.last_seen_ms),
                                                    "hh:mm:ss"))
                            color: Style.tertiaryText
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

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gap

        MacSwitch {
            id: holdingsSwitch
            text: qsTr("Alt-coin spot holdings")
            checked: root.controller ? root.controller.spotHoldingsEnabled : false
            onToggled: {
                if (root.controller) {
                    root.controller.setSpotHoldingsEnabled(checked)
                }
            }
        }

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("Prices every held coin with extra REST calls; turn off "
                       + "for faster balance updates.")
            color: Style.tertiaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: Text.WordWrap
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gap

        MacCheckBox {
            id: redUpCheck
            text: qsTr("Red = up, green = down")
            checked: root.controller ? root.controller.redUp : true
            onToggled: if (root.controller) root.controller.setRedUp(checked)
        }

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("Colours price direction and PnL for the Chinese convention; uncheck for green-up / red-down.")
            color: Style.tertiaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: Text.WordWrap
        }
    }

    Connections {
        target: root.controller

        function onSpotHoldingsEnabledChanged() {
            holdingsSwitch.checked = root.controller.spotHoldingsEnabled
        }

        function onRedUpChanged() {
            redUpCheck.checked = root.controller.redUp
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gap

        MacSwitch {
            id: pollingSwitch
            text: qsTr("Polling")
            checked: root.controller ? root.controller.pollingEnabled : true
            onToggled: if (root.controller) root.controller.setPollingEnabled(checked)
        }

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("Turning polling off freezes every page; ages in the headers keep counting so stale data stays obvious.")
            color: Style.tertiaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }
    }

    // -- Keyboard shortcuts ------------------------------------------------
    //
    // One row per action; Change opens the capture dialog and Reset restores
    // the default. The map itself lives in ShortcutRegistry, which Main.qml
    // binds its Shortcut objects to, so a rebind applies without a restart.
    SectionCard {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad

        title: qsTr("Keyboard shortcuts")
        subtitle: qsTr("Select Change, then press the new combination. Escape cancels.")

        Repeater {
            model: ShortcutRegistry.actions

            delegate: RowLayout {
                required property var modelData

                Layout.fillWidth: true
                spacing: Style.gapSmall

                SelectableText {
                    Layout.fillWidth: true
                    text: modelData.label
                    color: Style.text
                    font.pixelSize: Style.fontSize
                }

                Rectangle {
                    implicitWidth: Math.max(96, keyLabel.implicitWidth + 16)
                    implicitHeight: 24
                    radius: Style.radiusSmall
                    color: Style.controlBackgroundPressed
                    border.width: 1
                    border.color: Style.separator

                    SelectableText {
                        id: keyLabel

                        anchors.centerIn: parent
                        readonly property string sequence:
                            ShortcutRegistry.bindings[modelData.id] || ""
                        text: sequence.length > 0 ? sequence : qsTr("Disabled")
                        color: sequence.length > 0 ? Style.text
                                                   : Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                        font.family: Style.monoFamily
                    }
                }

                MacButton {
                    text: qsTr("Change")
                    onClicked: captureDialog.openFor(modelData)
                }

                MacButton {
                    visible: ShortcutRegistry.isOverridden(modelData.id)
                    text: qsTr("Reset")
                    onClicked: ShortcutRegistry.resetBinding(modelData.id)
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true

            Item { Layout.fillWidth: true }

            MacButton {
                visible: ShortcutRegistry.hasAnyOverride()
                text: qsTr("Reset all")
                onClicked: ShortcutRegistry.resetAll()
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gap

        Item { Layout.fillWidth: true }

        MacButton {
            text: qsTr("Switch engine…")
            onClicked: {
                if (root.profile) {
                    root.profile.disconnectToProfile()
                }
            }
        }

        MacButton {
            text: qsTr("Sign out…")
            destructive: true
            onClicked: signOutDialog.open()
        }
    }

    ShortcutCaptureDialog {
        id: captureDialog
    }

    ChangePasswordDialog {
        id: changePasswordDialog
        account: root.account
    }

    /// Sign-out is irreversible enough to ask once: it stops the engine and
    /// locks the vault. Open positions are explicitly called out because the
    /// exchange keeps them after the client goes away.
    ConfirmDialog {
        id: signOutDialog

        title: qsTr("Sign out?")
        message: qsTr("This stops the local engine, detaches the sockets and locks the account vault. Open exchange positions are not closed and remain visible in the Gate app.")
        confirmText: qsTr("Sign out")
        destructive: true

        onConfirmed: {
            if (root.profile) {
                root.profile.signOut()
                return
            }
            // Defensive fallback for hosts that instantiate this page without
            // a profile reference (tests, previews).
            if (root.launcher) {
                root.launcher.stop()
            }
            if (root.controller) {
                root.controller.disconnectFromEngine()
            }
            if (root.account) {
                root.account.signOut()
            }
        }
    }

    Item { Layout.fillHeight: true }
    }
}
