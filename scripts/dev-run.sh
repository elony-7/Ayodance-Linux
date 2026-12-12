#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Developer runner: build (unless SKIP_BUILD=1), install the dwmapi.dll
# shim into the Proton runner (game dir untouched), kill the prefix
# wineserver, launch patcher.exe via umu-run.
#   Usage: scripts/dev-run.sh <logdir> [ENV=VAL ...]
# All logs/dumps stay under /tmp/opencode/ayodance-shim/ (the proxy writes
# shim.log there via a hardcoded Z:\ path, and PROTON_LOG_DIR is set too).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

LOGDIR="${1:?usage: dev-run.sh <logdir> [ENV=VAL ...]}"; shift || true
GAME="${AYODANCE_DIR:-/run/media/eleazar/FE2E27122E26C40D/Games/Ayodance}"
PREFIX="${WINEPREFIX:-/home/eleazar/Faugus/Ayodance}"
PROTON="${PROTONPATH:-$HOME/.local/share/Steam/compatibilitytools.d/Proton-Ayodance}"

if [ "${SKIP_BUILD:-0}" != "1" ]; then
    "$ROOT/scripts/build.sh"
fi
[ -f "$ROOT/build/dwmapi.dll" ] || { echo "error: build/dwmapi.dll missing" >&2; exit 1; }

# Deploy into the Proton runner only (idempotent; game dir untouched),
# and sync the shim into the existing prefix's syswow64 (a stale stock
# copy there would shadow the runner shim).
"$ROOT/scripts/patch-proton.sh" "$PROTON" --dll "$ROOT/build/dwmapi.dll" --dll64 "$ROOT/build/dwmapi64.dll" --prefix "$PREFIX"

# Fresh wineserver for the prefix.
WINEPREFIX="$PREFIX" "$PROTON/files/bin/wineserver" -k 2>/dev/null || true
sleep 1

mkdir -p "$LOGDIR" /tmp/opencode/ayodance-shim
rm -f /tmp/opencode/ayodance-shim/shim.log
cd "$GAME" || exit 1
export GAMEID="${GAMEID:-faugus27585d49}"
export PROTONPATH="$PROTON"
export WINEPREFIX="$PREFIX"
export PROTON_USE_WINED3D="${PROTON_USE_WINED3D:-1}"
export PROTON_LOG=1
export PROTON_LOG_DIR="$LOGDIR"
export WINEDEBUG="${WINEDEBUG:-+loaddll,+seh}"
export WINEDLLOVERRIDES="dwmapi=n,winedbg.exe=d"
echo "launching patcher (logs: $LOGDIR, shim: /tmp/opencode/ayodance-shim/shim.log)"
echo "click Start on the patcher when it appears."
env "$@" "$HOME/.local/share/faugus-launcher/umu-run" "$GAME/patcher.exe" || true
cp -f /tmp/opencode/ayodance-shim/shim.log "$LOGDIR/shim.log" 2>/dev/null || true
echo "done. shim log copied to $LOGDIR/shim.log"
