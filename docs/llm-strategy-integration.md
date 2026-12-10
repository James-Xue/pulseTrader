# LLM × Strategy Integration — Design Study (2026-12)

> Scope: how to combine an LLM with the XAUUSD CFD strategy stack to improve
> return, performance and stability **without** weakening the deterministic
> risk shell. This document records the conclusions of a multi-agent study
> (reconnaissance → three independent designs → adversarial review →
> synthesis) grounded in the code at `refactor/single-process-client`.

## 1. The binding constraint is account geometry

The live CFD account is ~60 USD. One minimum lot of XAUUSD (0.01) is
0.01 × 100 oz × ~3,750 = **~3,750 USD notional ≈ 60× equity**. At 1000×
leverage the margin is only ~3.75 USD, but the **loss is not capped**:

- a 1% adverse gold move ≈ 38 USD ≈ 60% of equity;
- a 5–8 USD structural stop is 8–13% of equity;
- the 20% daily breaker is only 12 USD away — one or two stops.

Sizing has no degrees of freedom (0.01 lot is indivisible). Any proposal that
assumes "scale position size with confidence" is not implementable.

## 2. What the evidence already says

From `11_gold-trader-mind` research and the current code:

- v10 5m/1m: +0.22 bp gross (t = 0.81), no edge even at zero cost.
- sunny 5m/1m: out-of-sample −9.08 bp (t = −2.11), no edge.
- bouncy 1m: 2,046 stop-outs in 2,132 trades, no edge.
- supertrend 1m and 15m trend: no 2026 backtest; 15m needs ~900×1m bars
  while the engine warm-up feeds 500.
- The 7.7 bp round-trip quoted in older notes is BTC futures; XAUUSD CFD is
  ~0.5–0.8 bp (6 USD/lot commission on the buy leg + ~0.09 USD spread).

An LLM cannot turn negative expectancy into positive expectancy. The
existing L4 loop (same 10 deltas for every handle, 10×1m bars of context,
cannot reach GT member parameters, and `[ai]` absent from the SPC profile)
is not the answer.

## 3. What the LLM may and may not do

May:

- slow veto / regime gating (tighten only);
- event-calendar compilation into approved blackout windows;
- offline research: hypotheses, backtest code, falsification criteria;
- post-trade attribution and review;
- bounded parameter *proposals* that a deterministic scoreboard promotes.

May not:

- generate 1m direction signals or entries;
- size, place, close orders, or change SL/TP/leverage;
- run in the hot path L1→L3→L6→L7→L8;
- judge its own backtest results;
- receive the control socket / MCP tools (prompt-injection → orders).

## 4. Four integration patterns, ranked by expected value

### 4.1 Offline research compiler (highest EV, zero online risk)

The LLM reads per-member round trips, MFE/MAE, regime buckets and the 1m
history; it writes hypotheses, backtest code and **falsification criteria**.
A deterministic backtest decides; a human signs off. Reuse
`app/backtest.py`, `celue/xau_walkforward.py`, `app/metrics.py`. Run
out-of-process, never with control-socket access. Frozen promotion gate:
from 2026-08-01, CFD cost, 2× cost, pooled OOS same sign t ≥ 2, ≥30
trades/bucket, neighbourhood not collapsing, report the number of trials.
This is the only path that can plausibly create real alpha.

### 4.2 Event calendar + deterministic blackout (medium EV, lowest cost)

The LLM only compiles a calendar (FOMC/CPI/NFP/geopolitics) into a proposal;
the operator approves `data/events.json` (UTC). `NewsGate` and the GT
`leader._approve` reject **new** entries in T−30m…T+15m; existing positions
are untouched. The gate file is never written by the LLM, windows do not
depend on LLM freshness, self-generated blackouts are ≤30 minutes and do not
latch. Value: fewer event-driven stops and drawdowns, not alpha.

### 4.3 Veto-only slow governor (unproven EV, medium risk)

Every 15 minutes a strict-schema packet (regime, per-member allow/veto,
max_concurrent, event windows). Deterministic code may only tighten: take
the minimum, union the vetoes, downgrade the regime. The mirror side
(`xau_pack/executor.py::_account_open`) is account-level, so a team-only
veto is not enough; an account-level deterministic gate is a prerequisite.
Validation: ≥4 weeks shadow, four paired arms (off / on / shuffled /
deterministic rule), GO only when the paired-day net-PnL 95% CI lower bound
is >0 and drawdown does not increase, in two non-overlapping windows, with
≥30 judgeable vetoes. Existing evidence supports drawdown reduction only.

### 4.4 Weekly preset gauntlet (low EV, medium cost)

The LLM proposes 1–3 complete presets per week from a pre-registered
allowlist; a real walk-forward gauntlet (historical cutoff + embargo) plus
absolute floors (OOS net > 0 and every fold > 0) decides; the operator
signs. Apply only at startup or while flat. Power check first: 2 bp effect
with 8 bp/trade dispersion needs ~240 paired trades; sunny has 19, 15m ~130
per fold — INSUFFICIENT. If no PASS in 8 weeks, tuning is not the lever.

## 5. Roadmap

### P0 — this week, deterministic only

1. Turn NO-EDGE / unverified members off in the pack control file
   (operator decision).
2. Confirm the single live configuration. Note: the systemd service is
   currently inactive/disabled; the live engine is the Qt-generated profile
   (20%/40%, 12k) while `trading.toml` is 2%/5%, 6k — **never mix them**.
3. Add an aggregate opening-risk gate before `reserveNotional`:
   `Σ |entry − SL| × qty × quanto ≤ equity × 5%`, and limit live
   same-symbol/direction positions to 1.
4. Persist CFD 1m klines; fix the 15m member's 900-bar warm-up.
5. Backtest: add `--fee-usd-per-lot` / `--spread-usd`, make EDGE
   out-of-sample-only.

Kill criterion: if a 0.01-lot position cannot fit a 3 USD structural stop,
live auto-trading should stop — that is the geometry, not a bug.

### P1 — 1–2 months

Build the deterministic baseline (regime features, approved event windows,
four-arm team replay). The LLM works only as the weekly offline research
compiler. No online LLM until the deterministic arm beats the base; then at
most a Haiku-class veto with a hard budget. Kill: 4–6 weeks shadow with no
significant improvement → never enable online LLM.

### P2 — research bets

Real walk-forward preset gauntlet; new information sources (post-event
confirmation, 15m/1h, DXY/COT/real rates); LLM as a hypothesis falsifier
(invalidation criteria and minimum sample first). Kill: 8 weeks without a
PASS → pivot to new rules and cost structure.

## 6. Red lines

1. LLM never in the hot path; only an out-of-process file producer or
   TaskQueue worker.
2. Never sizing, orders, closes, SL/TP, or leverage; only veto/allow,
   bounded presets, offline artefacts. The only order path remains
   `OrderFlowExecutor` → `RiskManager` → `TeamLeader._approve`.
3. No future data: only `closed=1` bars, UTC candle `open_time`,
   walk-forward with embargo, decision timestamps persisted.
4. Every claim needs OOS evidence (2026-08-01+, CFD cost, 2× cost, pooled
   OOS same sign, t ≥ 2, ≥30 trades/bucket, trial count reported). LLM
   confidence is not evidence.
5. The deterministic risk shell stays authoritative; the LLM may only
   tighten it.

## 7. Do not do

- 1m direction signals or entries (falsified).
- LLM sizing, "0.5× risk", leverage changes (0.01 lot is indivisible).
- Changing SL/TP or the `sync_real` / `auto_trade` / `external_orders` /
  `control.json` switches (operator authority).
- The 5-minute global-delta loop (hits the hard bounds in 20–125 minutes and
  tunes the wrong object).
- Treating uncalibrated confidence as a threshold.
- Calling the LLM inside a backtest, or letting it judge backtest results.
- Applying the BTC futures 7.7 bp cost to XAUUSD CFD.
- Giving the LLM the control socket or MCP tools.
- Unbounded/24h blackouts.
- Promising that an online overlay increases returns — the evidence supports
  drawdown reduction only.

## 8. Metrics to track

Daily drawdown vs the 12–14 USD breaker; max drawdown; Sharpe/Calmar;
PBO/deflated Sharpe with the number of trials; daily trade count; measured
spread/slippage per round trip; MFE/MAE; exit-reason mix; regime-conditional
n/net/t (≥30 trades/bucket); veto precision and the counterfactual PnL of
blocked trades; sim-live mirror deviation; per-trade preset/cycle attribution.

## 9. Implementation pointers

- Live risk envelope: `src/risk/RiskManager.*`, `src/risk/PositionManager.*`,
  `src/control/EngineServices.cpp::openOrder`.
- Mirror: `gt/app/xau_pack/executor.py` (`_account_open`, `_account_resolve`,
  `_account_close`), `gt/app/pt_control.py` (control timeout).
- Team: `gt/app/team/leader.py::_approve`, `gt/config/team.paper.json`.
- GT runner: `gt/app/runner.py`.
- Backtest: `11_gold-trader-mind/app/backtest.py`,
  `11_gold-trader-mind/celue/xau_walkforward.py`.
- Existing AI layer (not the answer, but the seam):
  `src/ai/AiPipeline.*`, `src/ai/ParamAdvisor.*`, `src/heartbeat/*`.
