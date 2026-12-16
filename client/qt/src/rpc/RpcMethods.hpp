#pragma once

#include <QString>

namespace pulse::client::methods
{

/// Control-plane method names. These are identical to the MCP tool names on
/// the engine side, so a rename here is a protocol break on both surfaces.
///
/// The poll methods below are read-only. `kClosePosition` is the single write
/// method the SPC client uses: the dashboard's per-row Close buttons send it
/// for CFD positions. Every other mutation (open, cancel, parameter writes,
/// grid/trigger control) still belongs to the CLI/MCP.
inline const QString kGetStatus = QStringLiteral("get_status");
inline const QString kGetAccount = QStringLiteral("get_account");
inline const QString kGetPositions = QStringLiteral("get_positions");
inline const QString kGetOrders = QStringLiteral("get_orders");
inline const QString kGetTradeHistory = QStringLiteral("get_trade_history");
inline const QString kGetSignals = QStringLiteral("get_signals");
inline const QString kGetMarket = QStringLiteral("get_market");

/// Gold Traders page (read-only). `list_strategies` returns a top-level array;
/// the other two return objects.
inline const QString kListStrategies = QStringLiteral("list_strategies");
inline const QString kGetStrategyParams = QStringLiteral("get_strategy_params");
/// Per-strategy runtime controls (ETH team view). All three answer with the
/// refreshed list_strategies array.
inline const QString kSetStrategyTrading =
    QStringLiteral("set_strategy_trading");
inline const QString kPauseStrategy = QStringLiteral("pause_strategy");
inline const QString kResumeStrategy = QStringLiteral("resume_strategy");
/// Per-strategy aggregate PnL/fees/win-rate (ETH team view).
inline const QString kGetStrategyPerformance =
    QStringLiteral("get_strategy_performance");
inline const QString kGetRisk = QStringLiteral("get_risk");
inline const QString kGetGoldTrader = QStringLiteral("get_gold_trader");
/// Embedded GT runtime status (process-global; P4 pins it to the sim stack).
inline const QString kGetGtStatus = QStringLiteral("get_gt_status");

/// Write method: close an open position by its engine `position_id`.
/// A missing `quantity` means "close the whole position"; the engine routes
/// CFD closes through the exchange's close endpoint (or the paper venue) and
/// answers synchronously, so the row disappears on the immediate re-poll.
inline const QString kClosePosition = QStringLiteral("close_position");

/// Read-only credential probe for the Accounts page: sends a key/secret pair
/// to the engine, which queries the chosen market's account endpoint and
/// reports the venue verdict + balance summary. The engine never places an
/// order and never echoes the key.
inline const QString kTestAccount = QStringLiteral("test_account");

/// Write method: arm or kill the engine's independent external-order gate
/// (`[control] external_orders_enabled`). While false the engine refuses
/// caller-authoritative opens — the path the GT runtime and the sim→real
/// mirror use — at the top of open_order, before risk and before the
/// idempotency cache. The reply carries the authoritative new value.
inline const QString kSetExternalOrders = QStringLiteral("set_external_orders");

/// Operator manual-hedge registry. All three answer with the refreshed
/// `{"schema":1,"hedges":[...]}` object; add/remove also re-poll positions so
/// the HEDGE badge appears/disappears immediately.
inline const QString kListHedgeOrders = QStringLiteral("list_hedge_orders");
inline const QString kAddHedgeOrder = QStringLiteral("add_hedge_order");
inline const QString kRemoveHedgeOrder = QStringLiteral("remove_hedge_order");

} // namespace pulse::client::methods
