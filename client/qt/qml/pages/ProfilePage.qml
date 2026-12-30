import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Exchange profile screen, shown after the local account is unlocked.
///
/// The exchange is fixed to Gate.io (the engine targets one exchange by
/// design); the profile selects the network and the market whose account the
/// engine should expose. Connect() persists the profile to the encrypted
/// vault, spawns the engine and attaches the RPC clients to its control
/// socket. The engine always runs with signal_only=true.
///
/// The form is taller than the content viewport at the 860x560 minimum window,
/// so the whole page lives in a Flickable: centred while it fits, scrollable
/// with a pinned top margin once it overflows.
Rectangle {
    id: root

    property var account
    property var launcher
    property var engine
    /// Owns the external ETH LIVE monitor process; the in-process slot hosts
    /// the paper engine, so the real-account stack needs its own launcher.
    property var monitorLauncher

    /// Live launches its own engine on 8081; paper attaches to the already
    /// running paper engine on 8082 (no launch, no credentials). The choice is
    /// persisted by EngineController (ui/paperMode).
    readonly property bool paperMode: root.engine ? root.engine.paperMode : false
    readonly property int controlPort: root.paperMode ? 8082 : 8081

    color: Style.windowBackground
    bottomLeftRadius: Style.windowRadius
    bottomRightRadius: Style.windowRadius

    // -- Selections ---------------------------------------------------------
    property int networkIndex: 0          // 0 = mainnet, 1 = testnet
    property int marketIndex: 0           // 0 = spot, 1 = futures, 2 = cfd

    readonly property bool testnet: root.networkIndex === 1
    readonly property var marketNames: ["spot", "futures", "cfd"]
    readonly property string network: root.testnet ? "testnet" : "mainnet"

    /// Gate.io testnet is futures-only: the engine's validator rejects spot
    /// and cfd instances there, so the market is pinned while testnet is on.
    readonly property string market: root.testnet
                                     ? "futures"
                                     : root.marketNames[Math.max(0, root.marketIndex)]

    readonly property bool starting: root.launcher
                                     && root.launcher.running
                                     && root.engine
                                     && root.engine.connectionState !== EngineController.Ready
    readonly property bool busy: root.starting
                                 || (root.engine
                                     && root.engine.connectionState === EngineController.Connecting)

    /// Auto-connect fires once per unlock when a saved profile exists, so the
    /// operator no longer has to click Connect after typing the password or
    /// after a vault auto-unlock on launch. Latched (never reset) on
    /// disconnect/sign-out so returning to this page does not re-attach; a
    /// failed attempt leaves the form visible.
    property bool autoConnectTried: false

    /// Once a connection has been requested the shell stays visible even
    /// while RpcClient backs off between retries: those retries briefly
    /// report Disconnected, which used to bounce the operator back to this
    /// page and made the engine boot look like a hang.
    property bool connectRequested: false

    /// Copy the decrypted profile into the form.
    ///
    /// This runs both when the page becomes visible and at construction:
    /// StackLayout instantiates every child at startup, so a manually locked
    /// vault still returns empty profile getters here and reloading on unlock
    /// saves the user from retyping the API key every session. With vault
    /// auto-unlock the profile is already decrypted before QML is created.
    function reloadProfile() {
        if (!root.account) {
            return
        }

        root.networkIndex = root.account.profileNetwork === "testnet" ? 1 : 0
        const index = root.marketNames.indexOf(root.account.profileMarket)
        root.marketIndex = index >= 0 ? index : 0
        keyField.text = root.account.profileApiKey
        secretField.text = root.account.profileApiSecret
        proxyField.text = root.account.profileProxy
        symbolsField.text = root.account.profileSymbols
    }

    /// Guarded one-shot auto-connect. Called from both Component.onCompleted
    /// and onVisibleChanged because the two startup shapes differ: with vault
    /// auto-unlock the vault is already unlocked and StackLayout makes this
    /// page its initial current child, so `visible` starts true and
    /// onVisibleChanged never fires. StackLayout sets non-current children
    /// visible=false, which also keeps the headless capture / PULSE_CLIENT_HOST
    /// shell path from auto-connecting while this page is off-screen.
    function maybeAutoConnect() {
        if (!root.visible
            || root.autoConnectTried
            || !root.engine
            || !root.account) {
            return
        }

        const ready = root.engine.connectionState === EngineController.Disconnected
            && (root.paperMode
                || (root.account.profileApiKey.length > 0
                    && root.account.profileApiSecret.length > 0))

        if (!ready) {
            return
        }

        root.autoConnectTried = true
        Qt.callLater(function() { root.connectNow() })
    }

    Component.onCompleted: {
        root.reloadProfile()
        root.maybeAutoConnect()
    }

    // Fired when the vault unlocks and this page replaces the login form.
    onVisibleChanged: {
        if (visible) {
            root.reloadProfile()
            root.maybeAutoConnect()
        }
    }

    // Fired when the profile is saved (and after unlock, in case visibility
    // changes in the same frame).
    Connections {
        target: root.account

        function onProfileChanged() {
            if (root.visible) {
                root.reloadProfile()
            }
        }
    }

    /// One-click setup for the gold data feed.
    ///
    /// The local data server serves XAUUSD/CFD, but the engine only creates the
    /// CFD feed and subscribes the watch list when the profile itself selects
    /// that market. This preset removes the manual three-field dance: mainnet,
    /// CFD and the XAUUSD watch symbol. Credentials and the proxy are left
    /// untouched; the values are persisted when Connect() saves the profile.
    function applyGoldPreset() {
        root.networkIndex = 0          // mainnet: CFD is not available on testnet
        root.marketIndex = 2           // cfd
        symbolsField.text = "XAUUSD"   // Gate TradFi gold, no underscore
    }

    /// Persist the profile, start the engine, then attach the RPC clients.
    /// Each step reports its own failure through the shared error line.
    function connectNow() {
        if (!root.account || !root.launcher || !root.engine) {
            return
        }

        if (root.paperMode) {
            // Embedded builds have no externally launched 8082 engine: start
            // a credential-free paper engine in this process. Standalone
            // builds attach only (the operator runs ./run.sh paper). The
            // proxy is needed for the public market-data feed; no credentials
            // exist in paper mode.
            if (root.launcher.embedded && !root.launcher.running) {
                // The persisted paper profile selects which full engine to
                // run: gold/CFD (historical) or the ETH futures simulation.
                const ethPaper = root.engine
                                 && root.engine.paperProfile === "eth"
                const started = ethPaper
                    ? root.launcher.startEthPaperWithProxy(
                          root.account.profileProxy)
                    : root.launcher.startPaperWithProxy(
                          root.account.profileProxy)

                if (!started) {
                    return
                }
            }

            // ETH mode also shows the real futures account. Start the
            // read-only LIVE monitor (separate process, 8081) when a live
            // credential exists; a failure leaves the paper side working and
            // surfaces through the LIVE card's hint.
            if (root.engine && root.engine.paperProfile === "eth"
                && root.monitorLauncher && !root.monitorLauncher.running
                && root.account.profileApiKey.length > 0) {
                root.monitorLauncher.startEthMonitor(
                    root.account.profileApiKey,
                    root.account.profileApiSecret,
                    root.account.profileNetwork,
                    root.account.profileProxy,
                    8081)
            }

            root.connectRequested = true
            root.engine.connectToEngine("127.0.0.1", root.controlPort, false, "")
            return
        }

        if (!root.account.saveProfile(root.network, root.market,
                                      keyField.text, secretField.text,
                                      proxyField.text, symbolsField.text)) {
            return
        }

        // Start first, then commit to the shell. `start()` is synchronous, so
        // the dashboard still appears the moment it returns; the difference
        // is that a failed start leaves the operator on this form, where
        // launcher.lastError is rendered, instead of latching a dashboard
        // that can never connect.
        if (!root.launcher.start(root.account.profileApiKey,
                                 root.account.profileApiSecret,
                                 root.network, root.market,
                                 root.account.profileProxy,
                                 root.account.profileSymbols,
                                 root.controlPort,
                                 root.account.followAccounts)) {
            return
        }

        root.connectRequested = true

        // The engine needs a moment to bind; RpcClient retries with backoff
        // until the socket accepts, so connecting now is safe.
        root.engine.connectToEngine("127.0.0.1", root.controlPort, false, "")
    }

    /// Detach from the running engine but keep the vault unlocked.
    ///
    /// This is the paper <-> mainnet switch: the shell disappears, this page
    /// returns with the saved profile, and the operator can pick the other
    /// mode and connect without retyping the vault password. Sign-out below
    /// is the stronger action that also locks the vault.
    function disconnectToProfile() {
        // Keep the one-shot auto-connect latched: becoming visible with a
        // saved profile must not immediately re-attach to the engine the
        // operator just detached from.
        root.autoConnectTried = true
        root.connectRequested = false
        if (root.launcher) {
            root.launcher.stop()
        }
        if (root.engine) {
            root.engine.disconnectFromEngine()
        }
    }

    /// Stop the engine and wipe the in-memory vault key.
    function signOut() {
        // Latch auto-connect before the disconnect: this page can become
        // visible for a frame while the sockets drop, and a reset flag there
        // would schedule connectNow() against the vault we are locking.
        root.autoConnectTried = true
        root.connectRequested = false
        if (root.launcher) {
            root.launcher.stop()
        }
        if (root.engine) {
            root.engine.disconnectFromEngine()
        }
        if (root.account) {
            root.account.signOut()
        }
    }

    readonly property string visibleError: {
        if (root.account && root.account.lastError.length > 0) {
            return root.account.lastError
        }
        if (root.launcher && root.launcher.lastError.length > 0) {
            return root.launcher.lastError
        }
        if (root.engine
            && root.engine.connectionState === EngineController.Disconnected) {
            return root.engine.lastError
        }
        return ""
    }

    // The page is taller than the window at the 860x560 minimum size (about
    // 672 px of form in a 521 px viewport), so a centred, non-scrolling column
    // pushed the heading and the only Sign out action off-screen.
    Flickable {
        id: scroller

        anchors.fill: parent
        contentWidth: width
        // True only while the form is taller than the viewport. It separates
        // the two layouts: centred with no scrolling when it fits, pinned and
        // scrollable with padding when it does not.
        readonly property bool overflowing: content.implicitHeight > scroller.height
        contentHeight: Math.max(content.implicitHeight
                                + (scroller.overflowing ? 2 * Style.pad : 0),
                                height)
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

        ColumnLayout {
            id: content

            // Centre only while the content fits; once it overflows, pin it to
            // the top padding so the heading is never above the window.
            x: Math.max(Style.pad, (scroller.width - width) / 2)
            y: scroller.overflowing
               ? Style.pad
               : Math.max(0, (scroller.height - content.implicitHeight) / 2)
            width: Math.min(scroller.width - 4 * Style.pad, 440)
            spacing: Style.gapLarge

            SelectableText {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Connect an exchange")
                color: Style.text
                font.pixelSize: Style.titleSize
                font.weight: Font.DemiBold
            }

            SelectableText {
                Layout.alignment: Qt.AlignHCenter
                text: root.paperMode
                      ? qsTr("Paper engine · 127.0.0.1:8082")
                      : qsTr("Gate.io · read-only monitor")
                color: Style.secondaryText
                font.pixelSize: Style.fontSize
            }

            // -- Profile form ---------------------------------------------------
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: form.implicitHeight + 2 * Style.pad
                radius: Style.radiusLarge
                color: Style.contentBackground
                border.width: 1
                border.color: Style.controlBorder

                ColumnLayout {
                    id: form
                    anchors.fill: parent
                    anchors.margins: Style.pad
                    spacing: Style.gap

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            Layout.preferredWidth: 88
                            text: qsTr("Mode")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacSegmentedControl {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 26
                            items: [qsTr("Live"), qsTr("Paper")]
                            currentIndex: root.paperMode ? 1 : 0
                            enabled: !root.busy
                            onActivated: function (index) {
                                if (root.engine) {
                                    if (index === 1) {
                                        // Choosing Paper by hand means the
                                        // historical gold profile; the ETH
                                        // weekend switch sets "eth" itself.
                                        root.engine.setPaperProfile("gold")
                                    }
                                    root.engine.setPaperMode(index === 1)
                                }
                            }
                        }
                    }

                    SelectableText {
                        Layout.leftMargin: 100
                        Layout.fillWidth: true
                        visible: root.paperMode
                        text: root.engine
                              && root.engine.paperProfile === "eth"
                              ? qsTr("ETH weekend simulation on 127.0.0.1:8082: ETH_USDT futures, five built-in strategies, 100 USDT simulated ledger. No real orders are placed.")
                              : qsTr("Paper engine on 127.0.0.1:8082. Standalone builds attach to the engine started with ./run.sh paper; embedded builds start a credential-free paper engine in this process. The GT team runs on the live profile's co-hosted sim account.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                        wrapMode: Text.WordWrap
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            Layout.preferredWidth: 88
                            text: qsTr("Exchange")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        SelectableText {
                            Layout.fillWidth: true
                            text: qsTr("Gate.io")
                            color: Style.text
                            font.pixelSize: Style.fontSize
                            font.weight: Font.DemiBold
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            Layout.preferredWidth: 88
                            text: qsTr("Network")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacSegmentedControl {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 26
                            items: [qsTr("Mainnet"), qsTr("Testnet")]
                            currentIndex: root.networkIndex
                            enabled: !root.paperMode && !root.busy
                            onActivated: function (index) { root.networkIndex = index }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        SelectableText {
                            Layout.preferredWidth: 88
                            text: qsTr("Market")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacSegmentedControl {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 26
                            items: [qsTr("Spot"), qsTr("Futures"), qsTr("CFD")]
                            currentIndex: root.testnet ? 1 : root.marketIndex
                            enabled: !root.paperMode && !root.testnet && !root.busy
                            onActivated: function (index) { root.marketIndex = index }
                        }
                    }

                    SelectableText {
                        Layout.leftMargin: 100
                        visible: root.testnet
                        text: qsTr("Gate.io testnet is futures-only.")
                        color: Style.tertiaryText
                        font.pixelSize: Style.fontSizeSmall
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: Style.gapSmall

                        SelectableText {
                            text: qsTr("API key")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacTextField {
                            id: keyField
                            Layout.fillWidth: true
                            enabled: !root.paperMode && !root.busy
                            // The key identifies the account rather than
                            // authorising it, but it is still masked by default so
                            // a screenshot or a passer-by cannot read it. The
                            // reveal switch below covers both fields.
                            echoMode: revealBox.checked ? TextInput.Normal
                                                        : TextInput.Password
                            placeholderText: qsTr("Gate.io API key")
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: Style.gapSmall

                        SelectableText {
                            text: qsTr("API secret")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacTextField {
                            id: secretField
                            Layout.fillWidth: true
                            enabled: !root.paperMode && !root.busy
                            echoMode: revealBox.checked ? TextInput.Normal
                                                        : TextInput.Password
                            placeholderText: qsTr("Gate.io API secret")
                            onAccepted: root.connectNow()
                        }
                    }

                    MacCheckBox {
                        id: revealBox
                        enabled: !root.paperMode && !root.busy
                        text: qsTr("Show API key and secret")
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: Style.gapSmall

                        SelectableText {
                            text: qsTr("Proxy (optional)")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacTextField {
                            id: proxyField
                            Layout.fillWidth: true
                            enabled: !root.paperMode && !root.busy
                            placeholderText: qsTr("http://127.0.0.1:7897")
                        }
                    }

                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: Style.gapSmall

                        SelectableText {
                            text: qsTr("Watch symbols")
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                        }

                        MacTextField {
                            id: symbolsField
                            Layout.fillWidth: true
                            enabled: !root.paperMode && !root.busy
                            placeholderText: qsTr("BTC_USDT, ETH_USDT, XAU_USDT")
                        }

                        SelectableText {
                            // The card has a fixed 440 px outer width, so the hint
                            // must take the column width (and wrap) instead of its
                            // own unwrapped implicit width — otherwise it overflows
                            // the card's right edge.
                            Layout.fillWidth: true
                            text: qsTr("Comma separated, streamed in the selected "
                                       + "market. Use names valid there — spot "
                                       + "XAUT_USDT, futures XAU_USDT, CFD XAUUSD.")
                            color: Style.tertiaryText
                            font.pixelSize: Style.fontSizeSmall
                            wrapMode: Text.WordWrap
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: Style.gap

                        // Account, market and watch list are otherwise three
                        // separate controls; the gold data feed only needs this one
                        // combination, so make it a single action.
                        MacButton {
                            text: qsTr("Gold preset")
                            enabled: !root.paperMode && !root.busy
                            ToolTip.visible: hovered
                            ToolTip.text: qsTr("Mainnet · CFD · XAUUSD")
                            onClicked: root.applyGoldPreset()
                        }

                        MacButton {
                            Layout.fillWidth: true
                            primary: true
                            enabled: !root.busy
                            text: root.paperMode
                                  ? (root.engine && root.engine.connectionState === EngineController.Connecting
                                     ? qsTr("Connecting…") : qsTr("Connect (paper)"))
                                  : (root.starting
                                     ? qsTr("Starting engine…")
                                     : (root.engine && root.engine.connectionState === EngineController.Connecting
                                        ? qsTr("Connecting…") : qsTr("Connect")))
                            onClicked: root.connectNow()
                        }
                    }
                }
            }

            SelectableText {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignHCenter
                visible: root.visibleError.length > 0
                text: root.visibleError
                color: Style.danger
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: Style.gap

                Item { Layout.fillWidth: true }

                MacButton {
                    text: qsTr("Sign out")
                    destructive: true
                    onClicked: signOutConfirm.open()
                }
            }

            SelectableText {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Keys are stored in an encrypted local vault (AES-256-GCM). "
                           + "The engine runs in signal-only mode and places no orders.")
                color: Style.tertiaryText
                font.pixelSize: Style.fontSizeSmall
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
            }
        }
    }

    /// Sign-out is destructive on both the connection and the vault, so it
    /// asks first exactly like the Settings page does.
    ConfirmDialog {
        id: signOutConfirm

        title: qsTr("Sign out?")
        message: qsTr("This stops the local engine and locks the account vault. Open exchange positions are not closed and remain visible in the Gate app.")
        confirmText: qsTr("Sign out")
        destructive: true

        onConfirmed: root.signOut()
    }
}
