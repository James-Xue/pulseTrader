# Multi-Account Follow (Multiple Real Gate Accounts)

| Field | Value |
| ----- | ----- |
| Status | Implemented (branch `refactor/single-process-client`) |
| Date | 2026-12-16 |
| Related | [sim-account.md](sim-account.md) · [external-strategy-api.md](external-strategy-api.md) · [control-push.md](control-push.md) |

## 1. Goal

Bind several Gate.io accounts (each with its own API key/secret) in one
engine process so every real account independently follows the co-hosted
simulated account's XAUUSD CFD orders. The existing `[exchange]` account
remains the primary account (mirror target id `live`); additional accounts are
configured under `[[real_accounts]]` and get their own execution stacks.

Each account keeps its own positions, risk book, trade history, drawdown
baseline, manual-hedge registry and control socket. One account failing or
being toggled off never stops another account or the simulated book.

## 2. Architecture

```
pulsetrader trade (single process)
├── Primary live stack ([exchange], [control] 8081, mirror id "live")
├── SimAccountRuntime ([sim_account], 8082)
├── RealAccountRuntime N ([[real_accounts]], 8083+, own trade DB)
└── Embedded GT Python runtime
    ├── primary XauPackExecutor  (account_id="live"): signals + mirror
    └── follower XauPackExecutor per real account: mirror only
        (own state file, account path covers ALL sim positions)
```

- **One executor instance per real account.** The primary instance keeps
  signal-file processing and `external_state.json`; follower instances run
  with `handle_signals=False` / `write_external_state=False` and their own
  state file. Mirror state is also scoped by API-key fingerprint
  (`state.<scope>.json` for the primary when its key differs from
  `state.json.legacy-owner`, `state.<account-id>.<scope>.json` for followers),
  so switching a key never reuses another account's mirror records or arming
  flags.
- **Follower instances mirror every simulated position** through the
  account-mirror path, including `xau_pack:*` positions (their local
  `positions` state is empty, so the pack-owned exclusion does not apply).
  The primary keeps the dedicated pack mirror path.
- **Shared read-only market data.** Follower stacks borrow the primary CFD
  `MarketFeed` (ticker marks) and `SymbolRegistry` (XAUUSD contract metadata).
  No order, position, risk or ledger state is shared.
- **CFD only.** Follower stacks wire only the CFD REST client, executor and
  tracker. A misrouted futures/spot order fails closed.
- **Loopback control.** Each stack serves the same 45-method JSON-RPC API on
  its own loopback port (plaintext, like the primary 8081 today). The Python
  executor dials those ports; the Qt client attaches one `EngineController`
  per follower.

## 3. Configuration

```toml
[sqlite]
enabled = true
dbPath = "data/trades.db"          # shared market/kline DB
trade_db_by_account = true         # per-API-key trade records (see §5)

[[real_accounts]]
id = "acct-1a2b3c4d"               # [A-Za-z0-9_-]+, never "live"
name = "Gold account 2"
enabled = true
api_key = "..."                    # from_env:... works here too
api_secret = "..."
bind_address = "127.0.0.1"         # loopback only
control_port = 8083                # unique, must differ from primary/sim
db_path = "data/accounts/acct-1a2b3c4d/trades.db"
```

Rules enforced by `validateRealAccountsConfig`:

- No `[paper]`, no `testnet`, and a CFD execution path must be wired
  (`[execution] markets = ["cfd"]`, a CFD strategy, or `[gold_trader]`).
- Unique non-reserved ids, unique loopback control ports, unique DB files and
  **exclusive parent directories** (each directory holds that account's
  `drawdown-state.json` and `manual-hedge-orders.json`).
- Unknown keys / wrong TOML types inside `[[real_accounts]]` are hard errors.

The Qt client generates this block from the vault's follower list; db dirs
are `data/accounts/<vault-account-id>/trades.db`. The engine nests the
effective storage under the API-key scope (§5).

## 4. Mirror controls (schema 5)

`data/xau_pack/control.json` (owned by the Python executor, written by
`PackControl`) moves to `gt.xau_pack.control/5`:

```json
{
  "schema": "gt.xau_pack.control/5",
  "reverse": false,
  "sync_real": true,
  "members": {},
  "members_enabled": {},
  "accounts": {
    "live": {"enabled": true, "lot_multiplier": 1.0},
    "acct-1a2b3c4d": {"enabled": false, "lot_multiplier": 2.0}
  }
}
```

- **Global direction** (`sync_real` / `reverse`) and the `members` /
  `members_enabled` maps still apply to every account.
- **Per-account `enabled`** gates new opens only. Existing mirrored positions
  keep syncing SL/TP and close normally when the switch is turned off (the
  same "never orphan an open real leg" rule as the global switches).
  Re-enabling arms on the current book and **never retro-opens** positions
  that opened while disabled.
- **`lot_multiplier`** scales the simulated quantity:
  `real_lots = round_half_up(sim_lots × multiplier, 0.01)`, matching Gate's
  TradFi XAUUSD contract (`min_order_volume = 0.01`, `step_order_volume =
  0.01`). A result below 0.01 lot is skipped and marked ignored — never
  silently upsized. Existing positions keep their opened size; later opens
  use the new multiplier.
- A missing entry uses the fail-safe default: primary `live` is enabled
  (legacy files behave as before), followers stay off until explicitly
  enabled (the Qt Accounts page creates the entry).
- `set_control()` preserves the accounts map when callers omit it.

## 5. Per-API-key trade records (`core/AccountScope.hpp`)

Each distinct Gate API key/secret gets its own trade DB and account state:

```
<dbPath parent>/accounts/key-<16hex>/
    trades.db
    drawdown-state.json
    manual-hedge-orders.json
```

- The scope id is a stable 64-bit FNV-1a hash of the API key (a directory
  name, not a security primitive; the key itself is never stored or logged).
- Each stack's `drawdown-state.json` persists its own halt latch (`halted`,
  `halt_reason`, `halted_at_s`) and restores it before traffic starts; a
  manual halt/resume on a follower's control port is written immediately, and
  a corrupt existing state file starts that follower halted (3001).
- `[sqlite].dbPath` stays the shared market-data / kline DB and the
  simulated-account warmup source. Only the `TradeRecorder` (and drawdown /
  manual-hedge state) moves under the account scope when
  `trade_db_by_account = true`. The Qt-generated live profile and
  `trading.toml` enable it.
- **Legacy migration:** on first use,
  `<dbPath parent>/trade-db-legacy-owner` records the scope that owns the
  pre-existing `<dbPath>` trade history. If the legacy DB exists, the first
  key adopts it and writes its scope to the marker; a different key starts a
  fresh scoped DB. A fresh install records `none`, so a market DB created
  later is never mistaken for trades. The marker written on this machine is
  `key-d3c4ac38ad5b9a33` (the old account).
- Followers always nest under their configured `db_path` parent:
  `<configured parent>/<scope>/trades.db` (+ sibling state files), so editing
  a follower's credentials starts a fresh record set while the old rows stay
  preserved under the previous scope.
- `get_trade_history` reads the stack's own `TradeRecorder`, so each account's
  Dashboard card shows only its own history.

## 6. Qt client

- **Accounts page** (sidebar, `Ctrl+9`): lists the primary account and every
  bound follower; add / edit / delete (followers), read-only **Test** via
  `test_account`, follow switch and lot multiplier. Credentials live in the
  encrypted vault (`vault.bin`, `follow_accounts` array); the primary remains
  the profile's apiKey/apiSecret. Duplicate API keys are rejected.
- **Add/edit/delete requires a client restart**: account stacks are built
  from the generated config at engine startup. Follow switches and
  multipliers write `control.json` and apply live (subject to the global
  direction switches).
- **Dashboard**: one card and one positions table per account (SIM, LIVE, then
  followers). The primary real account uses the vault profile's account name
  as its title when set (falling back to LIVE); follower cards and tables use
  the follower's configured name. Each real account card carries Follow /
  multiplier controls and its own History button; the close confirmation names
  the specific account.
- **External orders master gate** (`[control] external_orders_enabled` /
  `set_external_orders`): every real stack — the primary and each follower —
  starts with the gate closed. The startup External orders confirmation and
  the dashboard External orders switch arm or disarm all of them together;
  follower stacks no longer force the gate open in `RealAccountRuntime`. A
  follower that connects after the operator's choice receives it
  automatically. Per-account Follow switches remain the separate
  executor-level control.
- **`test_account` control method**: builds a throwaway Gate REST client from
  the supplied key/secret using the engine's network/proxy settings and
  queries `cfd`, `futures` or `spot` account endpoints; returns
  `{ok, network, market, equity, available, currency}` or `{ok:false,error}`.
  Never places an order and never echoes the credentials.

## 7. Limitations (v1)

- XAUUSD CFD only; the simulated stack remains CFD-only.
- No per-account `sync`/`reverse` override or per-account × per-member matrix
  (direction and member switches are global).
- Credential changes need a full client restart (the embedded GT runtime
  cannot restart in the same process).
- Follower control sockets are loopback plaintext (same posture as 8081).
- Drawdown guard for followers watches the account's own CFD equity; deposits
  and withdrawals are adjusted with the same transfer-window logic as the
  primary heartbeat.
- `test_account` checks read access only; order placement is not exercised.
