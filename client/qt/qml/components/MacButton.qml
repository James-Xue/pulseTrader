import QtQuick
import QtQuick.Controls
import Pulse.Client

/// macOS-style push button.
///
/// `primary` switches to the filled blue variant used for the default action;
/// `destructive` switches to the filled red variant used by confirmation
/// dialogs. Otherwise it is the light bordered button. Only the background and
/// content are replaced, so `enabled`, `text`, `onClicked` and Layout
/// attachment behave exactly as on a plain Button.
Button {
    id: root

    /// Filled accent variant for the default action in a dialog.
    property bool primary: false
    /// Filled danger variant for an irreversible action.
    property bool destructive: false

    implicitHeight: 28
    leftPadding: 12
    rightPadding: 12
    font.pixelSize: Style.fontSize

    contentItem: Text {
        text: root.text
        color: {
            if (!root.enabled) {
                return Style.disabledText
            }
            return (root.primary || root.destructive) ? "white" : Style.text
        }
        font: root.font
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    background: Rectangle {
        radius: Style.radiusSmall
        color: {
            if (!root.enabled) {
                return Style.disabledSurface
            }
            if (root.destructive) {
                return root.pressed ? Qt.darker(Style.danger, 1.15) : Style.danger
            }
            if (root.primary) {
                return root.pressed ? Style.accentPressed : Style.accent
            }
            if (root.pressed) {
                return Style.controlBackgroundPressed
            }
            return root.hovered ? Style.controlBackgroundHover
                                : Style.controlBackground
        }
        border.width: (root.primary || root.destructive) ? 0 : 1
        border.color: root.enabled ? Style.controlBorder : Style.disabledBorder
    }

    /// Keyboard focus is otherwise invisible on the Basic Controls style; a
    /// ring outside the button keeps the outline crisp without shrinking the
    /// label area.
    Rectangle {
        anchors.fill: parent
        anchors.margins: -2
        radius: Style.radiusSmall + 2
        color: "transparent"
        border.width: 2
        border.color: Style.focusRing
        visible: root.visualFocus && root.enabled
    }
}
