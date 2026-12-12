#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Prepare a Proton runner for AyoDance: ntdll fix + dwmapi.dll shim.
# Nothing inside the game folder is ever touched.
#   Usage: scripts/install.sh <path-to-proton-dir> [path-to-built-dwmapi.dll] [--dll64 <64-bit-stub>] [--prefix <wine-prefix> ...]
# --prefix syncs the shim into an existing Wine prefix's syswow64
# (repeatable); without it, existing prefixes may keep a stale stock
# dwmapi.dll that shadows the runner shim.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PROTON=""; DLL=""; DLL64=""; PREFIXES=()
while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIXES+=("${2:?--prefix needs a path}"); shift 2 ;;
        --dll64) DLL64="${2:?--dll64 needs a path}"; shift 2 ;;
        -*) echo "error: unknown option $1" >&2; exit 2 ;;
        *) if [ -z "$PROTON" ]; then PROTON="$1";
           elif [ -z "$DLL" ]; then DLL="$1";
           else echo "error: unexpected argument $1" >&2; exit 2; fi
           shift ;;
    esac
done
[ -n "$PROTON" ] || { echo "usage: install.sh <proton-dir> [dwmapi.dll] [--prefix <prefix> ...]" >&2; exit 2; }
DLL="${DLL:-$ROOT/build/dwmapi.dll}"

[ -d "$PROTON" ] || { echo "error: not a directory: $PROTON" >&2; exit 1; }
[ -f "$DLL" ] || { echo "error: dwmapi.dll not found at $DLL (run scripts/build.sh first)" >&2; exit 1; }

ARGS=()
for pfx in "${PREFIXES[@]}"; do ARGS+=(--prefix "$pfx"); done
if [ -n "$DLL64" ]; then
    "$ROOT/scripts/patch-proton.sh" "$PROTON" --dll "$DLL" --dll64 "$DLL64" "${ARGS[@]}"
else
    "$ROOT/scripts/patch-proton.sh" "$PROTON" --dll "$DLL" "${ARGS[@]}"
fi
echo "done. Launch the game through your launcher (runner: $(basename "$PROTON"),"
echo "launch args include PROTON_USE_WINED3D=1 WINEDLLOVERRIDES=dwmapi=n), click Start."
