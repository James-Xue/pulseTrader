import QtQuick
import Pulse.Client

/// Small rounded status badge with an explicit tone.
///
/// A tone names the meaning, not the colour: callers pass "success",
/// "danger", "paper" and so on, and the pill resolves it through Style so
/// light/dark and the red-up/green-down convention stay consistent. The
/// foreground is the solid token and the background is the same colour at low
/// alpha, which keeps text contrast high in both themes.
Rectangle {
    id: root

    property string text: ""
    /// neutral | success | warning | danger | accent | paper | testnet | live |
    /// up | down (up/down follow the global red-up/green-down preference)
    property string tone: "neutral"
    property bool compact: false
    /// Paint the tone at full strength with a contrasting label instead of a
    /// low-alpha tint (used for solid danger callouts such as HALTED).
    property bool solid: false

    readonly property color toneColor: {
        if ("success" === root.tone) {
            return Style.success
        }
        if ("warning" === root.tone) {
            return Style.warning
        }
        if ("danger" === root.tone) {
            return Style.danger
        }
        if ("up" === root.tone) {
            return Style.upColor
        }
        if ("down" === root.tone) {
            return Style.downColor
        }
        if ("accent" === root.tone) {
            return Style.accent
        }
        if ("paper" === root.tone) {
            return Style.modePaper
        }
        if ("testnet" === root.tone) {
            return Style.modeTestnet
        }
        if ("live" === root.tone) {
            return Style.modeLive
        }
        return Style.labelText
    }

    /// Foreground matching the background: the tone itself on a tinted pill,
    /// or white/near-black on a solid pill (warning yellow needs dark ink).
    readonly property color labelColor: root.solid && "neutral" !== root.tone
        ? ("warning" === root.tone ? "#1D1D1F" : "white")
        : root.toneColor

    /// An empty label usually means "the mode is not known yet"; rendering a
    /// coloured blank pill there would imply knowledge the client lacks.
    visible: root.text.length > 0

    implicitHeight: root.compact ? 18 : 20
    implicitWidth: label.implicitWidth + (root.compact ? 12 : 16)
    radius: Style.radiusSmall
    color: "neutral" === root.tone
           ? (Style.dark ? Qt.rgba(1, 1, 1, 0.09) : Qt.rgba(0, 0, 0, 0.06))
           : (root.solid
              ? root.toneColor
              : Qt.rgba(root.toneColor.r, root.toneColor.g, root.toneColor.b,
                        Style.dark ? 0.18 : 0.12))
    border.width: "neutral" === root.tone ? 1 : 0
    border.color: Style.separator

    Text {
        id: label

        anchors.centerIn: parent
        text: root.text
        color: root.labelColor
        font.pixelSize: root.compact ? 9 : 10
        font.weight: Font.DemiBold
        font.letterSpacing: 0.3
    }
}
