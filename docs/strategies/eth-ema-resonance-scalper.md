# ETH 五周期 EMA 共振策略（eth_ema_resonance_scalper）

> 状态：Phase 0 身份分离已落地（2026-12-12）。规则继承通用
> `ema_resonance_scalper`（见 `docs/strategies/ema-resonance-scalper.md`）。

## 1. 规则

1. 五条 EMA（默认 7/14/30/60/200）严格多头排列
   （ema7 > ema14 > ema30 > ema60 > ema200）→ 多头共振；严格反向 → 空头共振；
   其余无信号。
2. **状态迁移触发**：只在共振 regime 变化时发一次信号，持续期间不重复。
3. 置信度 = `clamp(|ema7 - ema200| / ATR, 0, 1) × res_conf_scale`。
4. 预热：最慢周期 + 1 根 K 线（默认 201）。
5. 不发布每根 K 线的 Flat 状态（v1 语义）。

## 2. ETH 包身份与执行

- 类：`EthEmaResonanceScalper`（`src/strategy/eth/`），只覆盖
  `className()`/`idPrefix()`；通用 `EmaResonanceScalper` 继续服务遗留 BTC
  信号源，名字不得改。
- 运行时 id：`eth_ema_resonance_scalper_ETH_USDT`。
- 200x cross、`post_only` 强制挂单、每单 10 张（0.1 ETH）。
- family = `eth`。

## 3. 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `res_ema_p1..p5` | 7/14/30/60/200 | 五条 EMA 周期（构造时读取） |
| `res_conf_scale` | 2.0 | 置信度缩放（ETH 标定） |
| `order_quantity` | 10 | 张数；ETH 独立边界 [1, 1000] |
| `min_confidence` | 0.6 | 入场置信度门槛 |

## 4. 验收

- 回测：1m/5m/15m/1h，2026-08-01 起，maker（2 bp/边）与 taker 各一份，
  小网格 + 样本外。
- 纸面：按 `contributor_id` 归因。
- 回归：黄金 profile golden tests 必须保持通过。

## 变更记录

- 2026-12-12：建立 ETH 身份与规则文档。
