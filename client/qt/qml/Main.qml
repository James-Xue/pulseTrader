import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtCore
import Pulse.Client

/// Root window in a macOS-like shape.
///
/// The window is frameless so the sidebar, status toggles and window controls
/// can share a single chrome band. The three window buttons sit at the
/// top-left. Everything the native title bar used to provide is
/// reimplemented here: dragging
/// (startSystemMove), double-click to maximize, edge and corner resizing
/// (WindowResizer), and the three window buttons.
///
/// Three content states share the chrome: the local account forms while the
/// vault is locked, the exchange profile once it is unlocked, and the
/// dashboard shell when the control socket is Ready. The PULSE_CLIENT_HOST
/// auto-connect path skips the first two for captures and scripts.
ApplicationWindow {
    id: root

    width: 1100
    height: 720
    minimumWidth: 860
    minimumHeight: 560
    visible: true
    /// The mode is part of the window identity: a capture or a screenshot of
    /// this client should never be ambiguous about the account behind it.
    /// Before the first status reply a live/testnet engine has no known mode,
    /// so the suffix stays absent rather than claiming LIVE.
    title: root.engineMode.length > 0
           ? "pulseTrader · " + root.engineMode.toUpperCase()
           : "pulseTrader"
    // Transparent so the rounded chrome below defines the visible shape; the
    // compositor composites the four corners away.
    color: "transparent"
    flags: Qt.Window | Qt.FramelessWindowHint

    /// Capture-only theme overrides (`--light` / `--dark`) are transient:
    /// main.cpp sets this before flipping Style.dark for a screenshot, and the
    /// persistence binding below skips the write-back while it is true. A
    /// capture must never overwrite the operator's saved colour scheme.
    property bool captureThemeOverride: false

    /// Controls inherit this palette, so TextField/CheckBox/Switch follow the
    /// colour scheme instead of staying light in dark mode.
    palette.window: Style.windowBackground
    palette.windowText: Style.text
    palette.base: Style.controlBackground
    palette.alternateBase: Style.controlBackgroundHover
    palette.text: Style.text
    palette.button: Style.controlBackground
    palette.buttonText: Style.text
    palette.highlight: Style.accent
    palette.highlightedText: "white"
    palette.placeholderText: Style.tertiaryText
    palette.toolTipBase: Style.controlBackground
    palette.toolTipText: Style.text

    /// Show the shell as soon as a connection has been requested. The pages
    /// populate as the sockets come up; waiting for Ready kept the operator
    /// on the profile screen for the whole engine boot, and RpcClient's retry
    /// backoff briefly reports Disconnected — without the latch the shell
    /// would bounce back to the profile form between attempts.
    ///
    /// The latch is scoped to an UNLOCKED vault: signing out locks the vault
    /// and must return to the login page. Previously the latch outlived
    /// sign-out and stranded the operator on a dead dashboard with no way to
    /// unlock again short of restarting the app.
    /// Diagnostic timing for window-state changes (see the title bar /
    /// TrafficLights): the request timestamp is logged by the caller, this
    /// records when the platform actually delivered the new visibility.
    onVisibilityChanged: console.log("WINVIS", visibility, Date.now())

    readonly property bool showShell: engine.autoConnect
                                      || (accounts.unlocked
                                          && (profile.connectRequested
                                              || engine.connectionState !== EngineController.Disconnected))

    EngineController {
        id: engine
        objectName: "engineController"
    }

    /// Read-only mirror of the OTHER engine. The primary keeps its existing
    /// paper/live behaviour; this controller attaches to the opposite port so
    /// the dashboard can show both accounts at once. autoConnectEnabled=false
    /// keeps it out of the PULSE_CLIENT_HOST headless path.
    EngineController {
        id: secondaryEngine
        objectName: "secondaryEngineController"
        autoConnectEnabled: false
        // The mirror targets the OTHER engine. In the ETH weekend mode that
        // engine is the external LIVE monitor process on 8081 (not an
        // in-process stack), so this controller must dial a real socket even
        // though the primary paper engine uses local dispatchers.
        Component.onCompleted: setSocketTransport(true)
    }

    /// Port the mirror is attached to (0 = never attached this session).
    property int secondaryPort: 0

    readonly property int livePort: 8081
    readonly property int paperPort: 8082

    /// The two sides of the dashboard's account comparison. The primary
    /// engine is whichever mode the operator chose; the mirror is the other.
    readonly property var liveController: engine.paperMode ? secondaryEngine
                                                           : engine
    readonly property var paperController: engine.paperMode ? engine
                                                            : secondaryEngine

    /// Attach the mirror once the primary is ready. Re-attaches when the
    /// operator flips paper/live (the ports swap) and never runs in the login
    /// or profile state.
    function attachSecondaryEngine() {
        if (!root.showShell) {
            return
        }
        // Embedded paper mode normally has no live stack to mirror — unless
        // the ETH mode's external LIVE monitor is running. That monitor is
        // exactly the real account the dashboard shows beside the paper one.
        if (engine.paperMode && paperLauncher && paperLauncher.embedded
            && !(monitorLauncher && monitorLauncher.running)) {
            // No live stack to mirror. Drop a mirror left over from a monitor
            // that stopped, or it would reconnect to 8081 forever.
            if (root.secondaryPort !== 0) {
                secondaryEngine.disconnectFromEngine()
                root.secondaryPort = 0
            }
            return
        }
        if (engine.connectionState !== EngineController.Ready) {
            return
        }

        const port = engine.paperMode ? root.livePort : root.paperPort

        if (root.secondaryPort !== port) {
            secondaryEngine.disconnectFromEngine()
            root.secondaryPort = port
        }

        if (secondaryEngine.connectionState === EngineController.Disconnected) {
            secondaryEngine.connectToEngine("127.0.0.1", port, false, "")
        }
    }

    /// One-click weekend switch: gold CFD (live engine) → ETH futures (paper).
    ///
    /// Order matters:
    /// 1. Disarm the gold sim→real mirror FIRST. control.json survives the
    ///    engine stop; an armed mirror would point at a CFD stack that is
    ///    about to disappear.
    /// 2. Stop the live engine. The embedded GT runtime and the co-hosted
    ///    gold sim stop with it (operator decision: both stop on weekends).
    /// 3. Persist the ETH paper profile, start the embedded paper engine and
    ///    attach the primary controller to 8082.
    function switchToEthPaper() {
        if (!accounts || !launcher || !engine || !accounts.unlocked) {
            return false
        }

        // One atomic write flips both global directions AND every account
        // follow switch off: explicit per-member overrides win over the
        // globals, and a primary "live" entry missing from legacy files
        // defaults ON, so clearing the two globals alone would leave the gold
        // mirror armed when the client returns to gold. disarmMirror() only
        // returns true after the write landed and the effective state is off;
        // if anything is still armed, stop before killing the engine.
        if (!packControl.disarmMirror() || packControl.mirrorArmed) {
            return false
        }

        launcher.stop()
        engine.disconnectFromEngine()
        accountControllers.disconnectAll()

        engine.setPaperProfile("eth")
        engine.setPaperMode(true)

        if (!launcher.startEthPaperWithProxy(accounts.profileProxy)) {
            // Never persist a mode that failed to start: fall back to the
            // historical gold paper profile so the next Connect works.
            engine.setPaperMode(false)
            engine.setPaperProfile("gold")
            return false
        }

        // The real account card needs its own LIVE stack. The in-process slot
        // is the paper engine, so the monitor runs as a separate process on
        // 8081 with the real credentials (signal-only, no gold GT/sim). A
        // failure is non-fatal: the paper side still works and the LIVE card
        // shows the launcher error.
        monitorLauncher.startEthMonitor(accounts.profileApiKey,
                                        accounts.profileApiSecret,
                                        accounts.profileNetwork,
                                        accounts.profileProxy,
                                        8081)

        profile.connectRequested = true
        engine.connectToEngine("127.0.0.1", 8082, false, "")
        return true
    }

    /// Switch back to gold. The embedded GT runtime finalizes CPython when
    /// its engine stops and refuses a second start in the same process, so
    /// this restores the live preference and asks for a client restart
    /// instead of pretending the gold team will run again.
    function switchToGoldLive() {
        if (!launcher || !engine) {
            return
        }

        monitorLauncher.stop()
        launcher.stop()
        engine.disconnectFromEngine()
        engine.setPaperProfile("gold")
        engine.setPaperMode(false)
        goldRestartDialog.open()
    }

    ConfirmDialog {
        id: goldRestartDialog
        title: qsTr("Back to gold live")
        message: qsTr("The gold engine's GT runtime cannot restart in the same process, so the client must be closed and reopened. After unlocking, the saved gold profile starts the live engine (the mirror stays off until you re-enable it).")
        confirmText: qsTr("Close client")
        cancelText: qsTr("Later")
        onConfirmed: Qt.quit()
    }

    // ------------------------------------------------------------------
    // Startup gate: external orders
    //
    // [control] external_orders_enabled decides whether caller-authoritative
    // opens (GT/external runtime through open_order) are accepted. The engine
    // can restart with either value depending on the profile, and an armed
    // gate is a real risk increase, so the operator explicitly answers once
    // per client launch. The answer is authoritative: Enable arms it, Keep
    // off disarms it (Escape counts as Keep off — fail-safe).
    // ------------------------------------------------------------------
    property bool externalOrdersPrompted: false

    /// Operator answer to this launch's External orders prompt. Every real
    /// stack (primary and follower) shares the gate: all start closed and are
    /// armed or disarmed together. Remembering the answer here lets a follower
    /// that connects after the click receive the same state.
    property bool externalOrdersArmed: false

    /// Apply one External orders decision to the primary and every follower.
    /// The follower side also remembers the choice for stacks that connect
    /// later; the primary is re-armed on reconnect when this answer is true.
    function applyExternalOrders(enabled) {
        root.externalOrdersArmed = enabled
        if (!engine.paperMode
            && engine.connectionState === EngineController.Ready
            && !engine.externalOrdersInFlight
            && engine.externalOrdersEnabled !== enabled) {
            engine.setExternalOrdersEnabled(enabled)
        }
        if (!engine.paperMode && accountControllers) {
            accountControllers.setExternalOrdersEnabled(enabled)
        }
    }

    function maybePromptExternalOrders() {
        if (root.externalOrdersPrompted || engine.autoConnect
            || !accounts || !accounts.unlocked
            || !root.showShell
            || engine.connectionState !== EngineController.Ready) {
            return
        }
        root.externalOrdersPrompted = true
        externalOrdersDialog.open()
    }

    Connections {
        target: engine
        function onStatusChanged() { root.maybePromptExternalOrders() }
        function onConnectionStateChanged() {
            root.attachSecondaryEngine()
            root.maybePromptExternalOrders()
            if (!engine.paperMode
                && engine.connectionState === EngineController.Ready) {
                accountControllers.connectAll()
                // Re-apply a session "Enable" answer after a reconnect; a
                // "Keep off" answer leaves externalOrdersArmed false.
                if (root.externalOrdersArmed
                    && !engine.externalOrdersInFlight
                    && !engine.externalOrdersEnabled) {
                    engine.setExternalOrdersEnabled(true)
                }
            } else if (engine.connectionState === EngineController.Disconnected) {
                accountControllers.disconnectAll()
            }
        }
    }

    /// Keep the follower controllers in step with the vault's bound accounts:
    /// sync on every unlock/profile/account change, attach once the primary
    /// engine is Ready, detach on sign-out.
    Connections {
        target: accounts
        function onProfileChanged() {
            accountControllers.sync(accounts.followAccounts)
            if (root.showShell && !engine.paperMode
                && engine.connectionState === EngineController.Ready) {
                accountControllers.connectAll()
            }
        }
    }

    ConfirmDialog {
        id: externalOrdersDialog
        title: qsTr("External orders")
        message: engine.externalOrdersEnabled
                 ? qsTr("External orders are currently ENABLED on the primary account. Keep them enabled for every real account (primary and followers) for this session?")
                 : qsTr("External orders are currently OFF. Caller-sized opens from the GT/external runtime are refused on every real account (primary and followers). Enable them for this session?")
        confirmText: engine.externalOrdersEnabled
                     ? qsTr("Keep enabled")
                     : qsTr("Enable")
        cancelText: engine.externalOrdersEnabled
                    ? qsTr("Disable")
                    : qsTr("Keep off")
        onConfirmed: {
            root.applyExternalOrders(true)
        }
        onRejected: {
            // Escape and the cancel button both land here. Leaving an armed
            // gate after the operator dismissed the prompt would be the
            // unsafe direction, so the dismissal disarms primary and every
            // follower together.
            root.applyExternalOrders(false)
        }
    }

    Connections {
        target: monitorLauncher
        function onRunningChanged() { root.attachSecondaryEngine() }
    }

    onShowShellChanged: {
        if (!root.showShell) {
            secondaryEngine.disconnectFromEngine()
            root.secondaryPort = 0
            accountControllers.disconnectAll()
        }
    }

    // The Settings page toggles the red-up / green-up convention; every page
    // reads Style.upColor / downColor, so one binding flips the whole UI.
    Binding {
        target: Style
        property: "redUp"
        value: engine.redUp
    }

    /// Engine identity used by the chrome. Before the first status reply the
    /// persisted mode is the best available answer; once the engine answers,
    /// its own `mode` field wins (it also distinguishes testnet).
    readonly property string engineMode: engine.connectionState === EngineController.Ready
                                         ? engine.mode
                                         : (engine.paperMode ? "paper" : "")

    // Mode is a global design token so the sidebar selection, page-header
    // pills and window title cannot disagree with each other.
    Binding {
        target: Style
        property: "mode"
        value: root.engineMode
    }

    /// One error surface for the three possible sources. A failed launch used
    /// to be invisible in the shell, and each source used to overwrite the
    /// others. Launcher wins because a dead process explains every following
    /// socket error.
    readonly property string bannerMessage: launcher.lastError.length > 0
                                           ? launcher.lastError
                                           : (accounts.lastError.length > 0
                                              ? accounts.lastError
                                              : engine.lastError)
    readonly property string bannerSource: launcher.lastError.length > 0
                                          ? qsTr("engine launcher")
                                          : (accounts.lastError.length > 0
                                             ? qsTr("account")
                                             : qsTr("control socket"))
    /// refreshAll() cannot repair a dead engine process or a vault error, so
    /// only a control-socket failure offers Retry.
    readonly property bool bannerCanRetry: launcher.lastError.length === 0
                                           && accounts.lastError.length === 0
    property string bannerTime: ""

    onBannerMessageChanged: root.bannerTime = root.bannerMessage.length > 0
                                             ? Qt.formatTime(new Date(), "hh:mm:ss")
                                             : ""

    /// Local account vault and the engine process the client owns. Both are
    /// destroyed with the window, and the launcher stops the engine in its
    /// destructor.
    AccountService {
        id: accounts
    }

    EngineLauncher {
        id: launcher
    }

    /// Owns a paper engine the client starts itself. Kept separate from
    /// `launcher` because each EngineLauncher owns at most one process, and
    /// running live + paper together is the point of the dual dashboard.
    EngineLauncher {
        id: paperLauncher
    }

    /// ETH weekend mode: the real-account monitor runs as its own process
    /// because the in-process slot hosts the ETH paper engine. It exposes the
    /// real futures account on 8081 so the dashboard keeps its LIVE card.
    EngineLauncher {
        id: monitorLauncher
    }

    /// Mirror-gate file bridge for the weekend ETH switch. Disarming the gold
    /// sim→real mirror is the first step of the switch: the control file
    /// survives the engine stop, so leaving it armed would keep the gold
    /// executor pointed at a live account that no longer has a CFD stack.
    PackControl {
        id: packControl
    }

    /// One EngineController per bound follower Gate account ([[real_accounts]]).
    /// Synced from the vault's follower list; connects when the primary engine
    /// is Ready in live mode.
    AccountControllers {
        id: accountControllers
    }

    /// Local market-data server for downstream consumers (the gold-trader
    /// bot). It listens on loopback only and polls the engine's control
    /// socket through its own RpcClient, so it stays independent of the UI's
    /// polling and lives as long as the window does.
    DataServer {
        id: dataServer
    }

    /// Colour scheme persistence. Style is a singleton, so the value is copied
    /// in at startup and written back whenever the toggle flips it. The stored
    /// default is dark; a user who picks light keeps that choice across runs.
    Settings {
        id: appearance
        category: "appearance"
        property bool dark: true
    }

    /// Sidebar width preference, persisted under [ui] alongside the engine
    /// mode so one INI group owns the window-level choices.
    Settings {
        id: uiSettings
        category: "ui"
        property bool sidebarCollapsed: false
    }

    Connections {
        target: Style
        function onDarkChanged() {
            // Only an operator toggle persists; capture overrides are transient.
            if (!root.captureThemeOverride) {
                appearance.dark = Style.dark
            }
        }
    }

    // Resize zones sit above the content so a click near an edge never lands
    // in a page.
    WindowResizer {
        anchors.fill: parent
        target: root
        z: 100
    }

    // Keyboard shortcuts. Every sequence comes from ShortcutRegistry so the
    // Settings page can rebind it; an empty binding disables the action.
    // `capturing` mutes the whole set while a new combination is recorded.
    // Page actions require the shell; theme and language also work on the
    // login/profile screens.
    readonly property bool shortcutsActive: root.showShell
                                            && !ShortcutRegistry.capturing

    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.dashboard"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 0
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.positions"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 1
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.orders"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 2
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.signals"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 3
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.market"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 4
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.gold"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 5
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.team"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 6
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.accounts"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 7
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["nav.settings"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 8
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["app.openSettings"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = 8
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["app.toggleSidebar"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: uiSettings.sidebarCollapsed = !uiSettings.sidebarCollapsed
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["app.nextPage"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = (pages.currentIndex + 1) % 9
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["app.previousPage"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: pages.currentIndex = (pages.currentIndex + 8) % 9
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["data.refresh"] || ""
        enabled: root.shortcutsActive && sequence.length > 0
        onActivated: {
            engine.refreshAll()
            engine.fetchTradeHistory()
        }
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["view.toggleTheme"] || ""
        enabled: !ShortcutRegistry.capturing && sequence.length > 0
        onActivated: Style.dark = !Style.dark
    }
    Shortcut {
        sequence: ShortcutRegistry.bindings["view.toggleLanguage"] || ""
        enabled: !ShortcutRegistry.capturing && sequence.length > 0
        onActivated: Translator.language = "zh" === Translator.language ? "en" : "zh"
    }

    // Hairline around the rounded chrome so the window stays defined against a
    // light wallpaper or another window. A plain Rectangle takes no input, so
    // it does not block clicks.
    Rectangle {
        anchors.fill: parent
        radius: Style.windowRadius
        color: "transparent"
        border.width: 1
        border.color: Style.separator
        z: 2
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // -- Title bar ------------------------------------------------------
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: Style.titleBarHeight
            color: Style.windowBackground
            // Owns the two upper corners of the window.
            topLeftRadius: Style.windowRadius
            topRightRadius: Style.windowRadius

            MouseArea {
                id: titleBarMouse

                anchors.fill: parent
                acceptedButtons: Qt.LeftButton

                /// Start a system move only after the pointer actually
                /// travels a few pixels. Calling startSystemMove() on every
                /// press (the previous behaviour) hands the pointer to the
                /// compositor immediately: the second click of a double-click
                /// then fights the compositor's move grab, the window freezes
                /// for a second or more, and onDoubleClicked may never fire.
                property point pressPoint
                property bool moving: false

                onPressed: (mouse) => {
                    titleBarMouse.pressPoint = Qt.point(mouse.x, mouse.y)
                    titleBarMouse.moving = false
                }

                onPositionChanged: (mouse) => {
                    if (!pressed || titleBarMouse.moving) {
                        return
                    }
                    if (Math.abs(mouse.x - titleBarMouse.pressPoint.x)
                            + Math.abs(mouse.y - titleBarMouse.pressPoint.y) > 4) {
                        titleBarMouse.moving = true
                        root.startSystemMove()
                    }
                }

                onDoubleClicked: {
                    console.log("WINDBL req", Date.now())
                    if (root.visibility === Window.Maximized) {
                        root.showNormal()
                    } else {
                        root.showMaximized()
                    }
                    console.log("WINDBL ret", Date.now())
                }
            }

            // Window controls follow the standard macOS order at the top-left
            // (requirement #14, 2026-12-30): red closes, yellow minimizes,
            // green maximizes/restores. Red triggers the close request that
            // the C++ TrayController turns into minimize-to-tray while a tray
            // is available. Declared after titleBarMouse so it stays on top
            // and receives clicks.
            TrafficLights {
                id: trafficLights

                anchors.left: parent.left
                anchors.leftMargin: 16
                anchors.verticalCenter: parent.verticalCenter
                target: root
            }

            // The title lives between the traffic lights and the right-hand
            // controls. Centring it over the whole bar let the right-aligned
            // status cluster paint over it once the cluster grew to ~540 px.
            Text {
                anchors.left: trafficLights.right
                anchors.leftMargin: 12
                anchors.right: controlsRow.left
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                text: root.title
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                font.weight: Font.DemiBold
                elide: Text.ElideRight
            }

            Row {
                id: controlsRow

                anchors.right: parent.right
                anchors.rightMargin: 14
                anchors.verticalCenter: parent.verticalCenter
                spacing: Style.gap

                StatusBar {
                    anchors.verticalCenter: parent.verticalCenter
                    controller: engine
                }

                LanguageToggle {
                    anchors.verticalCenter: parent.verticalCenter
                }

                ThemeToggle {
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 1
            color: Style.separator
        }

        ErrorBanner {
            Layout.fillWidth: true
            message: root.showShell ? root.bannerMessage : ""
            source: root.bannerSource
            occurredAt: root.bannerTime
            canRetry: root.bannerCanRetry
            onRetryRequested: engine.refreshAll()
        }

        // -- Login, profile or shell ---------------------------------------
        //
        // Three states, in order: the vault is locked → account forms; the
        // vault is unlocked but no engine is attached → exchange profile;
        // the control socket is Ready → dashboard shell. The PULSE_CLIENT_HOST
        // auto-connect path jumps straight to the shell for captures.
        StackLayout {
            id: content
            Layout.fillWidth: true
            Layout.fillHeight: true
            currentIndex: root.showShell ? 2 : (accounts.unlocked ? 1 : 0)

            LoginPage {
                id: login
                account: accounts
            }

            ProfilePage {
                id: profile
                account: accounts
                launcher: launcher
                engine: engine
                monitorLauncher: monitorLauncher
            }

            // -- Sidebar + pages --------------------------------------------
            RowLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 0

                Sidebar {
                    id: sidebar

                    Layout.preferredWidth: sidebar.collapsed
                                           ? Style.sidebarCollapsedWidth
                                           : Style.sidebarWidth
                    Layout.fillHeight: true
                    // Owns the lower-left corner.
                    bottomLeftRadius: Style.windowRadius
                    collapsed: uiSettings.sidebarCollapsed
                    currentIndex: pages.currentIndex
                    onSelected: function (index) { pages.currentIndex = index }
                    onToggleRequested: uiSettings.sidebarCollapsed =
                                       !uiSettings.sidebarCollapsed

                    // The width animation is driven by the Layout property,
                    // which is what the row actually reads.
                    Behavior on Layout.preferredWidth {
                        NumberAnimation {
                            duration: 160
                            easing.type: Easing.OutCubic
                        }
                    }
                }

                Rectangle {
                    Layout.preferredWidth: 1
                    Layout.fillHeight: true
                    color: Style.separator
                }

                // Owns the lower-right corner. The pages draw on the window
                // background so the white card surfaces stay distinguishable.
                Rectangle {
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    color: Style.windowBackground
                    bottomRightRadius: Style.windowRadius

                    StackLayout {
                        id: pages
                        objectName: "pagesStack"
                        anchors.fill: parent
                        // Land on the Dashboard: the operator opens the
                        // client to see the simulated and live accounts at a
                        // glance. Any later navigation (sidebar, Ctrl+N)
                        // assigns this property as usual.
                        currentIndex: 0

                        DashboardPage {
                            controller: engine
                            liveController: root.liveController
                            paperController: root.paperController
                            accountControllers: accountControllers
                            primaryAccountName: accounts.profileName
                            ethPaperActive: engine.paperMode
                                            && engine.paperProfile === "eth"
                            monitorLauncher: monitorLauncher
                            switchToEthPaper: root.switchToEthPaper
                            switchToGoldLive: root.switchToGoldLive
                            onExternalOrdersRequested: function(enabled) {
                                root.applyExternalOrders(enabled)
                            }
                        }
                        PositionsPage { controller: engine }
                        OrdersPage { controller: engine }
                        SignalsPage { controller: engine }
                        MarketPage { controller: engine }
                        GoldTradersPage {
                            controller: engine
                            dataServer: dataServer
                        }
                        TeamPage { controller: engine }
                        AccountsPage {
                            account: accounts
                            pack: packControl
                            controller: engine
                            accountControllers: accountControllers
                        }
                        SettingsPage {
                            controller: engine
                            account: accounts
                            launcher: launcher
                            paperLauncher: paperLauncher
                            paperController: root.paperController
                            dataServer: dataServer
                            /// Sign-out must go through the profile page's
                            /// signOut(), the only owner of the shell latch.
                            profile: profile
                        }
                    }
                }
            }
        }
    }

    Component.onCompleted: {
        // Restore the saved scheme before the first frame so the window does
        // not flash light before switching to dark.
        Style.dark = appearance.dark

        // Bind the data-server port and start engine polling. Deferred to
        // Component.onCompleted (rather than a constructor) so a bind failure
        // is reported through the component's own signals.
        dataServer.start()
        accountControllers.sync(accounts.followAccounts)
    }

    /// Transient clipboard confirmation, parented to the window overlay so it
    /// also appears above an open dialog. It never takes focus or input.
    Popup {
        id: copyToast

        parent: Overlay.overlay
        modal: false
        focus: false
        closePolicy: Popup.NoAutoClose
        padding: 0
        width: toastLabel.implicitWidth + 2 * Style.gap
        height: toastLabel.implicitHeight + 2 * Style.gapSmall
        x: parent ? Math.round((parent.width - width) / 2) : 0
        y: parent ? Math.round(parent.height - height - 72) : 0

        background: Rectangle {
            radius: Style.radius
            color: "#E6323236"
            border.width: 1
            border.color: Style.separator
        }

        contentItem: Text {
            id: toastLabel
            // Popup resizes its contentItem to the available area, so centre
            // the glyphs explicitly; anchors.centerIn alone would leave a
            // stretched Text with left-aligned content.
            width: parent ? parent.width : implicitWidth
            height: parent ? parent.height : implicitHeight
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            color: "white"
            font.pixelSize: Style.fontSizeSmall
        }

        enter: Transition {
            NumberAnimation { property: "opacity"; from: 0.0; to: 1.0; duration: 120 }
        }
        exit: Transition {
            NumberAnimation { property: "opacity"; from: 1.0; to: 0.0; duration: 180 }
        }

        Timer {
            id: toastTimer
            interval: 1400
            repeat: false
            onTriggered: copyToast.close()
        }

        function showCopied(chars) {
            toastLabel.text = qsTr("Copied %1 chars to clipboard").arg(chars)
            open()
            toastTimer.restart()
        }
    }

    Connections {
        target: ClipboardNotifier
        function onCopied(chars) { copyToast.showCopied(chars) }
    }
}
