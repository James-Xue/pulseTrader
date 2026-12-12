# ETH 策略包规则基线

> 状态：**已批准**（2026-12-12 操作员决策）。本文是 ETH 策略包的唯一规则基线，
> 与 `docs/eth-strategy-separation.md`（架构与分阶段实施）配套。
> 变更 ETH 包必须先改本文，再改配置/代码。

## 1. 定位与所有权边界

ETH 策略包是**独立产品线**，只交易 Gate `ETH_USDT` 永续合约。它拥有自己的
实例、参数、调优与代码身份，任何 ETH 改动都不得改变以下四条黄金线：

1. GT Python 黄金团队（`gt/**`、`gt/config/*.json`）；
2. `trading.toml` / `trading.paper.toml` 里的 XAU/CFD C++ 策略；
3. L7 `gold_trader` 与 `risk/SuperTrend`；
4. 模拟→实盘黄金镜像与生成的黄金 live profile。

通用的 `StrategyParams` 默认值、XAU/CFD 配置、`gt/**`、`gold_trader` 和镜像
都在 ETH 包的变更范围之外。

## 2. 实例与命名

| 角色 | 名称（类/注册名/TOML name） | 运行时 id |
|---|---|---|
| 动量 | `eth_momentum_scalper` | `eth_momentum_scalper_ETH_USDT` |
| 均值回归 | `eth_mean_reversion_scalper` | `eth_mean_reversion_scalper_ETH_USDT` |
| SuperTrend | `eth_supertrend_scalper` | `eth_supertrend_scalper_ETH_USDT` |
| 追空信号源 | `eth_scalper` | `eth_scalper_ETH_USDT` |
| 五周期共振 | `eth_ema_resonance_scalper` | `eth_ema_resonance_scalper_ETH_USDT` |

规则：

1. 实例名必须等于类 `idPrefix()`；运行时 id 必须唯一（配置校验器会拒绝重复）。
2. 黄金侧名字冻结：`momentum_scalper`、`mean_reversion_scalper`、
   `supertrend_scalper`、`orderbook_scalper`、`iron_trader`、`xau_*`、
   `gold_trader` 及其 id 不得改动。
3. `trading.toml` 中 BTC_USDT 上的旧 `eth_scalper` 是**遗留信号源**
   （`signal_only`、不下单），已特批保留在 ETH 包之外，不得扩展或复用其名字。
4. 五个实例的权威定义在 `config/eth-pack.toml`；客户端生成 ETH profile 时
   原样拼入。

## 3. 执行语义

- **杠杆/保证金**：**200x，cross 全仓，禁止逐仓**（2026-12-12 操作员决策）。
  Gate `ETH_USDT` 的 `leverage_max = 200`；客户端杠杆接口固定使用
  `leverage=0&cross_leverage_limit=N`，即 cross。
- **挂单**：`order_type = "post_only"`，**强制挂单，不回落吃单**。无法在盘口
  挂住的信号直接丢弃，不允许转成市价单。Gate 合约 taker 手续费是 maker 的
  2.5 倍/边，吃单往返成本翻倍。
- **基本单位**：每单 **10 张 = 0.1 ETH**（1 张 = 0.01 ETH）。
- **费用**：一律向上取整到 0.0001 USDT（进一法），客户端显示 4 位小数。
- 市价单仅用于灾难/强制出场（venue 保护底、风控平仓）。
- **实盘路径**（2026-12-12 操作员决策）：ETH 模式会停掉黄金实盘引擎，由 8081
  真实账户引擎直接执行本包五个实例（200x cross、post-only、10 张、独立风控
  包络、写入 `data/trades.db`）。模拟账户在 8082 同步运行同一套策略。

## 4. 风控包络

| 项 | 值 |
|---|---|
| 单笔名义上限 | 600 USDT |
| 单品种名义上限 | 600 USDT |
| 最大同时持仓 | 2 |
| 日回撤 / 总回撤 | 50% / 50%（纸面 100 USDT 账本） |
| 纸面灾难止损 | 5%（venue tick 按观察到的 mark 执行） |
| 手动单 | **只读**：任何策略不得主动平/改/撤手动仓 |

## 5. 信号与状态

- 真实入场信号走聚合器；`eth_scalper` 每根 K 线的 Flat 是**状态发布**
  （`is_state = true`），只刷新 SignalBoard 的 `trend_state`/`spike`，
  **绝不进入平仓队列**。
- 只有非状态的 Flat 才是出场意图；平仓仅限该策略自己持有的仓位。
- 网格趋势门默认读 `eth_scalper_<symbol>`；可通过 `[grid].trend_gate_source_id`
  覆盖。

## 6. 参数来源与调优

1. 实例定义：`config/eth-pack.toml`（名称、杠杆、保证金、执行方式、单位、
   `custom_params`）。
2. 可热更新的原子参数：实例级 `atomic_params = { ... }`，启动时套用且重启
   保留；未知键直接拒绝启动。
3. AI 调参按 family 隔离：ETH 实例 `family = "eth"`，AI 的 delta 只作用于
   同 family 的句柄；ETH 的 `order_quantity` 按张数使用独立边界
   `[1, 1000]`，不受基础货币 0.1 上限影响。

## 7. 回测与验收

- 回测必须使用 `eth_*` 名称与 `ETH_USDT`，起点 **2026-08-01**，小网格 +
  样本外。
- 周期覆盖 **1m / 5m / 15m / 1h**，不预设。
- 同时报告 maker（2 bp/边，价格穿过挂单价成交）与 taker（5 bp/边）结果；
  maker 是默认执行方式，回测器的 maker 成交模型是推广前提。
- 纸面运行必须可按 `contributor_id` 归因到每个策略。
- 费后净边缘不显著为正 → 不推广实盘。

## 8. 回归闸门

| 闸门 | 证明什么 |
|---|---|
| 黄金 live/paper profile golden tests | ETH 改动不能改变黄金配置文本 |
| `gt/config/*.json` 校验 | GT 名册/阈值不变 |
| `test_paper_venue` CFD 用例 | 共享 venue 的 CFD 行为不变 |
| `test_strategy_registry` | ETH id 新增、黄金 id 不变 |
| ETH 回测（四周期、maker+taker、2026-08-01+、OOS） | 无正净边缘不得推广 |
| ETH 纸面 `contributor_id` 归因 | 每策略盈亏可测 |

反向闸门同样成立：CFD/黄金改动必须跑 ETH 包测试。

## 变更记录

- 2026-12-12：建立本基线；Phase 0 身份分离落地；操作员决定 200x cross、
  post-only 强制挂单、10 张单位、四周期回测、AI family 隔离。
