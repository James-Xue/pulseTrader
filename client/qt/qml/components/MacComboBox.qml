pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import Pulse.Client

/// macOS-style combo box: rounded bordered field with a chevron.
///
/// Both the closed field and the popup are restyled so the list reads as a
/// macOS menu instead of the Basic style's palette-grey popup. ComboBox owns
/// activation: its event filter on the popup list activates the clicked
/// delegate, so the delegate must not emit activated or change currentIndex
/// itself.
ComboBox {
    id: root

    implicitHeight: 28
    font.pixelSize: Style.fontSize

    // Window.height must be read on an Item: inside a Popup, unqualified
    // Window refers to the Popup (not an Item) and yields 0.
    Item {
        id: windowProbe
        readonly property real winH: Window.height
    }

    contentItem: Text {
        leftPadding: 8
        rightPadding: root.indicator.width + 6
        text: root.displayText
        color: Style.text
        font: root.font
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    background: Rectangle {
        radius: Style.radiusSmall
        color: root.pressed ? Style.controlBackgroundPressed
                            : root.hovered ? Style.controlBackgroundHover
                                           : Style.controlBackground
        border.width: 1
        border.color: root.activeFocus ? Style.accent : Style.controlBorder
        opacity: root.enabled ? 1.0 : 0.45
    }

    indicator: Canvas {
        x: root.width - width - 9
        y: root.height / 2 - height / 2
        width: 10
        height: 10

        onPaint: {
            const ctx = getContext("2d")
            ctx.reset()
            ctx.strokeStyle = Style.secondaryText
            ctx.lineWidth = 1.6
            ctx.lineCap = "round"
            ctx.lineJoin = "round"
            ctx.beginPath()
            ctx.moveTo(1, 3)
            ctx.lineTo(5, 7)
            ctx.lineTo(9, 3)
            ctx.stroke()
        }
    }

    /// Rows follow the same delegate-model contract as Qt's Basic ComboBox:
    /// `model` and `index` are injected by the popup list, and clicking a row
    /// is handled by ComboBox's own event filter. `padding: 0` keeps the
    /// Basic ItemDelegate default padding (12 px) from squeezing the 28 px
    /// row; the contentItem's own 8 px insets position the label instead.
    ///
    /// The keyboard/hover-highlighted row is the full accent fill with white
    /// text; the current selection is only a tinted row with normal text and
    /// DemiBold, so the two states stay distinguishable when they differ.
    delegate: ItemDelegate {
        id: item

        required property var model
        required property int index

        readonly property bool isCurrent: root.currentIndex === item.index

        width: ListView.view.width
        height: 28
        padding: 0
        text: model[root.textRole]
        hoverEnabled: true
        highlighted: root.highlightedIndex === index

        background: Rectangle {
            radius: Style.radiusSmall
            color: item.highlighted
                   ? Style.accentPressed
                   : (item.isCurrent
                      ? Qt.rgba(Style.selection.r, Style.selection.g,
                                Style.selection.b, Style.dark ? 0.22 : 0.14)
                      : (item.hovered ? Style.hoverRow : "transparent"))
        }

        contentItem: Text {
            leftPadding: 8
            rightPadding: 8
            text: item.text
            color: item.highlighted ? "white" : Style.text
            font.pixelSize: Style.fontSize
            font.weight: item.isCurrent ? Font.DemiBold : Font.Normal
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }

    popup: Popup {
        y: root.height + 4
        width: root.width
        /// Cap to the window height instead of a fixed 320 px, so long lists
        /// stay on screen in short windows and use the available height in
        /// tall ones. Reserving 16 px (topMargin + bottomMargin = 12 px plus
        /// 4 px slack) keeps the capped popup inside the window: measured in
        /// a 220 px window, the 204 px popup clamps to y=10, leaving 6 px
        /// below (the bottom margin).
        height: Math.min(contentItem.implicitHeight + topPadding + bottomPadding,
                         windowProbe.winH - 16)
        topMargin: 6
        bottomMargin: 6
        padding: 4
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
        font: root.font

        background: Rectangle {
            radius: Style.radius
            color: Style.controlBackground
            border.width: 1
            border.color: Style.controlBorder
        }

        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: root.delegateModel
            currentIndex: root.highlightedIndex
            highlightMoveDuration: 0
            ScrollIndicator.vertical: ScrollIndicator { }
        }
    }
}
