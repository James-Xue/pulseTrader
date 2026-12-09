import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Modal confirmation for an irreversible action.
///
/// The Basic Controls style has no usable dialog chrome, and the two dialogs
/// that existed before each grew their own footer. This one fixes the shape:
/// Escape or the Cancel button closes without acting, and only the explicit
/// confirm button emits `confirmed`.
Dialog {
    id: root

    /// Body text under the title.
    property string message: ""
    property string confirmText: qsTr("Confirm")
    property string cancelText: qsTr("Cancel")
    /// Filled red confirm button for sign-out, stop, delete and similar.
    property bool destructive: false

    signal confirmed()

    /// Center in the window overlay, not in the declaring page. Several
    /// callers live inside a Flickable whose content is taller than the
    /// viewport; parent-height centering then placed the dialog off-screen.
    parent: Overlay.overlay

    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    padding: Style.pad
    width: Math.min(parent ? parent.width - 2 * Style.pad : 420, 440)
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 2) : 0

    background: Rectangle {
        radius: Style.radiusLarge
        color: Style.contentBackground
        border.width: 1
        border.color: Style.controlBorder
    }

    /// Sizing is explicit rather than content-derived: a wrapping TextEdit
    /// whose implicitHeight feeds the Dialog's implicitHeight creates a
    /// binding loop through availableWidth. Roughly 52 characters per line at
    /// the body font size keeps the estimate honest for the short
    /// consequence sentences this dialog is used for.
    readonly property real messageHeight:
        Math.max(36, Math.ceil(root.message.length / 52)
                      * (Style.fontSize + 8))

    contentItem: Item {
        implicitWidth: 380
        implicitHeight: root.messageHeight

        SelectableText {
            anchors.fill: parent
            text: root.message
            color: Style.secondaryText
            font.pixelSize: Style.fontSize
            wrapMode: TextEdit.Wrap
        }
    }

    footer: RowLayout {
        spacing: Style.gapSmall

        Item { Layout.fillWidth: true }

        MacButton {
            text: root.cancelText
            onClicked: root.reject()
        }

        MacButton {
            text: root.confirmText
            primary: !root.destructive
            destructive: root.destructive
            onClicked: {
                root.accept()
                root.confirmed()
            }
        }
    }
}
