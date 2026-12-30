# MS client Debug / Release dual-build & release policy

> Version: v1.0 (2026-12-30) · Operator directive (2026-12-30, original wording): "希望能每次打一个 debug 版本和 release 版本的 ms 客户端，release 版本的客户端长期稳定的跑，而 debug 的 ms 客户端用来验证，等验证没问题了，才编译新的 release 的 ms 客户端，然后重新跑这个 release 的客户端。"
>
> Scope: the MS client = `pulseTraderQt` (this repo's single-process client: UI + embedded engine + embedded GT runtime).
> Mirrored (same policy, adapted per repo) in `22_virtual-office` (`docs/ms-client-debug-release-policy.md` + `docs/office-autonomy-charter.md` §5.1) and `11_gold-trader-mind` (`docs/ms-client-debug-release-policy.md`); versions and sha256 are recorded in `22_virtual-office/docs/adoption-decisions-2026-12-30.json`.
> This policy is the build/release procedure paired with charter §5.1 ("Last-Mile Authorization"). It does **not** relax §2 hard safety floor: no reading/copying/recording/committing keys or tokens; no real orders; no enabling/changing live mode; no modifying, resetting, or loosening risk/halt state.

## 1. Two build tracks and rules

| Build | Directory (convention, in `09_pulseTrader`) | Purpose | How it runs |
|---|---|---|---|
| **Debug (verification)** | `build_debug/` | Verify new changes / adoptions: startup smoke, logs / screenshots, diagnostics, tests | Temporary verification runs only; **never long-running** |
| **Release (long-running)** | `build_release/` | The operator's long-running MS client; the desktop entry points here | Long-running, single instance |

1. **Each release cycle produces both Debug and Release from the same source state** (same commit + same WIP manifest; only `CMAKE_BUILD_TYPE` and the build directory differ). **Build Debug first and verify; build Release only after Debug verification passes**; on failure do not build Release — keep only the Debug artifacts and record the failure.
2. Fixed pipeline: **change / adopt → build Debug → verify on Debug → (pass) back up old Release binary + state → build new Release → stop old Release → start new Release → post-restart health checks**.
3. **Only one MS client instance runs at a time** (stop the old instance before starting a new one; `data/engine.lock` single-instance lock). **Never** set `PULSE_ALLOW_MULTI_INSTANCES=1` for verification.
4. **Build source**: the merged commit (record the full HEAD SHA); no uncommitted changes by default. If the current long-running client contains operator-uncommitted WIP and the operator has not asked to drop it, Debug and Release must include the exact same WIP, and the dirty manifest (paths + sha256) must be recorded — the WIP is operator-owned and outside the adoption's validation scope.
5. **Verification environment**: verification that does not touch live / real data (unit tests, offscreen screenshots, demo/isolated data dirs) must not occupy the long-running client's data directory, locks, or ports. Real-data / live-path Debug verification uses a **maintenance window**: read-only snapshot + backups → stop old Release → start Debug → verify → (fail) restore old Release binary + state backups and restart the old version / (pass) stop Debug → build and start the new Release.
6. **Sanitized launch environment**: start the client from `~/.local/state/pulseTrader/launch.env` (mode 0600; non-sensitive keys only — `DISPLAY`, `WAYLAND_DISPLAY`, `XDG_RUNTIME_DIR`, `DBUS_SESSION_BUS_ADDRESS`, `XAUTHORITY`, `HOME`, `USER`, `PATH`, `LANG`, `LC_ALL`, `QT_IM_MODULE`, loopback proxies, etc.). **Never** inherit API tokens from a shell/agent environment; **never** copy or persist a full `/proc/<pid>/environ`; never write `*KEY*`/`*TOKEN*`/`*SECRET*`/`*PASSWORD*` values to records or logs.

## 2. Build commands (this repo: `~/1_Code/09_pulseTrader`)

Common options (matching the existing `build_single` configuration):

```bash
QT_PREFIX='/home/joey/.local;/home/joey/Qt/6.12.0/gcc_64'
COMMON=(
  -G Ninja
  -DPULSE_BUILD_QT_CLIENT=ON -DPULSE_ENABLE_SQLITE=ON -DPULSE_ENABLE_GT=ON
  -DPULSE_QT_BUILD_TESTS=ON -DPULSE_BUILD_TESTS=OFF
  -DPULSE_BUILD_DEMOS=OFF -DPULSE_USE_FETCHCONTENT=OFF
  -DPULSE_ASIO_INCLUDE_DIR=/usr/include
  -DCMAKE_PREFIX_PATH="$QT_PREFIX"
)
```

**Debug (verification)** — built first in every release cycle:

```bash
cd ~/1_Code/09_pulseTrader
cmake -S . -B build_debug "${COMMON[@]}" -DCMAKE_BUILD_TYPE=Debug
cmake --build build_debug --target pulseTraderQt tst_enginecontroller -j"$(nproc)"
# -> build_debug/client/qt/pulseTraderQt
```

**Release (long-running)** — build only after Debug verification passes (see §4 step 3):

```bash
cmake -S . -B build_release "${COMMON[@]}" -DCMAKE_BUILD_TYPE=Release   # configure may be done early; do not build early
cmake --build build_release --target pulseTraderQt -j"$(nproc)"        # only after verification passes
# -> build_release/client/qt/pulseTraderQt
```

**Full test suite (mandatory, §3.1 / §5.1.3)**: the Debug/Release trees use `PULSE_BUILD_TESTS=OFF` (Qt tests only); the full engine ctest runs in a separate, git-ignored build dir (do not reuse the tracked `build_verify/`):

```bash
cmake -S . -B build_test_release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DPULSE_ENABLE_SQLITE=ON -DPULSE_BUILD_QT_CLIENT=OFF -DPULSE_ENABLE_GT=OFF \
  -DSQLiteCpp_DIR=/home/joey/.local/lib/cmake/SQLiteCpp \
  -DCMAKE_PREFIX_PATH="/home/joey/.local"
cmake --build build_test_release -j"$(nproc)"
ctest --test-dir build_test_release --output-on-failure -j1 --timeout 120
# expect 1628/1628 (SQLite=ON, -j1); Qt tests: build_debug/tests/tst_enginecontroller (QT_QPA_PLATFORM=offscreen)
```

`.gitignore` must cover `build_debug/`, `build_release/`, `build_test_release/` (plus the existing `build_single/` etc.).

## 3. Debug verification checklist (required before every Release)

- [ ] Debug client starts: new PID alive; `/proc/<pid>/exe` points at `build_debug/client/qt/pulseTraderQt`; startup log shows **no new** errors/fatals (vs the pre-change baseline; known pre-existing warnings tolerated) and no new QML warnings; embedded GT runtime (`gt.runner` / `gt-team` / `gt-xau-pack`) starts.
- [ ] The intended change is observable (log behaviour / screenshot / smoke / targeted test).
- [ ] Configured local MCP port (default `8095`, or `PULSE_MCP_PORT`) is owned by the Debug PID; MCP `get_status`/`get_gt_status` respond.
- [ ] Single instance: old PID gone; exactly one `pulseTraderQt`; Debug PID holds `data/engine.lock`; listener ports (8081–8085/8090/8095 or configured) clean.
- [ ] Positions, orders and strategy state match the pre-restart snapshot; **halt/circuit-breaker latches are persisted in `drawdown-state.json` (`halted` / `halt_reason` / `halted_at_s`, requirement #29) and restored before traffic starts** — `trading_halted` and `haltReason` must already match the pre-restart state immediately after start (no re-latch wait); an existing corrupt/unreadable state file fails closed (`DrawdownLimitHit` 3001) until the operator resumes trading. First upgrade from a pre-#29 binary: a legacy v1 state file has no latch fields and loads as not halted, so a stack halted at deploy time only re-latches from the first equity snapshot — compare against the §4.2 snapshot and re-issue `halt_trading` if needed. No new live orders/fills during the observation window.
- [ ] Observation window ≥ 2 minutes and ≥ 1 complete heartbeat/equity-snapshot cycle (whichever is longer).
- [ ] Record evidence: PID, log path, key log lines, build/test counts, binary sha256.

## 4. Release rollout (only after Debug verification passes)

1. **Back up the old Release binary first** (before any build that overwrites the old path): `cp /proc/<old_pid>/exe ~/.local/state/pulseTrader/release-backups/<timestamp>/pulseTraderQt && chmod 600 ...`; verify and record its sha256 (must equal the running binary).
2. **Back up persistent state and take a read-only snapshot**: `data/accounts/*/*/drawdown-state.json`, `data/paper-state.json`, related trade DBs (paths + sha256); snapshot PID, cwd, log path, sanitized env whitelist, per-stack `trading_halted` / positions / orders.
3. **Build the new Release**: `cmake --build build_release --target pulseTraderQt -j"$(nproc)"` (on build failure: leave the old client untouched, stop and report).
4. **Stop the old Release client**: `SIGTERM`; wait for the engine log line `pulseTrader stopped. Goodbye.`. If the engine stopped but the process is still alive after 30 s, `SIGKILL` is allowed with the reason recorded; if the engine has not stopped within the timeout, stop the operation and ask the operator (do not force-kill a running engine). Confirm the old PID is gone and `data/*.lock` / ports are released.
5. **Start the new Release** with the sanitized `~/.local/state/pulseTrader/launch.env` (0600), original cwd, stdin `/dev/null`, `start_new_session`; redirect stdout/stderr to a new log file (e.g. `/tmp/pulsetrader-qt-<timestamp>.log`).
6. **Post-restart health checks** (observation window ≥ 2 minutes and ≥ 1 complete cycle): new PID alive and `/proc/<new_pid>/exe` points at `build_release/client/qt/pulseTraderQt` (sha256 matches); old PID gone; exactly one `pulseTraderQt` holding `data/engine.lock`; configured local MCP port owner PID == new PID; `get_status`/`get_gt_status` respond; log shows no new errors/fatals; the intended change is observable; per-stack positions/orders/strategy state match the snapshot; halt latches restored immediately and consistent with the snapshot (a corrupt state file must start halted, not open); no new live orders/fills in the window.
7. **Record**: old/new PID, log paths, backup path + sha256, binary sha256, build/test/verification evidence, rollback commands in `22_virtual-office/docs/adoption-<date>.md` and `adoption-decisions-<date>.json`.

## 5. Rollback

- **Code**: `git revert --no-commit <head> ^<base> && git commit` (whole batch) or per-commit reverse-order `git revert <sha>`; pushing the revert follows the operator's instruction; if a revert intersects operator dirty files, stop and ask.
- **Binary + state**: stop the new instance → restore the backed-up old Release binary and the §4.2 state backups → start the old Release → repeat §4 step 6 health checks.
- If both new and old versions fail: leave the client stopped/halted and notify the operator (no auto-retry loop).
- Record the rollback reason and result honestly.

## 6. Current state (snapshot 2026-12-30 10:10 CST; update as it evolves)

- **First dual-build and cutover completed** (2026-12-30 10:04–10:09 CST): `build_debug/` (Debug, verification) and `build_release/` (Release, long-running) built from the same source/options (264/264 targets, 0 C++ warnings): `build_debug/client/qt/pulseTraderQt` sha256 `daaa274d2d7f0ee1062f4a350295406e833e3ac1c9f2d15babfcdff067493b1c`; `build_release/client/qt/pulseTraderQt` sha256 `3522757de8c2f19993b92e6b7310353e06dd8de810a3128b1a430397465ff6eb`.
- **Long-running client**: old `build_single` Debug (PID 235332, 09:48 restart) -> new `build_release` Release (PID 267437, started 2026-12-30 10:07:02, log `/tmp/pulsetrader-qt-20261230-100702.log`). Old binary backup: `~/.local/state/pulseTrader/release-backups/20261230-1006/pulseTraderQt.build_single-debug` (sha256 `5f55beefcf6af356196384228a363a5d3a7371ec488fd6ced1d939ad812a3245`); state backup: `~/.local/state/pulseTrader/state-backups/20261230-1006/` (15 items + manifest.json).
- Desktop entry `~/.local/share/applications/pulsetrader.desktop` now points at `build_release/client/qt/pulseTraderQt` (old file backed up at `~/.local/state/pulseTrader/pulsetrader.desktop.bak-20261230-1009`). Launch env: sanitized whitelist `~/.local/state/pulseTrader/launch.env` (0600, 32 keys, no tokens).
- Post-cutover verification (10:09:39, 2m32s after start): single instance (only PID 267437; `data/engine.lock` held by the new PID; ports 8081–8085/8090/8095 all owned by the new PID); `/proc/<pid>/exe` and sha256 match the Release binary; log 107 lines, 0 error/fatal, 0 WINCTL, 0 preflight INFO / 3 slow WARN; all five stacks match the pre-switch snapshot (primary `halted=true`, `acct-11a5fbf5` `halted=true` re-latched at 10:09:16, others `false`; positions/orders/strategies 0/0); no new live orders/fills in the window. *(Historical, pre-#29: the latches were in-memory then and re-latched on the first post-restart heartbeat; requirement #29 now persists and restores them before traffic.)*
- Legacy `build_single/` kept: `build_single/apps/pulsetrader/pulsetrader` remains in use by MS Lab `ms-lab-paper.service` (outside this policy's MS client scope; unchanged until separately decided); `build_debug` is for future verification only.
- Operator uncommitted WIP (compiled identically into this Debug/Release pair; operator-owned, outside adoption validation; sha256 in `adoption-decisions-2026-12-30.json`): `client/qt/qml/Main.qml`, `client/qt/qml/pages/AccountsPage.qml`, `client/qt/qml/pages/DashboardPage.qml`.
