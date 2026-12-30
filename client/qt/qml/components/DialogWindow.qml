import QtQuick
import QtQuick.Layouts
import QtQuick.Window
import Pulse.Client

/// Frameless top-level window for the client's auxiliary windows.
///
/// Qt's `Popup.Window` dialogs get native window decorations. Those controls
/// do not match the frameless main window, and double-clicking a native title
/// bar does not reliably maximize. This window reuses the main window's
/// frameless chrome pattern instead:
///   1. the same macOS traffic lights at the top-left (TrafficLights);
///   2. dragging the title bar via startSystemMove, only after the pointer
///      travels past a small threshold so double-click still fires;
///   3. double-click on the title bar toggles maximized/restored;
///   4. edge and corner resizing through WindowResizer.
///
/// It keeps the small part of the Popup API the existing dialogs rely on
/// (`open()`, `close()`, `opened`, `bringToFront()`), so call sites keep
/// working unchanged. Declare the dialog's body as ordinary children — they
/// are placed in the content area below the title bar.
Window {
    id: root

    flags: Qt.Window | Qt.FramelessWindowHint
    // Transparent so the rounded chrome below defines the visible shape; the
    // compositor composites the corners away (same as Main.qml).
    color: "transparent"
    visible: false
    width: 900
    height: 600
    minimumWidth: 480
    minimumHeight: 320

    /// The window that opened this dialog, used for transient stacking above
    /// its parent. Optional: a standalone dialog works without it.
    property var parentWindow: null
    transientParent: root.parentWindow ? root.parentWindow : null

    /// Popup-compatible open state. Call sites gate refresh timers and lazy
    /// loaders on `opened`.
    readonly property bool opened: root.visible

    /// Everything declared inside a DialogWindow.
    default property alias contentData: contentArea.data

    /// Show (or restore from minimized) and focus the window.
    function open() {
        if (root.visibility === Window.Minimized) {
            root.showNormal()
        }
        root.show()
        root.raise()
        root.requestActivate()
    }

    /// Bring the window back after it was minimized or sent behind another
    /// window. Kept for the dashboard's history-button path.
    function bringToFront() {
        if (root.visibility === Window.Minimized) {
            root.showNormal()
        }
        root.show()
        root.raise()
        root.requestActivate()
    }

    /// Escape closes through the same path as the dialog's Close button.
    /// A window-scoped Shortcut fires regardless of which child item holds
    /// focus, while `enabled` keeps it inert when the window is hidden or
    /// inactive. A focused child popup (e.g. MacComboBox's list) consumes
    /// Escape first, so the first press closes the popup and the next closes
    /// this window.
    Shortcut {
        sequence: "Esc"
        autoRepeat: false
        enabled: root.visible && root.active
        onActivated: root.close()
    }

    Rectangle {
        id: frame

        anchors.fill: parent
        color: Style.windowBackground
        radius: Style.windowRadius

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // -- Dialog title bar -------------------------------------------
            // An intentional dialog-only chrome layer, not a copy of
            // Main.qml's title bar: dialogs paint titleBarBackground and a
            // Style.text 13 px DemiBold title with 0.2 letter spacing, while
            // Main.qml (operator WIP) still draws on windowBackground with
            // secondaryText at 11 px. Only the traffic lights, drag-to-move
            // and double-click behaviour are shared with the main window.
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: Style.titleBarHeight
                color: Style.titleBarBackground
                // Owns the two upper corners of the window.
                topLeftRadius: Style.windowRadius
                topRightRadius: Style.windowRadius

                MouseArea {
                    id: titleBarMouse

                    anchors.fill: parent
                    acceptedButtons: Qt.LeftButton

                    /// Start a system move only after the pointer travels a
                    /// few pixels, otherwise the second click of a
                    /// double-click fights the compositor's move grab and
                    /// onDoubleClicked never fires (same rule as Main.qml).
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
                        if (root.visibility === Window.Maximized) {
                            root.showNormal()
                        } else {
                            root.showMaximized()
                        }
                    }
                }

                TrafficLights {
                    id: trafficLights

                    anchors.left: parent.left
                    anchors.leftMargin: 16
                    anchors.verticalCenter: parent.verticalCenter
                    target: root
                }

                Text {
                    anchors.left: trafficLights.right
                    anchors.leftMargin: 12
                    anchors.right: parent.right
                    anchors.rightMargin: 16
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.title
                    color: Style.text
                    font.pixelSize: Style.fontSize
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.2
                    elide: Text.ElideRight
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 1
                color: Style.separator
            }

            // Content area: callers lay out their body with anchors.fill on
            // the items placed here (margins are owned by each dialog).
            Item {
                id: contentArea

                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
            }
        }
    }

    // Hairline around the rounded chrome so the window stays defined against
    // a light wallpaper or another window, matching Main.qml.
    Rectangle {
        anchors.fill: parent
        radius: Style.windowRadius
        color: "transparent"
        border.width: 1
        border.color: Style.separator
        z: 2
    }

    // Edge and corner resize zones sit above the content so a click near a
    // border never lands in the dialog body.
    WindowResizer {
        anchors.fill: parent
        target: root
        z: 100
    }
}
