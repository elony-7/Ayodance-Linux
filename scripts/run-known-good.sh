#!/bin/bash
# Known-good configuration that reaches the lobby (verified 2026-12-11,
# see README "Known-working configuration" and docs/REVERSE_ENGINEERING.md
# section 11). Click Start on the patcher, then log in interactively.
#
#   Usage: scripts/run-known-good.sh [logdir]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOGDIR="${1:-/tmp/ayodance-shim-lobby}"
exec "$ROOT/scripts/dev-run.sh" "$LOGDIR" \
  AYODANCE_FAKE_XIGN=1 AYODANCE_NETLOG=1 AYODANCE_STUBLIGHT=1 \
  AYODANCE_PINDEVICE=1 AYODANCE_TRACE_D3D=1
