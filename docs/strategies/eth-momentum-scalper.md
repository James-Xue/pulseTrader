# ETH 动量策略（eth_momentum_scalper）

> 状态：Phase 0 身份分离已落地（2026-12-12）。规则继承通用
> `momentum_scalper`（见 `docs/strategies/momentum-scalper.md`），本文只记录
> ETH 包的差异与验收。

## 1. 规则

1. 计算快/慢 EMA（默认 9/21，可在 ETH 包内调优），快线上穿慢线 → Buy，
   下穿 → Sell。
2. 置信度 = `clamp(|ema_fast - ema_slow| / ATR14, 0, 1)`。
3. 无冷却（继承通用类行为）。
4. 预热：慢线周期 + 1 根 K 线，至少 15 根。

## 2. ETH 包身份与执行

- 类：`EthMomentumScalper`（`src/strategy/eth/`），只覆盖
  `className()`/`idPrefix()`；规则、预热、置信度全部继承。
- 运行时 id：`eth_momentum_scalper_ETH_USDT`。
- 200x cross、`post_only` 强制挂单、每单 10 张（0.1 ETH）。
- family = `eth`，AI 调参不跨 family。

## 3. 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `ema_fast_period` | 9 | 快线周期（原子参数，可热更新） |
| `ema_slow_period` | 21 | 慢线周期（原子参数，可热更新） |
| `order_quantity` | 10 | 张数；ETH 独立边界 [1, 1000] |
| `min_confidence` | 0.6 | 入场置信度门槛 |

## 4. 验收

- 回测：1m/5m/15m/1h，2026-08-01 起，maker（2 bp/边）与 taker 各一份，
  小网格 + 样本外。
- 纸面：按 `contributor_id` 归因；禁止在市价单路径上验收。
- 回归：黄金 profile golden tests 必须保持通过。

## 变更记录

- 2026-12-12：建立 ETH 身份与规则文档。
