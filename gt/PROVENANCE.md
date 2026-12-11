# Vendored GT runtime

Source: `/home/james/1_Code/11_gold-trader-mind` (branch `main`, commit `3b9f168`).

This directory contains the live Python runtime copied from the
gold-trader-mind repository by `sync-gt-runtime.sh`. Do not edit the copied
files by hand: make the change upstream, then re-run the sync script.

Local (not copied) files:

- `gt_runtime.py` — embedded bootstrap that starts the team runner and the
  XAU pack executor on Python threads and waits for the host's stop flag.
- `embedded_transport.py` — `PtControlClient` transport backed by the
  in-process `_ptbridge` module.
- `tests/` — transport tests that run without the embedded interpreter.
