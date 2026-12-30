pragma ComponentBehavior: Bound

import QtQuick
import Pulse.Client

/// macOS segmented control: a rounded trough with a white selection pill that
/// slides between segments.
///
/// Used where a tab bar would be wrong for the platform (the Orders page has
/// two views of the same data, which is exactly what macOS segments are for).
Item {
    id: root

    /// Segment labels, in display order.
    property var items: []
    /// Currently selected segment.
    property int currentIndex: 0

    signal activated(int index)

    implicitWidth: 220
    implicitHeight: 26
    activeFocusOnTab: true
    opacity: enabled ? 1.0 : 0.45

    /// Mirrors Control.visualFocus on a plain Item: the focus ring shows for
    /// keyboard focus (Tab / arrow keys) and stays hidden after a mouse click,
    /// matching MacButton, MacSwitch and MacCheckBox.
    readonly property bool visualFocus: root.activeFocus && !root._mouseFocus
    /// Set by mouse activation and cleared when focus leaves, so regaining
    /// focus with Tab shows the ring again.
    property bool _mouseFocus: false

    onActiveFocusChanged: {
        if (!root.activeFocus) {
            root._mouseFocus = false
        }
    }

    /// Inset of the segment trough; shared with the hover-hit calculation.
    readonly property int _troughMargin: 2

    /// Left/right move the selection, matching the visual segment order.
    function activateStep(delta) {
        const next = Math.min(root.items.length - 1,
                              Math.max(0, root.currentIndex + delta))
        if (next !== root.currentIndex) {
            root.activated(next)
        }
    }

    /// Mouse activation: focus the control without showing the keyboard ring.
    function activateByMouse(index) {
        root._mouseFocus = true
        root.forceActiveFocus()
        root.activated(index)
    }

    Keys.onLeftPressed: root.activateStep(-1)
    Keys.onRightPressed: root.activateStep(1)

    readonly property real segmentWidth:
        Math.max(1, root.items.length) > 0
        ? segments.width / Math.max(1, root.items.length)
        : segments.width

    HoverHandler {
        id: hoverHandler
    }

    /// Unselected segment under the pointer, or -1. Driving the highlight from
    /// the root keeps the Repeater delegate free of extra context lookups.
    readonly property int hoverIndex: {
        if (!hoverHandler.hovered || !root.enabled || root.items.length === 0) {
            return -1
        }
        const px = hoverHandler.point.position.x - root._troughMargin
        const py = hoverHandler.point.position.y - root._troughMargin
        if (px < 0 || py < 0 || px >= segments.width || py >= segments.height) {
            return -1
        }
        const segment = Math.floor(px / root.segmentWidth)
        if (segment < 0 || segment >= root.items.length
            || segment === root.currentIndex) {
            return -1
        }
        return segment
    }

    Rectangle {
        anchors.fill: parent
        radius: Style.radiusSmall + 1
        color: Style.controlBackgroundPressed
        border.width: 1
        border.color: Style.controlBorder
    }

    Item {
        id: segments

        anchors.fill: parent
        anchors.margins: root._troughMargin

        /// Subtle macOS-style hover cue for unselected segments.
        Rectangle {
            id: hoverHighlight

            visible: root.hoverIndex >= 0
            x: root.hoverIndex * root.segmentWidth + 1
            y: 1
            width: Math.max(0, root.segmentWidth - 2)
            height: segments.height - 2
            radius: Style.radiusSmall
            color: Style.hoverRow
        }

        Rectangle {
            id: pill

            width: root.segmentWidth
            height: parent.height
            x: root.currentIndex * root.segmentWidth
            radius: Style.radiusSmall
            color: Style.controlBackground
            border.width: 1
            border.color: Style.separator

            Behavior on x {
                NumberAnimation { duration: 140; easing.type: Easing.OutCubic }
            }
        }

        Repeater {
            model: root.items

            delegate: Item {
                id: segment

                required property int index
                required property var modelData

                x: segment.index * root.segmentWidth
                width: root.segmentWidth
                height: segments.height

                Text {
                    anchors.centerIn: parent
                    text: segment.modelData
                    color: segment.index === root.currentIndex ? Style.text
                                                               : Style.secondaryText
                    font.pixelSize: Style.fontSizeSmall
                    font.weight: segment.index === root.currentIndex
                                 ? Font.DemiBold : Font.Normal
                }

                MouseArea {
                    anchors.fill: parent
                    enabled: root.enabled
                    cursorShape: Qt.PointingHandCursor
                    onClicked: root.activateByMouse(segment.index)
                }
            }
        }
    }

    /// Keyboard focus was previously invisible on this control.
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
