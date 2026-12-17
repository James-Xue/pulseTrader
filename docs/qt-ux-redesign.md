# Qt client UX redesign (2026-12-04)

This document records the audit that motivated the redesign, the principles the
new UI follows, and the concrete changes. It is the reference for future work
on `client/qt`.

## 1. Why

An eight-dimension audit of the Qt client (shell/navigation, dashboard and
positions, orders/history, market/signals, gold/team, onboarding/settings,
design system, controller data layer) produced 186 findings: 43 high, 100
medium, 43 low. The recurring themes were:

1. **Identity is ambiguous.** The only paper-vs-live marker was a 10 px badge
   drawn with a hardcoded purple; testnet and live looked identical, and the
   window title never changed.
2. **Freshness is invisible.** The chrome showed one 8 px dot driven by the
   fast socket only. No panel could say how old its data was, so a dropped
   REST socket left balances and positions rendering as if live.
3. **State is conflated.** "No rows" rendered during the first poll, after a
   disconnect, and after a failed fetch. "Connecting" was labelled
   "disconnected". Empty, loading, stale and error were indistinguishable.
4. **The shell can trap the operator.** A failed engine launch still latched
   the dashboard; Settings' "Stop engine & sign out" left `connectRequested`
   set, so the vault locked but the login page could never come back.
5. **Money comes after telemetry.** The dashboard led with engine uptime,
   network and strategy counts; equity, PnL and margin were below the ledger
   reconciliation card.
6. **Every page re-implemented the design system.** Headers, table headers,
   badges, number formatting and empty states were copied 2-5 times with
   drifting values; only some controls showed keyboard focus.
7. **Read-only was accidentally opaque.** The client is deliberately
   read-only — order placement and position closing stay in the CLI/MCP — but
   the UI never said so, and positions omitted leverage, SL/TP, liquidation
   and the copyable `position_id` an operator needs when acting elsewhere.

## 2. Principles

1. **Truth before polish.** Every screen answers: which engine, is the data
   fresh, and is this empty or not loaded?
2. **Money first.** Equity, PnL, exposure and open positions precede engine
   telemetry.
3. **One primitive, one owner.** Shared components own headers, pills,
   states, dialogs and formatting; pages compose them.
4. **Destructive actions ask first.** Sign-out / engine-stop goes through a
   confirmation dialog with Cancel as the default.
5. **Keyboard is a path, not a bonus.** `Ctrl+1`..`Ctrl+8` switch pages,
   `Escape` cancels dialogs, controls show a focus ring.
6. **Read-only boundary stays.** This redesign adds no order placement,
   position closing or parameter writes. Those remain in the CLI/MCP, where
   confirmation and authority live. The UI instead makes read-only status
   actionable and copyable. **SPC exception (2026-12-09):** the
   `refactor/single-process-client` dashboard adds one confirmed, per-row
   **Close** button for CFD positions on both the SIM and LIVE cards; every
   other mutation still belongs to the CLI/MCP.

## 3. Design system changes

`Style.qml` gains:

- mode tokens: `mode` (`live` | `testnet` | `paper`), `modeColor`,
  `modeTint`, per-mode colours;
- semantic text/surface tokens: `labelText` (contrast-safe table/field
  labels), `disabledText`, `disabledSurface`, `disabledBorder`,
  `warningSurface`, `dangerSurface`, `hoverRow`, `focusRing`;
- `monoFamily` for tabular numbers.

New components (`qml/components/`):

| Component | Purpose |
|---|---|
| `Format.qml` (singleton) | price/money/qty/PnL/age/time formatting with one dash convention |
| `PageHeader.qml` | page title, subtitle, status pills, right-aligned actions |
| `StatusPill.qml` | tone-aware badge (neutral/success/warning/danger/paper/live/accent) |
| `StateView.qml` | explicit loading / empty / error / ready states with an action |
| `FreshnessLabel.qml` | "updated 3s ago", warning colour past a threshold |
| `SectionCard.qml` | titled, optionally collapsible card with a consistent body |
| `ConfirmDialog.qml` | modal confirm with destructive variant and Escape-to-cancel |
| `NavIcon.qml` | Canvas-drawn sidebar icons (no icon fonts/assets) |

Existing controls gain a visible focus ring and a real disabled style
(`MacButton`, `MacCheckBox`, `MacSwitch`, `MacSegmentedControl`; the text
field and combo box already show an accent border).

## 4. Shell and navigation

- **Mode identity**: a `LIVE` / `TESTNET` / `PAPER` pill plus the control
  endpoint (`127.0.0.1:8081|8082`) moves into every page header, and the
  title bar reflects the mode colour.
- **Sidebar**: icons, three groups (Trading, Markets, Automation) plus
  Settings, `Ctrl+1..8` shortcuts, hover shortcut hints. A header chevron
  (and `Ctrl+B`) collapses the rail to a 56 px icon-only strip; the collapsed
  state persists under `[ui] sidebarCollapsed` and the icons show tooltips.
- **Shortcuts**: fifteen configurable actions live in `ShortcutRegistry`
  (navigation, sidebar, next/previous page, refresh, Settings, theme and
  language). Bindings are stored as JSON under `[shortcuts] overridesJson`;
  Settings → Keyboard shortcuts offers Change / Reset / Reset all and a capture
  dialog with conflict detection and a Disable option. Global shortcuts are
  muted while capture is open so the pressed chord reaches the dialog.
- **Status**: four honest states (Connected / Connecting / Reconnecting /
  Disconnected) plus a data-age label from the controller's
  `lastStatusMs`.
- **Error banner**: composes controller, launcher and account errors with a
  timestamp, Retry and Dismiss; the last error is no longer erased by an
  unrelated successful poll.
- **Session safety**: `connectRequested` is set only after a successful
  engine start, sign-out always clears it, and `showShell` requires an
  unlocked vault (except the headless `PULSE_CLIENT_HOST` path).

## 5. Page changes

- **Dashboard**: two CFD account cards, SIM (8082) first then LIVE (8081), show
  equity, unrealised PnL, open positions and margin side by side. The page is
  scoped to CFD while the gold desk is the only active business line: no
  market tabs and no spot/futures legs — positions, orders and engine
  telemetry live on their dedicated pages. A second read-only EngineController
  mirrors the port the primary is not using, so both engines can run together
  (the engine takes separate lock files). Presence is explicit: a stopped
  engine renders dashes plus a start hint, and a connected engine that does not
  report the CFD leg says so instead of showing a flat account.
- **Settings → Paper engine**: starts/stops a simulated engine the client owns
  (`EngineLauncher::startPaper`, `trading.paper.toml`, no live credentials) and
  reports whether the dashboard's SIM card is attached.
- **Positions**: totals row, leverage / SL / TP / liquidation columns, a
  row detail dialog with copyable `position_id`, explicit states.
- **Orders**: headline figures come from the engine's authoritative summary,
  filter combos no longer lose their binding, the market filter applies to
  history, rows clear on reconnect, explicit states.
- **Signals**: the aggregator consensus row is pinned above the list; cards
  show symbol, market, relative age and staleness; a disconnected state dims
  the list.
- **Market**: an explicit feed state machine (connecting / warming / live /
  stale / failed) replaces the always-"collecting" placeholder.
- **Gold Traders**: four-state supervisor badge (unknown/arming, armed,
  disabled, failed), "no stop" rendered as `—` with a warning, freshness.
- **Team**: presence flags prevent paper-only figures rendering as 0.00 on a
  live engine; capital, allocation, reserve and per-member budget/utilisation
  are visible.
- **Settings / Profile**: sign-out confirmation, one-click return to the
  connection profile (paper/live switch without restarting), a scrollable
  profile at the minimum window size, and the gold preset fixed for
  underscore-less CFD symbols (`XAUUSD`).

## 6. Controller changes

- Per-poll freshness: `lastStatusMs`, `lastPositionsMs`, `lastOrdersMs`,
  `lastAccountMs`, `lastSignalsMs`, `lastHistoryMs`, `lastGoldMs` plus
  `freshnessChanged`.
- Per-kind error retention: an error is cleared only by a successful poll of
  the same kind; `lastError` surfaces the newest outstanding one.
- `signalAggregate` exposes the `get_signals.aggregate` object that was
  previously discarded.
- `endpoint` exposes the connected host:port.
- `connectToEngine` clears account-scoped state (positions, orders, history,
  team, paper ledger) so one engine's rows can never be read under another's
  header.

## 7. Verification

1. `cmake --build build_qt_main -j` completes without QML warnings.
2. Existing Qt tests (`ctest -R 'rpcclient|dataserver|enginecontroller|...'`)
   stay green.
3. Offscreen smoke run against `tools/demo_engine.py` with
   `PULSE_CLIENT_HOST/PORT`, checking stderr for QML errors and exercising
   every page through the controller.
4. Manual checklist: mode pill, freshness, states, confirm dialog,
   shortcuts, minimum-size layout.

## 8. Non-goals

- No order entry, close, reduce or parameter-write actions in the client.
- No chart-engine rewrite; the Market page state machine is the change.
- No visual rebrand: the macOS-inspired shell and token palette stay.
