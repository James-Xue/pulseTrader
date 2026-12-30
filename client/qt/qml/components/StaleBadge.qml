import QtQuick
import Pulse.Client

/// Small marker for data that is older than twice its poll interval.
///
/// Renders through StatusPill so stale data shares the compact warning pill
/// (geometry, tone tint and dark/light contrast) with every other status badge.
StatusPill {
    text: qsTr("stale")
    tone: "warning"
    compact: true
}
