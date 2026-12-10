#!/usr/bin/env bash
# sync-gt-runtime.sh — refresh the vendored GT live runtime.
#
# The gold-trader-mind repository remains the source of truth for the Python
# strategy runtime. This script copies ONLY the modules the embedded client
# runs (runner, team, xau_pack executor, strategies, ledger, indicators and
# the control transport). The PySide6 viewer, the research notebooks and the
# backtest/replay tools stay in the research tree.
#
# Usage:
#   ./gt/sync-gt-runtime.sh                 # default ~/1_Code/11_gold-trader-mind
#   GT_MIND_ROOT=/path ./gt/sync-gt-runtime.sh
#
# The local additions in this directory (gt_runtime.py, embedded_transport.py,
# PROVENANCE.md, tests/) are NEVER touched: only the app/ and config/ trees
# listed below are replaced.

set -euo pipefail

src="${GT_MIND_ROOT:-$HOME/1_Code/11_gold-trader-mind}"
dst="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [[ ! -d "$src/app" ]]; then
    echo "error: $src/app not found (set GT_MIND_ROOT)" >&2
    exit 1
fi

app_files=(
    __init__.py
    config.py
    events.py
    indicators.py
    ledger.py
    maker_executor.py
    pt_control.py
    runner.py
    strategy.py
)

mkdir -p "$dst/app" "$dst/config"

for file in "${app_files[@]}"; do
    if [[ -f "$src/app/$file" ]]; then
        cp "$src/app/$file" "$dst/app/$file"
    fi
done

# Package directories the live runtime imports. xau_pack/supervisor.py is
# deliberately excluded: it spawns the pack's strategy processes, which stay
# outside the client (they are the signal producers, not the executor).
# __pycache__ comes from the source checkout's test runs and is never vendored.
rsync -a --delete --exclude '__pycache__' --exclude '*.pyc' \
    "$src/app/team/" "$dst/app/team/"
rsync -a --delete --exclude '__pycache__' --exclude '*.pyc' \
    "$src/app/strategies/" "$dst/app/strategies/"

mkdir -p "$dst/app/xau_pack"
rsync -a --delete --exclude '__pycache__' --exclude '*.pyc' \
    --exclude 'supervisor.py' "$src/app/xau_pack/" "$dst/app/xau_pack/"

find "$dst" -type d -name __pycache__ -prune -exec rm -rf {} +

cp "$src/config/team.paper.json" "$dst/config/team.paper.json"
cp "$src/config/xau_pack.json" "$dst/config/xau_pack.json"

revision="$(git -C "$src" rev-parse --short HEAD 2>/dev/null || echo unknown)"
branch="$(git -C "$src" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
cat > "$dst/PROVENANCE.md" <<EOF
# Vendored GT runtime

Source: \`$src\` (branch \`$branch\`, commit \`$revision\`).

This directory contains the live Python runtime copied from the
gold-trader-mind repository by \`sync-gt-runtime.sh\`. Do not edit the copied
files by hand: make the change upstream, then re-run the sync script.

Local (not copied) files:

- \`gt_runtime.py\` — embedded bootstrap that starts the team runner and the
  XAU pack executor on Python threads and waits for the host's stop flag.
- \`embedded_transport.py\` — \`PtControlClient\` transport backed by the
  in-process \`_ptbridge\` module.
- \`tests/\` — transport tests that run without the embedded interpreter.
EOF

echo "synced GT runtime from $src @ $revision"
