import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Change the local vault password.
///
/// The vault is re-encrypted in place with a fresh salt/IV; the exchange
/// profile and every saved credential are preserved. The current password is
/// required so an unattended unlocked session cannot rotate the key silently.
Dialog {
    id: root

    property var account
    property string errorText: ""

    /// Center in the window overlay, not in the declaring page. SettingsPage
    /// is a Flickable whose content is much taller than the viewport, so
    /// parent-height centering put this dialog off-screen.
    parent: Overlay.overlay

    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    padding: Style.pad
    width: Math.min(parent ? parent.width - 2 * Style.pad : 440, 460)
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 2) : 0
    title: qsTr("Change password")

    background: Rectangle {
        radius: Style.radiusLarge
        color: Style.contentBackground
        border.width: 1
        border.color: Style.controlBorder
    }

    function clearFields() {
        currentField.text = ""
        newField.text = ""
        confirmField.text = ""
        root.errorText = ""
    }

    function submit() {
        if (!root.account) {
            return
        }
        // The service verifies the current password, re-encrypts the vault
        // and returns false with lastError on any failure.
        if (root.account.changePassword(currentField.text, newField.text,
                                        confirmField.text)) {
            root.close()
        } else {
            root.errorText = root.account.lastError
        }
    }

    onOpened: {
        root.clearFields()
        currentField.forceActiveFocus()
    }
    onClosed: root.clearFields()

    contentItem: ColumnLayout {
        spacing: Style.gapSmall

        SelectableText {
            Layout.fillWidth: true
            text: qsTr("Changing the password re-encrypts the local vault. Your Gate.io API key, secret and profile are kept. Minimum 8 characters.")
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }

        SelectableText {
            text: qsTr("Current password")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
        }
        MacTextField {
            id: currentField
            Layout.fillWidth: true
            echoMode: TextInput.Password
            placeholderText: qsTr("current vault password")
            onAccepted: newField.forceActiveFocus()
        }

        SelectableText {
            text: qsTr("New password")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
        }
        MacTextField {
            id: newField
            Layout.fillWidth: true
            echoMode: TextInput.Password
            placeholderText: qsTr("at least 8 characters")
            onAccepted: confirmField.forceActiveFocus()
        }

        SelectableText {
            text: qsTr("Confirm new password")
            color: Style.labelText
            font.pixelSize: Style.fontSizeSmall
        }
        MacTextField {
            id: confirmField
            Layout.fillWidth: true
            echoMode: TextInput.Password
            placeholderText: qsTr("repeat the new password")
            onAccepted: root.submit()
        }

        SelectableText {
            Layout.fillWidth: true
            visible: root.errorText.length > 0
            text: root.errorText
            color: Style.danger
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }
    }

    footer: RowLayout {
        spacing: Style.gapSmall

        Item { Layout.fillWidth: true }

        MacButton {
            text: qsTr("Cancel")
            onClicked: root.reject()
        }

        MacButton {
            text: qsTr("Change password")
            primary: true
            onClicked: root.submit()
        }
    }
}
