import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Pulse.Client

/// Every field the engine reports for one open position.
///
/// The table has room for eight columns; leverage, stops, liquidation and the
/// copyable identifiers do not fit. This dialog is the read-only detail view:
/// an operator who needs to act in the CLI/MCP can copy `position_id` from
/// here instead of hunting for it in the raw control-plane output.
Dialog {
    id: root

    /// One position row from get_positions (variant map).
    property var position: ({})

    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    standardButtons: Dialog.NoButton
    padding: Style.pad
    width: Math.min(parent ? parent.width - 2 * Style.pad : 520, 560)
    x: parent ? Math.round((parent.width - width) / 2) : 0
    y: parent ? Math.round((parent.height - height) / 2) : 0
    title: root.fields.symbol === undefined
           ? qsTr("Position")
           : qsTr("%1 · %2").arg(root.fields.symbol)
                            .arg(String(root.fields.side || "").toUpperCase())

    readonly property var fields: root.position || ({})

    function textOf(value, fallback) {
        if (value === undefined || value === null || "" === value) {
            return undefined === fallback ? Format.dash : fallback
        }
        return String(value)
    }

    /// Label/value rows. Building one array keeps the dialog declarative and
    /// lets every value stay a SelectableText (copyable) without repeating the
    /// same two-column markup fifteen times.
    readonly property var detailRows: {
        const p = root.fields
        const stop = Number(p.sl_price)
        const take = Number(p.tp_price)
        const pnl = Number(p.unrealized_pnl)
        return [
            { label: qsTr("Market"),
              value: root.textOf(p.market_type).toUpperCase() },
            { label: qsTr("Position id"),
              value: root.textOf(p.position_id) },
            { label: qsTr("Exchange id"),
              value: root.textOf(p.exchange_position_id) },
            { label: qsTr("Strategy"),
              value: root.textOf(p.strategy_id) },
            { label: qsTr("Origin"),
              value: root.textOf(p.origin) },
            { label: "futures" === p.market_type
                     ? qsTr("Quantity (contracts)")
                     : ("cfd" === p.market_type
                        ? qsTr("Quantity (lots)") : qsTr("Quantity")),
              value: Format.qty(p.quantity) },
            { label: qsTr("Notional"),
              value: Format.money(p.notional_value) },
            { label: qsTr("Entry"),
              value: Format.price(p.entry_price) },
            { label: qsTr("Current"),
              value: Format.price(p.current_price) },
            { label: qsTr("Unrealised PnL"),
              value: Format.signed(pnl),
              color: pnl >= 0 ? Style.upColor : Style.downColor },
            { label: qsTr("Leverage"),
              value: p.leverage === undefined
                     ? Format.dash : String(p.leverage) + "×" },
            { label: qsTr("Margin mode"),
              value: root.textOf(p.margin_mode) },
            { label: qsTr("Margin used"),
              value: Format.money(p.margin_used) },
            { label: qsTr("Stop loss"),
              value: stop > 0 ? Format.price(stop) : qsTr("none"),
              color: stop > 0 ? Style.text : Style.warning },
            { label: qsTr("Take profit"),
              value: take > 0 ? Format.price(take) : qsTr("none"),
              color: take > 0 ? Style.text : Style.tertiaryText },
            { label: qsTr("Liquidation"),
              value: Number(p.liquidation_price) > 0
                     ? Format.price(p.liquidation_price) : Format.dash },
            { label: qsTr("Opened"),
              value: Format.dateTime(Number(p.open_time)) }
        ]
    }

    background: Rectangle {
        radius: Style.radiusLarge
        color: Style.contentBackground
        border.width: 1
        border.color: Style.controlBorder
    }

    contentItem: ColumnLayout {
        spacing: Style.gapSmall

        Repeater {
            model: root.detailRows

            delegate: RowLayout {
                required property var modelData
                Layout.fillWidth: true
                spacing: Style.gap

                SelectableText {
                    Layout.preferredWidth: 120
                    text: modelData.label
                    color: Style.labelText
                    font.pixelSize: Style.fontSizeSmall
                }

                SelectableText {
                    Layout.fillWidth: true
                    text: modelData.value
                    color: modelData.color === undefined
                           ? Style.text : modelData.color
                    font.pixelSize: Style.fontSize
                    font.family: Style.monoFamily
                }
            }
        }
    }

    footer: RowLayout {
        spacing: Style.gapSmall

        Item { Layout.fillWidth: true }

        MacButton {
            text: qsTr("Close")
            onClicked: root.close()
        }
    }
}
