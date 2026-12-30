pragma ComponentBehavior: Bound

import QtQuick
import Pulse.Client

/// Small rounded status badge with an explicit tone.
///
/// A tone names the meaning, not the colour: callers pass "success",
/// "danger", "paper" and so on, and the pill resolves it through Style so
/// light/dark and the red-up/green-down convention stay consistent.
///
/// By default a tinted pill draws the tone colour as its text on the same
/// colour at low alpha, which keeps text contrast high in both themes. The
/// exceptions are the neutral tone (grey fill with labelText), the accent
/// tone (accentText label on a lighter accent tint, or accentPressed when
/// solid), and solid pills, which pair a solid fill with a contrasting ink:
/// white by default (including light-mode warning on the darker #7A4D00),
/// and dark ink on the dark-mode warning yellow.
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
    /// Render the label with SelectableText so status words such as HALTED can
    /// be selected and copied. Plain Text stays the default so pills embedded
    /// in controls or dense rows keep their light footprint: the selectable
    /// label (a TextEdit with its timer and menu component) is only
    /// instantiated while this is true.
    property bool selectable: false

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

    /// Tint alpha for the low-alpha fill. The accent tone uses a lighter tint
    /// so its accentText label clears 4.5:1 on the composite: dark 0.12 gives
    /// 6.14:1 on a #242427 card and 6.67:1 on the #1E1E1E window; light 0.06
    /// gives 5.38:1 on a #FFFFFF card and 4.57:1 on the #ECECEC window. Other
    /// tones keep the 0.18 / 0.12 tint.
    readonly property real tintAlpha: "accent" === root.tone
                                      ? (Style.dark ? 0.12 : 0.06)
                                      : (Style.dark ? 0.18 : 0.12)

    /// Solid fill for a solid pill. White on accent is only 3.65:1 (dark) /
    /// 4.02:1 (light), so a solid accent pill uses accentPressed (5.22:1 /
    /// 5.80:1) instead; every other tone keeps its own colour.
    readonly property color solidColor: "accent" === root.tone
                                        ? Style.accentPressed
                                        : root.toneColor

    /// Foreground matching the background: the tone itself on a tinted pill,
    /// `accentText` for the accent tone (the control accent drops below 4.5:1
    /// as small text), or white ink on a solid pill. Dark warning yellow needs
    /// dark ink; the light warning amber is dark enough that it needs white
    /// ink instead.
    readonly property color labelColor: root.solid && "neutral" !== root.tone
        ? ("warning" === root.tone
           ? (Style.dark ? "#1D1D1F" : "white")
           : "white")
        : ("accent" === root.tone ? Style.accentText : root.toneColor)

    /// An empty label usually means "the mode is not known yet"; rendering a
    /// coloured blank pill there would imply knowledge the client lacks.
    visible: root.text.length > 0

    implicitHeight: root.compact ? 18 : 20
    /// Follow whichever label renderer `selectable` chooses; both use the
    /// same font and letter spacing, so toggling it does not resize the pill
    /// (compact "HALTED" is 48.90625 px either way).
    implicitWidth: (root.selectable ? selectableLoader.implicitWidth
                                    : plainLabel.implicitWidth)
                   + (root.compact ? 12 : 16)
    radius: Style.radiusSmall
    color: "neutral" === root.tone
           ? (Style.dark ? Qt.rgba(1, 1, 1, 0.09) : Qt.rgba(0, 0, 0, 0.06))
           : (root.solid
              ? root.solidColor
              : Qt.rgba(root.toneColor.r, root.toneColor.g, root.toneColor.b,
                        root.tintAlpha))
    border.width: "neutral" === root.tone ? 1 : 0
    border.color: Style.separator

    Text {
        id: plainLabel

        visible: !root.selectable
        anchors.centerIn: parent
        text: root.text
        color: root.labelColor
        font.pixelSize: root.compact ? Style.fontSizeMicro : Style.fontSizeCaption
        font.weight: Font.DemiBold
        font.letterSpacing: 0.3
    }

    /// The selectable label is only created while `selectable` is true, so
    /// the common plain pill pays for a single Text and an inactive Loader.
    /// Loader.implicitWidth tracks the loaded item's implicit size, which
    /// keeps the pill width identical to the plain variant.
    Loader {
        id: selectableLoader

        active: root.selectable
        anchors.centerIn: parent
        sourceComponent: selectableLabelComponent
    }

    Component {
        id: selectableLabelComponent

        SelectableText {
            text: root.text
            color: root.labelColor
            font.pixelSize: root.compact ? Style.fontSizeMicro : Style.fontSizeCaption
            font.weight: Font.DemiBold
            font.letterSpacing: 0.3
        }
    }
}
