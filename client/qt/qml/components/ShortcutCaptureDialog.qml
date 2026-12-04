import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Records one key combination and stores it in ShortcutRegistry.
///
/// The dialog owns the keyboard while open: ShortcutRegistry.capturing turns
/// every global Shortcut off, so the combination being pressed is delivered
/// here instead of firing the action it is about to replace. Escape cancels;
/// a plain letter or Tab is rejected unless it comes with Ctrl/Alt/Meta or is
/// a function key, which keeps single-key typing from shadowing the UI.
Dialog {
    id: root

    property string actionId: ""
    property string actionLabel: ""
    property string preview: ""
    property string error: ""

    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    padding: Style.pad
    width: Math.min(parent ? parent.width - 2 * Style.pad : 460, 460)
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 2) : 0
    title: qsTr("Set shortcut — %1").arg(root.actionLabel)

    readonly property real bodyHeight: 96

    background: Rectangle {
        radius: Style.radiusLarge
        color: Style.contentBackground
        border.width: 1
        border.color: Style.controlBorder
    }

    contentItem: Item {
        implicitWidth: 400
        implicitHeight: root.bodyHeight

        ColumnLayout {
            anchors.fill: parent
            spacing: Style.gapSmall

            SelectableText {
                Layout.fillWidth: true
                text: qsTr("Press the new key combination. Escape cancels.")
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }

            Rectangle {
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Style.gapSmall
                implicitWidth: Math.max(120, previewLabel.implicitWidth + 28)
                implicitHeight: 36
                radius: Style.radiusSmall
                color: Style.controlBackgroundPressed
                border.width: 1
                border.color: root.error.length > 0 ? Style.danger
                                                    : Style.controlBorder

                SelectableText {
                    id: previewLabel
                    anchors.centerIn: parent
                    text: root.preview.length > 0 ? root.preview
                                                  : qsTr("Waiting for keys…")
                    color: root.preview.length > 0 ? Style.text
                                                   : Style.tertiaryText
                    font.pixelSize: Style.fontSizeLarge
                    font.family: Style.monoFamily
                }
            }

            SelectableText {
                Layout.fillWidth: true
                visible: root.error.length > 0
                text: root.error
                color: Style.danger
                font.pixelSize: Style.fontSizeSmall
                wrapMode: TextEdit.Wrap
            }
        }

        // The key catcher must own active focus; the dialog is opened from a
        // button, so focus is forced after the popup has finished opening.
        Item {
            id: catcher

            anchors.fill: parent
            focus: true

            Keys.onPressed: function (event) {
                root.handleKey(event)
            }
        }
    }

    footer: RowLayout {
        spacing: Style.gapSmall

        MacButton {
            text: qsTr("Clear")
            onClicked: {
                ShortcutRegistry.clearBinding(root.actionId)
                root.close()
            }
        }

        Item { Layout.fillWidth: true }

        MacButton {
            text: qsTr("Cancel")
            onClicked: root.close()
        }
    }

    onOpened: {
        root.preview = ShortcutRegistry.effectiveSequence(root.actionId)
        root.error = ""
        ShortcutRegistry.capturing = true
        Qt.callLater(function () { catcher.forceActiveFocus() })
    }

    onClosed: ShortcutRegistry.capturing = false

    function openFor(action) {
        root.actionId = action.id
        root.actionLabel = action.label
        root.open()
    }

    function handleKey(event) {
        // 1. Escape always cancels instead of being recorded.
        if (Qt.Key_Escape === event.key) {
            event.accepted = true
            root.close()
            return
        }

        // 2. Modifier-only presses are not a complete shortcut yet.
        if (Qt.Key_Control === event.key || Qt.Key_Shift === event.key
            || Qt.Key_Alt === event.key || Qt.Key_Meta === event.key) {
            event.accepted = true
            return
        }

        const sequence = root.sequenceFor(event)
        if (sequence.length === 0) {
            root.error = qsTr("That key cannot be used.")
            event.accepted = true
            return
        }

        // 3. A bare letter, digit or Tab would shadow normal typing and
        //    focus traversal; function keys are the only unmodified keys
        //    allowed.
        const modified = 0 !== (event.modifiers
                                & (Qt.ControlModifier | Qt.AltModifier
                                   | Qt.MetaModifier))
        if (!modified && !root.isFunctionKey(event.key)) {
            root.error = qsTr("Add Ctrl, Alt or Meta, or use a function key.")
            event.accepted = true
            return
        }

        const conflict = ShortcutRegistry.setBinding(root.actionId, sequence)
        if (conflict.length > 0) {
            root.error = qsTr("%1 is already used by \"%2\".")
                             .arg(sequence).arg(conflict)
            event.accepted = true
            return
        }

        root.preview = sequence
        event.accepted = true
        root.close()
    }

    function isFunctionKey(key) {
        return key >= Qt.Key_F1 && key <= Qt.Key_F35
    }

    /// Canonical modifier order (Ctrl, Alt, Shift, Meta) so the stored string
    /// equals the defaults and two identical chords never look different.
    function sequenceFor(event) {
        const parts = []
        if (event.modifiers & Qt.ControlModifier) {
            parts.push("Ctrl")
        }
        if (event.modifiers & Qt.AltModifier) {
            parts.push("Alt")
        }
        if (event.modifiers & Qt.ShiftModifier) {
            parts.push("Shift")
        }
        if (event.modifiers & Qt.MetaModifier) {
            parts.push("Meta")
        }

        const keyName = root.keyNameFor(event)
        if (keyName.length === 0) {
            return ""
        }
        parts.push(keyName)
        return parts.join("+")
    }

    function keyNameFor(event) {
        const key = event.key

        if (root.isFunctionKey(key)) {
            return "F" + (key - Qt.Key_F1 + 1)
        }
        if (key >= Qt.Key_A && key <= Qt.Key_Z) {
            return String.fromCharCode(key)
        }
        if (key >= Qt.Key_0 && key <= Qt.Key_9) {
            return String.fromCharCode(key)
        }

        switch (key) {
        case Qt.Key_Tab:
        case Qt.Key_Backtab: // Shift+Tab arrives as Backtab; Shift is already
                             // in the modifier list, so store it as Tab.
            return "Tab"
        case Qt.Key_Return:
        case Qt.Key_Enter:
            return "Return"
        case Qt.Key_Space:
            return "Space"
        case Qt.Key_Backspace:
            return "Backspace"
        case Qt.Key_Delete:
            return "Delete"
        case Qt.Key_Home:
            return "Home"
        case Qt.Key_End:
            return "End"
        case Qt.Key_PageUp:
            return "PgUp"
        case Qt.Key_PageDown:
            return "PgDown"
        case Qt.Key_Up:
            return "Up"
        case Qt.Key_Down:
            return "Down"
        case Qt.Key_Left:
            return "Left"
        case Qt.Key_Right:
            return "Right"
        case Qt.Key_Comma:
            return ","
        case Qt.Key_Period:
            return "."
        case Qt.Key_Slash:
            return "/"
        case Qt.Key_Semicolon:
            return ";"
        case Qt.Key_Apostrophe:
            return "'"
        case Qt.Key_Minus:
            return "-"
        case Qt.Key_Equal:
            return "="
        case Qt.Key_BracketLeft:
            return "["
        case Qt.Key_BracketRight:
            return "]"
        case Qt.Key_Backslash:
            return "\\"
        case Qt.Key_QuoteLeft:
            return "`"
        }

        // Any other printable character (layout-specific punctuation).
        if (event.text.length === 1 && event.text.charCodeAt(0) >= 32) {
            return event.text
        }
        return ""
    }
}
