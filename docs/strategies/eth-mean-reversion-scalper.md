# ETH 均值回归策略（eth_mean_reversion_scalper）

> 状态：Phase 0 身份分离已落地（2026-12-12）。规则继承通用
> `mean_reversion_scalper`（见 `docs/strategies/mean-reversion-scalper.md`）。

## 1. 规则

1. 计算 `bb_period` 窗口的 SMA 与标准差，上/下轨 = SMA ± `bb_std_dev` × σ。
2. 价格触及或跌破下轨 → Buy（超卖）；触及或升破上轨 → Sell（超买）。
3. 置信度 = `clamp(穿透距离 / ATR14, 0, 1)`；ATR 不可用时用带宽归一化。
4. 预热：至少 `bb_period` 根 K 线。

## 2. ETH 包身份与执行

- 类：`EthMeanReversionScalper`（`src/strategy/eth/`），只覆盖
  `className()`/`idPrefix()`。
- 运行时 id：`eth_mean_reversion_scalper_ETH_USDT`。
- 200x cross、`post_only` 强制挂单、每单 10 张（0.1 ETH）。
- family = `eth`。

## 3. 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `bb_period` | 20 | 布林窗口（原子参数） |
| `bb_std_dev` | 2.0 | 标准差倍数（原子参数） |
| `order_quantity` | 10 | 张数；ETH 独立边界 [1, 1000] |
| `min_confidence` | 0.6 | 入场置信度门槛 |

## 4. 验收

- 回测：1m/5m/15m/1h，2026-08-01 起，maker（2 bp/边）与 taker 各一份，
  小网格 + 样本外。
- 纸面：按 `contributor_id` 归因。
- 回归：黄金 profile golden tests 必须保持通过。

## 变更记录

- 2026-12-12：建立 ETH 身份与规则文档。
