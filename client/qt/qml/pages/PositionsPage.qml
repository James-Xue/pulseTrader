import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Open positions, one row per engine position.
///
/// The engine reports positions for three markets; the filter keeps a spot
/// position from being read as a futures one. "All" is the previous view and
/// remains the default so nothing is hidden by surprise.
///
/// The row is a summary, not the whole story: leverage, stops, liquidation
/// and the copyable position id live in PositionDetailDialog, opened by
/// clicking a row. The table widths are proportional so the page survives the
/// 860 px minimum window without a horizontal scrollbar.
ColumnLayout {
    id: root

    property var controller

    /// 0 = all, 1 = spot, 2 = cfd, 3 = futures.
    property int marketIndex: 0

    readonly property var filteredModels: root.controller
        ? [root.controller.positionsModel,
           root.controller.spotPositions,
           root.controller.cfdPositions,
           root.controller.futuresPositions]
        : []

    readonly property var activeModel: root.filteredModels.length > root.marketIndex
                                       ? root.filteredModels[root.marketIndex] : null
    readonly property int count: root.activeModel ? root.activeModel.count : 0
    readonly property int allCount: root.controller
                                    ? root.controller.positionsModel.count : 0

    readonly property string dataState: {
        if (!root.controller) {
            return "loading"
        }
        if (root.count > 0) {
            return "ready"
        }
        // A dead socket with no reply yet is an error, not an eternal first
        // poll: the loading state must not hide the retry path.
        if (root.controller.connectionState === EngineController.Disconnected
            && root.controller.lastPositionsMs <= 0) {
            return "error"
        }
        if (root.controller.lastPositionsMs <= 0) {
            return "loading"
        }
        if (root.controller.connectionState !== EngineController.Ready) {
            return "error"
        }
        return "empty"
    }

    /// Roles copied out of the delegate's model wrapper before opening the
    /// detail dialog; passing the wrapper itself would outlive the row.
    readonly property var detailRoles: [
        "position_id", "exchange_position_id", "symbol", "side", "quantity",
        "entry_price", "current_price", "unrealized_pnl", "notional_value",
        "open_time", "strategy_id", "origin", "market_type", "leverage",
        "margin_mode", "margin_used", "liquidation_price", "sl_price",
        "tp_price"
    ]

    property var selectedPosition: ({})

    function openPosition(row) {
        const copy = {}
        for (let i = 0; i < root.detailRoles.length; ++i) {
            const key = root.detailRoles[i]
            copy[key] = row[key]
        }
        root.selectedPosition = copy
        positionDialog.open()
    }

    /// Width of the table viewport; the column ratios below multiply it.
    readonly property real tableWidth: tableView.width

    /// Proportional column widths shared by the header and every row.
    function columnWidth(ratio) {
        // Reserve the row's 10 px insets and the eight inter-column gaps
        // before apportioning the remaining width; otherwise the preferred
        // widths plus spacing overflow and the trailing fill column collapses
        // to zero.
        const available = Math.max(120, root.tableWidth - 20
                                        - 8 * Style.gap)
        return Math.max(24, Math.floor(available * ratio))
    }

    spacing: 0

    PageHeader {
        Layout.fillWidth: true
        title: qsTr("Positions")
        subtitle: root.controller
                  ? qsTr("%1 shown · %2 open · all-market notional %3 · uPnL %4")
                        .arg(root.count)
                        .arg(root.allCount)
                        .arg(Format.money(root.controller.positionsNotional))
                        .arg(Format.signed(root.controller.positionsUnrealised))
                  : ""
        badges: root.controller
                ? [ { text: root.controller.mode.toUpperCase(),
                      tone: root.controller.mode } ]
                : []

        FreshnessLabel {
            lastUpdatedMs: root.controller
                           ? root.controller.lastPositionsMs : 0
            prefix: qsTr("positions")
        }

        MacButton {
            text: qsTr("Refresh")
            onClicked: if (root.controller) root.controller.refreshAll()
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.leftMargin: Style.pad
        Layout.rightMargin: Style.pad
        spacing: Style.gap

        MacSegmentedControl {
            Layout.preferredWidth: 380
            Layout.maximumWidth: 420
            items: [
                qsTr("All (%1)").arg(root.controller ? root.controller.positionsModel.count : 0),
                qsTr("Spot (%1)").arg(root.controller ? root.controller.spotPositions.count : 0),
                qsTr("CFD (%1)").arg(root.controller ? root.controller.cfdPositions.count : 0),
                qsTr("Futures (%1)").arg(root.controller ? root.controller.futuresPositions.count : 0)
            ]
            currentIndex: root.marketIndex
            onActivated: function (index) { root.marketIndex = index }
        }

        Item { Layout.fillWidth: true }
    }

    Item {
        id: tableView

        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.margins: Style.pad

        ColumnLayout {
            anchors.fill: parent
            spacing: 6

            RowLayout {
                Layout.fillWidth: true
                // Same insets as the row RowLayout, so header and values
                // share one column origin.
                Layout.leftMargin: 10
                Layout.rightMargin: 10
                spacing: Style.gap

                SelectableText { text: qsTr("Symbol"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.16) }
                SelectableText { text: qsTr("Side"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.07) }
                SelectableText {
                    text: root.marketIndex === 2 ? qsTr("Qty (lots)")
                        : root.marketIndex === 3 ? qsTr("Qty (contracts)")
                        : qsTr("Qty")
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                    Layout.preferredWidth: root.columnWidth(0.14)
                }
                SelectableText { text: qsTr("Entry"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.12) }
                SelectableText { text: qsTr("uPnL"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.13) }
                SelectableText { text: qsTr("Lev"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.07) }
                SelectableText { text: qsTr("SL / TP"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.14) }
                SelectableText { text: qsTr("Liq."); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.preferredWidth: root.columnWidth(0.11) }
                SelectableText { text: qsTr("Market"); color: Style.labelText; font.pixelSize: Style.fontSizeSmall; Layout.fillWidth: true }
            }

            ListView {
                id: list

                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 4
                clip: true
                model: root.activeModel
                // The state panel owns the viewport while loading/empty/error;
                // leaving the list visible split the height between them.
                visible: "ready" === root.dataState

                delegate: Rectangle {
                    id: row

                    width: ListView.view.width
                    height: 42
                    radius: Style.radius
                    color: hover.containsMouse ? Style.hoverRow
                                               : Style.contentBackground

                    MouseArea {
                        id: hover

                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        // Above the SelectableText cells, which are TextEdits
                        // that would otherwise consume the click for text
                        // selection and make the detail dialog unreachable.
                        z: 2
                        onClicked: root.openPosition(model)
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 10
                        spacing: Style.gap

                        SelectableText {
                            text: String(model.symbol || "")
                            color: Style.text
                            font.pixelSize: Style.fontSizeBody
                            Layout.preferredWidth: root.columnWidth(0.16)
                        }
                        SelectableText {
                            text: String(model.side || "").toUpperCase()
                            color: "buy" === model.side ? Style.upColor
                                                            : Style.downColor
                            font.pixelSize: Style.fontSizeSmall
                            font.weight: Font.DemiBold
                            Layout.preferredWidth: root.columnWidth(0.07)
                        }
                        SelectableText {
                            text: Format.qty(model.quantity)
                            color: Style.text
                            font.pixelSize: Style.fontSizeBody
                            font.family: Style.monoFamily
                            Layout.preferredWidth: root.columnWidth(0.11)
                        }
                        SelectableText {
                            text: Format.price(model.entry_price)
                            color: Style.text
                            font.pixelSize: Style.fontSizeBody
                            font.family: Style.monoFamily
                            Layout.preferredWidth: root.columnWidth(0.12)
                        }
                        SelectableText {
                            text: Format.signed(model.unrealized_pnl)
                            color: Number(model.unrealized_pnl) >= 0
                                   ? Style.upColor : Style.downColor
                            font.pixelSize: Style.fontSizeBody
                            font.family: Style.monoFamily
                            Layout.preferredWidth: root.columnWidth(0.13)
                        }
                        SelectableText {
                            text: undefined === model.leverage
                                  ? Format.dash
                                  : String(model.leverage) + "×"
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                            Layout.preferredWidth: root.columnWidth(0.07)
                        }
                        SelectableText {
                            text: qsTr("%1 / %2")
                                  .arg(Number(model.sl_price) > 0
                                       ? Format.price(model.sl_price)
                                       : Format.dash)
                                  .arg(Number(model.tp_price) > 0
                                       ? Format.price(model.tp_price)
                                       : Format.dash)
                            // Spot positions cannot carry an exchange stop;
                            // a missing SL there is normal, not a warning.
                            color: Number(model.sl_price) > 0
                                   ? Style.text
                                   : ("spot" === String(model.market_type)
                                      ? Style.secondaryText : Style.warning)
                            font.pixelSize: Style.fontSizeSmall
                            font.family: Style.monoFamily
                            Layout.preferredWidth: root.columnWidth(0.14)
                        }
                        SelectableText {
                            text: Number(model.liquidation_price) > 0
                                  ? Format.price(model.liquidation_price)
                                  : Format.dash
                            color: Style.secondaryText
                            font.pixelSize: Style.fontSizeSmall
                            font.family: Style.monoFamily
                            Layout.preferredWidth: root.columnWidth(0.11)
                        }
                        SelectableText {
                            text: String(model.market_type || "")
                            color: Style.tertiaryText
                            font.pixelSize: Style.fontSizeCaption
                            Layout.fillWidth: true
                        }
                    }
                }
            }

            StateView {
                Layout.fillWidth: true
                Layout.fillHeight: true
                state: root.dataState
                title: {
                    if ("loading" === root.dataState) {
                        return qsTr("Loading positions…")
                    }
                    if ("error" === root.dataState) {
                        return qsTr("Positions are unavailable")
                    }
                    return qsTr("No open positions")
                }
                message: {
                    if ("loading" === root.dataState) {
                        return qsTr("Waiting for the first positions reply.")
                    }
                    if ("error" === root.dataState) {
                        return root.controller && root.controller.lastError.length > 0
                               ? root.controller.lastError
                               : qsTr("The control socket is disconnected.")
                    }
                    return qsTr("Entries opened by a strategy or by the CLI/MCP appear here.")
                }
                actionText: "error" === root.dataState ? qsTr("Retry") : ""
                onActionTriggered: if (root.controller) root.controller.refreshAll()
            }
        }
    }

    PositionDetailDialog {
        id: positionDialog
        position: root.selectedPosition
    }
}
