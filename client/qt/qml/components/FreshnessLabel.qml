import QtQuick
import Pulse.Client

/// "updated 3s ago" for one polled source.
///
/// The controller records one timestamp per poll kind; this label turns it
/// into a live age that re-evaluates every second. The colour flips to
/// warning once the source is older than `warningAfterMs`, which is the first
/// honest signal that a REST socket stopped answering while the fast socket
/// still looks connected.
SelectableText {
    id: root

    /// Epoch milliseconds of the last successful reply, 0 = never.
    property double lastUpdatedMs: 0
    /// Age at which the label turns warning-coloured.
    property int warningAfterMs: 15000
    /// Prefix before the age, e.g. "updated".
    property string prefix: qsTr("updated")

    /// Recomputed once per second so the age stays live without polling data.
    property double nowMs: Date.now()

    readonly property double ageMs: root.lastUpdatedMs > 0
                                     ? Math.max(0, root.nowMs - root.lastUpdatedMs)
                                     : -1

    text: {
        if (root.lastUpdatedMs <= 0) {
            return qsTr("waiting for data")
        }
        const age = Format.age(root.ageMs)
        if ("now" === age) {
            return qsTr("%1 just now").arg(root.prefix)
        }
        return qsTr("%1 %2 ago").arg(root.prefix).arg(age)
    }
    color: root.lastUpdatedMs <= 0
           ? Style.tertiaryText
           : (root.ageMs > root.warningAfterMs ? Style.warning
                                               : Style.tertiaryText)
    font.pixelSize: Style.fontSizeSmall

    Timer {
        interval: 1000
        repeat: true
        running: true
        onTriggered: root.nowMs = Date.now()
    }
}
