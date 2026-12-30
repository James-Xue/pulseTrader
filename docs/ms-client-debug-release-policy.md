# MS client Debug / Release dual-build & release policy

> Operator directive (2026-12-30, original wording): "希望能每次打一个 debug 版本和 release 版本的 ms 客户端，release 版本的客户端长期稳定的跑，而 debug 的 ms 客户端用来验证，等验证没问题了，才编译新的 release 的 ms 客户端，然后重新跑这个 release 的客户端。"
>
> Scope: the MS client = `pulseTraderQt` (the single-process client in this repo: UI + embedded engine + embedded GT runtime).
> Mirrored (same policy, adapted per repo) in `22_virtual-office` (`docs/ms-client-debug-release-policy.md` + `docs/office-autonomy-charter.md` §5.1) and `11_gold-trader-mind` (`docs/ms-client-debug-release-policy.md`).
> This policy is the build/release procedure paired with charter §5.1 ("Last-Mile Authorization").

## 1. Two build tracks

| Build | Directory (convention) | Purpose | How it runs |
|---|---|---|---|
| **Debug (verification)** | `build_debug/` | Verify new changes / adoptions: startup smoke, logs / screenshots, diagnostics, tests | Temporary verification runs only; **never long-running** |
| **Release (long-running)** | `build_release/` | The operator's long-running MS client; the desktop entry points here | Long-running, single instance |

Rules:

1. **Every MS client build cycle produces BOTH a Debug and a Release build** — same source, same CMake options; only `CMAKE_BUILD_TYPE` and the build directory differ.
2. Fixed pipeline: **change / adopt → build Debug → verify on the Debug client → once verified, build the new Release → stop the old Release client → start the new Release client → post-restart verification**.
3. Verification fails: **do not build / ship a new Release**; the old Release client stays untouched; record the failure honestly.
4. Only one MS client instance runs at a time (stop the old instance before starting a new one; `data/engine.lock` single-instance lock).
5. Debug and Release use the same runtime environment (env, config files, data directories, log conventions).

## 2. Build commands (this repo: `~/1_Code/09_pulseTrader`)

Common options (matching the existing `build_single` configuration):

```bash
cd ~/1_Code/09_pulseTrader
QT_PREFIX='/home/joey/.local;/home/joey/Qt/6.12.0/gcc_64'
COMMON=(
  -G Ninja
  -DPULSE_BUILD_QT_CLIENT=ON -DPULSE_ENABLE_SQLITE=ON -DPULSE_ENABLE_GT=ON
  -DPULSE_QT_BUILD_TESTS=ON -DPULSE_BUILD_TESTS=OFF
  -DPULSE_BUILD_DEMOS=OFF -DPULSE_USE_FETCHCONTENT=OFF
  -DPULSE_ASIO_INCLUDE_DIR=/usr/include
  -DCMAKE_PREFIX_PATH="$QT_PREFIX"
)

# Debug (verification) -> build_debug/client/qt/pulseTraderQt
cmake -S . -B build_debug "${COMMON[@]}" -DCMAKE_BUILD_TYPE=Debug
cmake --build build_debug --target pulseTraderQt -j"$(nproc)"

# Release (long-running) -> build_release/client/qt/pulseTraderQt
cmake -S . -B build_release "${COMMON[@]}" -DCMAKE_BUILD_TYPE=Release
cmake --build build_release --target pulseTraderQt -j"$(nproc)"
```

(Add `--target tst_enginecontroller` when the client tests are needed.)

## 3. Debug verification checklist (required before every Release)

- [ ] Debug client starts: new PID alive; startup log has no `[error]` / fatal and no new QML warnings.
- [ ] The intended change is observable (log behaviour / screenshot / smoke / targeted test).
- [ ] Ports and interfaces are healthy (e.g. `127.0.0.1:8095` MCP listening).
- [ ] Positions, drawdown baselines and halt/latch state match the pre-restart snapshot (must **not** be reset).
- [ ] Record evidence: PID, log path, key log lines, build/test counts.

Automated tests (as applicable): `tst_enginecontroller`, full `ctest` (Release `SQLite=ON` build), etc.

## 4. Release rollout (only after Debug verification passes)

1. Build the new Release: `cmake --build build_release --target pulseTraderQt -j"$(nproc)"`.
2. Back up the previous Release binary for rollback: e.g. `cp -a build_release/client/qt/pulseTraderQt /tmp/pulseTraderQt.release.bak`.
3. Snapshot the old instance: PID, cwd, env (`/proc/<pid>/environ`), log path, read-only positions/orders/halt state.
4. Stop the old Release client gracefully: `SIGTERM`, wait for exit. The engine logs `pulseTrader stopped. Goodbye.`; if the engine has stopped but the GUI process is still alive after 15 s, `SIGKILL` is allowed with the reason recorded.
5. Start the new Release client with the **original environment and cwd**, redirecting stdout/stderr to a new log file (e.g. `/tmp/pulsetrader-qt-<timestamp>.log`).
6. Post-restart health checks: new PID alive; log has no fatal / new error; `127.0.0.1:8095` listening; intended change observable; positions and risk/halt state match the snapshot.
7. Record: old/new PID, log paths, build & verification evidence, rollback commands in `22_virtual-office/docs/adoption-<date>.md` and `adoption-decisions-<date>.json`.

## 5. Rollback

- Code: `git revert <sha>` (or restore the previous commit).
- Binary: restore the backed-up Release binary, restart the old Release client, repeat steps 4–6 of §4.
- Record the rollback reason and result honestly.

## 6. Current state & transition (snapshot 2026-12-30; update as it evolves)

- `build_single/` is the existing **Debug** combined build: `build_single/client/qt/pulseTraderQt` (client) and `build_single/apps/pulsetrader/pulsetrader` (used by the MS Lab `ms-lab-paper.service`).
- The desktop entry `~/.local/share/applications/pulsetrader.desktop` still points at `build_single/client/qt/pulseTraderQt`.
- The client restarted at 2026-12-30 09:48 CST is the `build_single` (Debug) binary (PID 235332) — the first verification client for that day's adoption.
- Once `build_debug` / `build_release` are created under this policy: the desktop entry and long-running instance switch to `build_release/client/qt/pulseTraderQt`; `build_debug` is verification-only. The `ms-lab-paper.service` paper-engine binary is outside the "MS client" scope of this policy and stays as-is until separately decided.
