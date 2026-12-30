import QtQuick
import QtTest
import Pulse.Client

/// Regression test for the macOS window controls (requirements #14, #32, #35).
///
/// Runs offline through the Qt 6 qmltestrunner against the staged prefer-free
/// Pulse.Client module built from the real TrafficLights.qml. The window is a
/// QtObject stub that records actions, so no real window or engine is touched.
/// Assertions cover the macOS order/semantics, hover glyph reveal without
/// layout shift, click routing (including over a visible glyph), and the
/// null-target guard.
Item {
    id: root
    width: 240
    height: 100

    QtObject {
        id: stub
        property var calls: []
        property int visibility: Window.Windowed
        function close() { calls.push("close") }
        function showMinimized() { calls.push("showMinimized") }
        function showMaximized() { calls.push("showMaximized") }
        function showNormal() { calls.push("showNormal") }
    }

    Rectangle {
        anchors.fill: parent
        color: "#FFFFFF"
    }

    TrafficLights {
        id: lights
        x: 24
        y: 24
        target: stub
    }

    // A second instance with no target must ignore clicks safely; it sits
    // below the first row so the click areas never overlap.
    TrafficLights {
        id: unbound
        x: 24
        y: 64
    }

    TestCase {
        id: tc
        name: "TrafficLights"
        when: windowShown

        function dots() {
            const out = []
            for (let i = 0; i < lights.children.length; ++i) {
                const c = lights.children[i]
                if (c && c.width === 12 && c.height === 12) {
                    out.push(c)
                }
            }
            out.sort(function(a, b) { return a.x - b.x })
            return out
        }

        function glyphOf(dot) {
            for (let i = 0; i < dot.children.length; ++i) {
                const c = dot.children[i]
                if (c.text !== undefined) {
                    return c
                }
            }
            return null
        }

        function geometryOf(ds) {
            const g = []
            for (let i = 0; i < ds.length; ++i) {
                g.push([ds[i].x, ds[i].y, ds[i].width, ds[i].height])
            }
            return JSON.stringify(g)
        }

        function parkPointer() {
            mouseMove(root, 220, 90)
            wait(60)
        }

        function test_01_orderSemanticsDefaults() {
            parkPointer()
            wait(40)
            const ds = dots()
            compare(ds.length, 3)
            compare(lights.spacing, 8)
            compare(ds[0].x, 0)
            compare(ds[1].x, 20)
            compare(ds[2].x, 40)
            for (let i = 0; i < 3; ++i) {
                compare(ds[i].y, 0)
                compare(ds[i].width, 12)
                compare(ds[i].height, 12)
            }
            // Standard macOS order: red close, yellow minimize, green maximize.
            compare(String(ds[0].color), "#ff5f57")
            compare(String(ds[1].color), "#febc2e")
            compare(String(ds[2].color), "#28c840")
            compare(ds[0].modelData.action, "close")
            compare(ds[1].modelData.action, "minimize")
            compare(ds[2].modelData.action, "maximize")
            const texts = ["×", "−", "+"]
            for (let i = 0; i < 3; ++i) {
                const g = glyphOf(ds[i])
                verify(g !== null)
                compare(g.text, texts[i])
                compare(g.visible, false)
                // Glyph colour is black; alpha stays at or above the 0.9
                // contrast floor chosen for the hover dots (requirement #32).
                verify(g.color.r < 0.01 && g.color.g < 0.01 && g.color.b < 0.01,
                       "glyph must be black")
                verify(g.color.a >= 0.89, "glyph alpha " + g.color.a)
                verify(g.font.bold)
                compare(g.font.pixelSize, 10)
            }
        }

        function test_02_hoverRevealsGlyphsWithoutLayoutShift() {
            parkPointer()
            const ds = dots()
            const before = geometryOf(ds)
            const rowWidthBefore = lights.width
            const rowHeightBefore = lights.height

            // Hover the red dot: all three glyphs appear, only the hovered dot
            // switches to its hover colour.
            mouseMove(lights, 6, 6)
            wait(100)
            compare(lights.groupHovered, true)
            compare(String(ds[0].color), "#e0443e")
            compare(String(ds[1].color), "#febc2e")
            compare(String(ds[2].color), "#28c840")
            const texts = ["×", "−", "+"]
            for (let i = 0; i < 3; ++i) {
                const g = glyphOf(ds[i])
                verify(g !== null)
                compare(g.visible, true)
                compare(g.text, texts[i])
                // Glyph stays centred on its dot without moving the dot.
                verify(Math.abs((g.x + g.width / 2) - ds[i].width / 2) <= 1,
                       "glyph not centred on dot " + i)
            }
            compare(geometryOf(ds), before, "hover must not move or resize dots")
            compare(lights.width, rowWidthBefore)
            compare(lights.height, rowHeightBefore)

            // Moving to the yellow dot switches the hover highlight.
            mouseMove(lights, 26, 6)
            wait(100)
            compare(lights.groupHovered, true)
            compare(String(ds[0].color), "#ff5f57")
            compare(String(ds[1].color), "#dea123")
            compare(String(ds[2].color), "#28c840")
            compare(geometryOf(ds), before)

            // Leaving the group hides the glyphs and restores the base colours.
            parkPointer()
            compare(lights.groupHovered, false)
            compare(String(ds[0].color), "#ff5f57")
            compare(String(ds[1].color), "#febc2e")
            compare(String(ds[2].color), "#28c840")
            for (let i = 0; i < 3; ++i) {
                compare(glyphOf(ds[i]).visible, false)
            }
            compare(geometryOf(ds), before)
        }

        function test_03_closeMinimizeMaximizeRestore() {
            parkPointer()
            const ds = dots()
            compare(ds.length, 3)
            stub.visibility = Window.Windowed
            stub.calls = []
            mouseClick(lights, 6, 6)
            wait(30)
            compare(stub.calls.join(","), "close")
            stub.calls = []
            mouseClick(lights, 26, 6)
            wait(30)
            compare(stub.calls.join(","), "showMinimized")
            stub.calls = []
            stub.visibility = Window.Windowed
            mouseClick(lights, 46, 6)
            wait(30)
            compare(stub.calls.join(","), "showMaximized")
            stub.calls = []
            stub.visibility = Window.Maximized
            mouseClick(lights, 46, 6)
            wait(30)
            compare(stub.calls.join(","), "showNormal")
            stub.visibility = Window.Windowed

            // With the glyphs visible, a click on the centre of the yellow dot
            // still reaches the MouseArea underneath and minimizes.
            mouseMove(lights, 26, 6)
            wait(100)
            compare(lights.groupHovered, true)
            stub.calls = []
            mouseClick(lights, 26, 6)
            wait(30)
            compare(stub.calls.join(","), "showMinimized")
            parkPointer()
        }

        function test_04_nullTargetIsIgnored() {
            parkPointer()
            const other = []
            for (let i = 0; i < unbound.children.length; ++i) {
                const c = unbound.children[i]
                if (c && c.width === 12 && c.height === 12) {
                    other.push(c)
                }
            }
            other.sort(function(a, b) { return a.x - b.x })
            compare(other.length, 3)
            stub.calls = []
            mouseClick(unbound, 6, 6)
            wait(30)
            mouseClick(unbound, 26, 6)
            wait(30)
            mouseClick(unbound, 46, 6)
            wait(30)
            compare(stub.calls.length, 0)
            mouseMove(unbound, 26, 6)
            wait(100)
            compare(unbound.groupHovered, true)
            parkPointer()
            compare(unbound.groupHovered, false)
        }
    }
}
