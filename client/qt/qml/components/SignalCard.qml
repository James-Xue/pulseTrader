import QtQuick
import QtQuick.Layouts
import Pulse.Client

/// One strategy signal. Takes plain properties rather than a model object so it
/// can be reused outside a list (for example in a future detail popup).
///
/// The card carries its own clock. The engine's SignalBoard keeps only the
/// latest entry per strategy and never expires it, so without a relative age a
/// signal published yesterday would look identical to one published five
/// seconds ago. Past `staleAfterMs` the age turns warning-coloured and a
/// StaleBadge marks the row; the raw display-timezone timestamp stays below as
/// secondary text.
Rectangle {
    id: root

    property string source: ""
    /// Lowercase wire string from SignalBoard: "buy" | "sell" | "flat".
    property string signalType: ""
    /// NaN rather than 0 for absent values, so Format renders a dash instead
    /// of inventing a confidence of zero.
    property real confidence: NaN
    property real price: NaN
    property string reason: ""
    property string symbol: ""
    property string marketType: ""
    /// Epoch milliseconds the engine stamped the signal; 0 = not reported.
    property double publishedAtMs: 0
    /// Display-timezone rendering of the same instant, kept as a secondary
    /// line because operators correlate signals with other pages by clock time.
    property string publishedAt: ""

    /// The design contract treats a signal older than two minutes as unsafe to
    /// act on; the signal poll cadence is ten seconds, so 120 s is twelve
    /// missed polls rather than a transient hiccup.
    readonly property int staleAfterMs: 120000

    /// Recomputed once per second by the timer at the bottom; the age binding
    /// depends on this property, not on Date.now(), so it stays live.
    property double nowMs: Date.now()
    readonly property double ageMs: root.publishedAtMs > 0
                                     ? Math.max(0, root.nowMs - root.publishedAtMs)
                                     : -1
    readonly property bool stale: root.ageMs > root.staleAfterMs

    // SignalBoard serialises lowercase ("buy"/"sell"/"flat"). Comparing
    // against the old capitalised forms left every badge grey, so normalise
    // here and map the direction through the semantic tones the rest of the
    // client uses.
    readonly property string direction: root.signalType.toLowerCase()
    readonly property string directionTone: "buy" === root.direction
                                            ? "up"
                                            : ("sell" === root.direction
                                               ? "down" : "neutral")

    // Content-derived height: a verbose reason wraps instead of being clipped
    // by the old fixed 76 px row.
    implicitHeight: column.implicitHeight + 2 * Style.gap
    radius: Style.radius
    color: Style.contentBackground
    border.color: Style.separator

    ColumnLayout {
        id: column

        anchors.fill: parent
        anchors.margins: Style.gap
        spacing: Style.gapSmall

        // Header: instrument identity first because that is what the operator
        // scans for, then the market and direction chips. Age and staleness sit
        // on the far right, where they cannot be mistaken for the signal type.
        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gapSmall

            SelectableText {
                // Falls back to the strategy id when the engine omitted the
                // symbol, so the row is never anonymous.
                text: root.symbol.length > 0 ? root.symbol : root.source
                color: Style.text
                font.pixelSize: Style.fontSize
                font.family: Style.monoFamily
                font.weight: Font.DemiBold
                Layout.maximumWidth: root.width * 0.4
            }

            StatusPill {
                visible: root.marketType.length > 0
                text: root.marketType.toUpperCase()
                tone: "neutral"
                compact: true
            }

            StatusPill {
                visible: root.signalType.length > 0
                text: root.signalType.toUpperCase()
                tone: root.directionTone
                compact: true
            }

            Item { Layout.fillWidth: true }

            StaleBadge { visible: root.stale }

            SelectableText {
                visible: root.publishedAtMs > 0
                text: "now" === Format.age(root.ageMs)
                      ? qsTr("updated just now")
                      : qsTr("updated %1 ago").arg(Format.age(root.ageMs))
                color: root.stale ? Style.warning : Style.tertiaryText
                font.pixelSize: Style.fontSizeCaption
            }
        }

        // Source, confidence and the signal price on one line. The source is
        // hidden when the symbol fallback above already showed it.
        RowLayout {
            Layout.fillWidth: true
            spacing: Style.gap

            SelectableText {
                Layout.fillWidth: true
                text: root.symbol.length > 0 ? root.source : ""
                color: Style.secondaryText
                font.pixelSize: Style.fontSizeSmall
                clip: true
            }

            RowLayout {
                spacing: 4

                SelectableText {
                    text: qsTr("conf")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeCaption
                }
                SelectableText {
                    text: Format.fixed(root.confidence, 2)
                    color: Style.text
                    font.pixelSize: Style.fontSizeBody
                    font.family: Style.monoFamily
                }
            }

            RowLayout {
                spacing: 4

                SelectableText {
                    text: qsTr("price")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeCaption
                }
                SelectableText {
                    text: Format.price(root.price)
                    color: Style.text
                    font.pixelSize: Style.fontSizeBody
                    font.family: Style.monoFamily
                }
            }
        }

        // The reason is the only text that explains why the signal exists, so
        // it wraps at the card width instead of being clipped after one line.
        SelectableText {
            Layout.fillWidth: true
            visible: root.reason.length > 0
            text: root.reason
            color: Style.secondaryText
            font.pixelSize: Style.fontSizeSmall
            wrapMode: TextEdit.Wrap
        }

        SelectableText {
            Layout.fillWidth: true
            visible: root.publishedAt.length > 0
            text: root.publishedAt
            color: Style.tertiaryText
            font.pixelSize: Style.fontSizeCaption
            clip: true
        }
    }

    Timer {
        interval: 1000
        repeat: true
        running: true
        onTriggered: root.nowMs = Date.now()
    }
}
