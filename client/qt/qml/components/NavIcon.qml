import QtQuick
import Pulse.Client

/// Line icons for the navigation rail, drawn with Canvas.
///
/// The project ships no icon font or SVG assets (and QtSvg is not linked), so
/// eight simple 16 px glyphs are painted directly. They are intentionally
/// monochrome: the sidebar supplies the colour for hover and selection.
Item {
    id: root

    /// dashboard | positions | orders | signals | market | gold | team | accounts | settings
    property string name: "dashboard"
    property color color: Style.text

    implicitWidth: 16
    implicitHeight: 16

    Canvas {
        id: canvas

        anchors.fill: parent

        Connections {
            target: root
            function onColorChanged() { canvas.requestPaint() }
            function onNameChanged() { canvas.requestPaint() }
        }

        onPaint: {
            const ctx = getContext("2d")
            ctx.reset()
            ctx.strokeStyle = root.color
            ctx.fillStyle = root.color
            ctx.lineWidth = 1.5
            ctx.lineCap = "round"
            ctx.lineJoin = "round"

            if ("dashboard" === root.name) {
                // Four panes.
                ctx.beginPath()
                ctx.rect(2, 2, 5, 5)
                ctx.rect(9, 2, 5, 5)
                ctx.rect(2, 9, 5, 5)
                ctx.rect(9, 9, 5, 5)
                ctx.stroke()
            } else if ("positions" === root.name) {
                // Stacked layers.
                ctx.beginPath()
                ctx.moveTo(3, 4); ctx.lineTo(13, 4)
                ctx.moveTo(3, 8); ctx.lineTo(13, 8)
                ctx.moveTo(3, 12); ctx.lineTo(13, 12)
                ctx.stroke()
            } else if ("orders" === root.name) {
                // A list with leading bullets.
                ctx.beginPath()
                for (let i = 0; i < 3; ++i) {
                    const y = 4 + i * 4
                    ctx.moveTo(2, y)
                    ctx.lineTo(2.5, y)
                    ctx.moveTo(5, y)
                    ctx.lineTo(14, y)
                }
                ctx.stroke()
            } else if ("signals" === root.name) {
                // A pulse trace.
                ctx.beginPath()
                ctx.moveTo(2, 11)
                ctx.lineTo(5, 7)
                ctx.lineTo(8, 9)
                ctx.lineTo(11, 4)
                ctx.lineTo(14, 6)
                ctx.stroke()
            } else if ("market" === root.name) {
                // Three candles.
                ctx.beginPath()
                ctx.moveTo(4, 2); ctx.lineTo(4, 14)
                ctx.moveTo(8, 4); ctx.lineTo(8, 12)
                ctx.moveTo(12, 3); ctx.lineTo(12, 13)
                ctx.stroke()
                ctx.fillRect(2.5, 5, 3, 5)
                ctx.fillRect(6.5, 7, 3, 3)
                ctx.fillRect(10.5, 5, 3, 6)
            } else if ("gold" === root.name) {
                // A coin.
                ctx.beginPath()
                ctx.arc(8, 8, 5.5, 0, 2 * Math.PI)
                ctx.stroke()
                ctx.beginPath()
                ctx.moveTo(6, 8)
                ctx.lineTo(10, 8)
                ctx.stroke()
            } else if ("team" === root.name) {
                // Two heads and shoulders.
                ctx.beginPath()
                ctx.arc(5, 6, 2, 0, 2 * Math.PI)
                ctx.arc(11, 6, 2, 0, 2 * Math.PI)
                ctx.stroke()
                ctx.beginPath()
                ctx.arc(5, 13, 4, Math.PI, 2 * Math.PI)
                ctx.arc(11, 13, 4, Math.PI, 2 * Math.PI)
                ctx.stroke()
            } else if ("accounts" === root.name) {
                // Two overlapping account cards.
                ctx.beginPath()
                ctx.rect(2, 3, 10, 7)
                ctx.stroke()
                ctx.beginPath()
                ctx.moveTo(4, 12); ctx.lineTo(14, 12); ctx.lineTo(14, 6)
                ctx.stroke()
            } else if ("settings" === root.name) {
                // A gear approximated by a hub and six spokes.
                ctx.beginPath()
                ctx.arc(8, 8, 2.6, 0, 2 * Math.PI)
                ctx.stroke()
                ctx.beginPath()
                for (let i = 0; i < 6; ++i) {
                    const angle = i * Math.PI / 3
                    ctx.moveTo(8 + Math.cos(angle) * 4.2,
                               8 + Math.sin(angle) * 4.2)
                    ctx.lineTo(8 + Math.cos(angle) * 6.2,
                               8 + Math.sin(angle) * 6.2)
                }
                ctx.stroke()
            }
        }
    }
}
