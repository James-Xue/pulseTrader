import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtTest
import Pulse.Client

/// ProfilePage auto-connect regression for vault auto-unlock (requirements #13,
/// #35).
///
/// The real ProfilePage.qml is loaded from the staged Pulse.Client test module.
/// Its AccountService, EngineLauncher, EngineController and monitor launcher
/// dependencies are QML stubs, so no vault, engine process or credential is
/// involved: "unlocked" is simply the account stub's property. The scenarios
/// mirror the startup shapes: a visible ProfilePage connects once (auto-unlock
/// makes it the initial StackLayout child), a hidden page does not connect,
/// and a manual unlock connects once and latches.
Item {
    id: root
    width: 900
    height: 620

    Component {
        id: harnessComponent
        Item {
            id: h
            width: 900
            height: 620

            property alias account: accountStub
            property alias launcher: launcherStub
            property alias engine: engineStub
            property alias monitorLauncher: monitorStub
            property alias stack: stack
            property alias profile: profile

            property int initialIndex: 0

            // Synthetic form values, clearly not credentials. No vault or
            // password is ever created by this QML test.
            QtObject {
                id: accountStub
                property bool unlocked: true
                property string profileNetwork: "mainnet"
                property string profileMarket: "spot"
                property string profileApiKey: "stub-api-key-not-a-secret"
                property string profileApiSecret: "stub-api-secret-not-a-secret"
                property string profileProxy: ""
                property string profileSymbols: "BTC_USDT, ETH_USDT"
                property var followAccounts: []
                property string lastError: ""
                property int saveCalls: 0
                property var saveArgs: []
                signal profileChanged()
                function saveProfile(network, market, apiKey, apiSecret, proxy, symbols) {
                    saveCalls += 1
                    saveArgs = [network, market, apiKey, apiSecret, proxy, symbols]
                    return true
                }
                function signOut() {}
            }

            QtObject {
                id: launcherStub
                property bool running: false
                property bool embedded: false
                property string lastError: ""
                property int startCalls: 0
                property int stopCalls: 0
                property var startArgs: []
                function start(apiKey, apiSecret, network, market, proxy, symbols, port, followAccounts) {
                    startCalls += 1
                    startArgs = [apiKey, apiSecret, network, market, proxy, symbols, port, followAccounts]
                    running = true
                    return true
                }
                function stop() { stopCalls += 1; running = false }
                function startPaperWithProxy(proxy) { return true }
                function startEthPaperWithProxy(proxy) { return true }
                function startEthMonitor(apiKey, apiSecret, network, proxy, port) { return true }
            }

            QtObject {
                id: engineStub
                property int connectionState: EngineController.Disconnected
                property bool paperMode: false
                property string paperProfile: "gold"
                property string lastError: ""
                property int connectCalls: 0
                property int disconnectCalls: 0
                property var connectArgs: []
                function connectToEngine(host, port, tls, token) {
                    connectCalls += 1
                    connectArgs = [host, port, tls, token]
                }
                function disconnectFromEngine() { disconnectCalls += 1 }
                function setPaperMode(enabled) { paperMode = enabled }
                function setPaperProfile(profile) { paperProfile = profile }
            }

            QtObject {
                id: monitorStub
                property bool running: false
                property string lastError: ""
                function startEthMonitor(apiKey, apiSecret, network, proxy, port) { return true }
            }

            StackLayout {
                id: stack
                anchors.fill: parent
                currentIndex: h.initialIndex
                Item { id: loginPageStub }
                ProfilePage {
                    id: profile
                    account: accountStub
                    launcher: launcherStub
                    engine: engineStub
                    monitorLauncher: monitorStub
                }
            }
        }
    }

    TestCase {
        id: tc
        name: "VaultAutoUnlockProfile"
        when: windowShown

        function test_01_startupVisibleAutoConnectsOnce() {
            const h = harnessComponent.createObject(root, { initialIndex: 1 })
            verify(h !== null)
            wait(250)
            compare(h.stack.currentIndex, 1)
            compare(h.profile.visible, true)
            compare(h.launcher.startCalls, 1)
            compare(JSON.stringify(h.launcher.startArgs),
                    JSON.stringify(["stub-api-key-not-a-secret",
                                    "stub-api-secret-not-a-secret",
                                    "mainnet", "spot", "",
                                    "BTC_USDT, ETH_USDT", 8081, []]))
            // The pre-unlocked profile is persisted as-is, never overwritten
            // with empty form fields.
            compare(h.account.saveCalls, 1)
            compare(JSON.stringify(h.account.saveArgs),
                    JSON.stringify(["mainnet", "spot",
                                    "stub-api-key-not-a-secret",
                                    "stub-api-secret-not-a-secret",
                                    "", "BTC_USDT, ETH_USDT"]))
            compare(h.engine.connectCalls, 1)
            compare(JSON.stringify(h.engine.connectArgs),
                    JSON.stringify(["127.0.0.1", 8081, false, ""]))
            compare(h.profile.connectRequested, true)
            compare(h.profile.autoConnectTried, true)
            h.destroy()
            wait(30)
        }

        function test_02_hiddenPageDoesNotAutoConnect() {
            const h = harnessComponent.createObject(root, { initialIndex: 0 })
            verify(h !== null)
            wait(250)
            compare(h.stack.currentIndex, 0)
            compare(h.profile.visible, false)
            compare(h.launcher.startCalls, 0)
            compare(h.engine.connectCalls, 0)
            compare(h.account.saveCalls, 0)
            compare(h.profile.connectRequested, false)
            compare(h.profile.autoConnectTried, false)
            h.destroy()
            wait(30)
        }

        function test_03_manualUnlockConnectsOnceAndLatches() {
            const h = harnessComponent.createObject(root, { initialIndex: 0 })
            verify(h !== null)
            wait(150)
            compare(h.profile.visible, false)
            compare(h.launcher.startCalls, 0)
            h.stack.currentIndex = 1
            wait(250)
            compare(h.profile.visible, true)
            compare(h.launcher.startCalls, 1)
            compare(h.engine.connectCalls, 1)
            compare(h.profile.connectRequested, true)
            compare(h.profile.autoConnectTried, true)
            // Hiding and showing the page again must not re-attach.
            h.stack.currentIndex = 0
            wait(100)
            h.stack.currentIndex = 1
            wait(200)
            compare(h.launcher.startCalls, 1)
            compare(h.engine.connectCalls, 1)
            compare(h.profile.autoConnectTried, true)
            h.destroy()
            wait(30)
        }
    }
}
