# ETH SuperTrend 策略（eth_supertrend_scalper）

> 状态：Phase 0 身份分离已落地（2026-12-12）。规则继承通用
> `supertrend_scalper`（见 `docs/strategies/supertrend-scalper.md`）。

## 1. 规则

1. 计算 `supertrend_period` 窗口 ATR；中轨 = (H+L)/2，上/下轨 =
   中轨 ± `supertrend_multiplier` × ATR。
2. 最终带只朝当前趋势方向收紧；价格上穿 SuperTrend → Buy，下穿 → Sell。
3. 置信度 = `clamp(|close - supertrend| / ATR, 0, 1)`。
4. 状态提交契约：除 `atr <= 0` 提前退出外，每次评估都提交滚动状态；
   冷却拦截信号也提交状态（继承通用类）。
5. 预热：`supertrend_period + 1` 根 K 线。

## 2. ETH 包身份与执行

- 类：`EthSuperTrendScalper`（`src/strategy/eth/`），只覆盖
  `className()`/`idPrefix()`。
- 运行时 id：`eth_supertrend_scalper_ETH_USDT`。
- 200x cross、`post_only` 强制挂单、每单 10 张（0.1 ETH）。
- family = `eth`。

## 3. 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `supertrend_period` | 10 | ATR 周期（原子参数） |
| `supertrend_multiplier` | 3.0 | ATR 倍数（原子参数） |
| `order_quantity` | 10 | 张数；ETH 独立边界 [1, 1000] |
| `min_confidence` | 0.6 | 入场置信度门槛 |

## 4. 验收

- 回测：1m/5m/15m/1h，2026-08-01 起，maker（2 bp/边）与 taker 各一份，
  小网格 + 样本外。
- 纸面：按 `contributor_id` 归因。
- 回归：黄金 profile golden tests 必须保持通过。

## 变更记录

- 2026-12-12：建立 ETH 身份与规则文档。
