import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// Transport-level failure banner with recovery actions.
///
/// The banner used to bind one controller string that any unrelated success
/// cleared, and it offered no way to retry or dismiss. It now:
/// 1. renders whichever error source the shell composes (controller,
///    launcher, account) together with the time it arrived,
/// 2. stays until the operator dismisses it or a retry starts,
/// 3. offers an explicit Retry that refreshes every polled source.
Rectangle {
    id: root

    property string message: ""
    property string source: ""
    property string occurredAt: ""
    property bool canRetry: true

    signal retryRequested()
    signal dismissed()

    /// Local dismissal; a new message reopens the banner.
    property bool closed: false

    implicitHeight: 34
    color: Style.dangerSurface
    visible: root.message.length > 0 && !root.closed

    onMessageChanged: root.closed = false

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: Style.pad
        anchors.rightMargin: Style.gap
        spacing: Style.gapSmall

        Rectangle {
            width: 16
            height: 16
            radius: Style.radius
            color: Style.danger

            Text {
                anchors.centerIn: parent
                text: "!"
                color: "white"
                font.pixelSize: Style.fontSizeSmall
                font.bold: true
            }
        }

        SelectableText {
            Layout.fillWidth: true
            text: root.message
            color: Style.danger
            font.pixelSize: Style.fontSizeBody
            elide: Text.ElideRight
        }

        SelectableText {
            visible: root.source.length > 0 || root.occurredAt.length > 0
            text: {
                if (root.source.length > 0 && root.occurredAt.length > 0) {
                    return root.source + " · " + root.occurredAt
                }
                return root.source.length > 0 ? root.source : root.occurredAt
            }
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
        }

        MacButton {
            visible: root.canRetry
            text: qsTr("Retry")
            onClicked: root.retryRequested()
        }

        MacButton {
            text: qsTr("Dismiss")
            onClicked: {
                root.closed = true
                root.dismissed()
            }
        }
    }
}
