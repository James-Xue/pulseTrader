import QtQuick

// Test-only stand-in for the C++ Pulse.Client EngineController type. The enum
// values mirror pulse::client::EngineController::ConnectionState; ProfilePage
// only reads the constants, so a QML enum stub is enough to load the real page
// under a standalone qmltestrunner process (which has no C++ QML plugin).
QtObject {
    enum ConnectionState { Disconnected, Connecting, Ready }
}
