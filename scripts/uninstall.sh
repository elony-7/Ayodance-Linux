#!/bin/bash
# Remove the proxy DLL and restore the genuine TaskKeyHookWD.dll.
#   Usage: scripts/uninstall.sh <path-to-ayodance-dir>
set -eu

GAME="${1:?usage: uninstall.sh <path-to-ayodance-dir>}"
[ -f "$GAME/Audition.exe" ] || { echo "error: $GAME/Audition.exe not found; is this the AyoDance folder?" >&2; exit 1; }

bak="$GAME/TaskKeyHookWD.before.dll"
real="$GAME/TaskKeyHookWD_real.dll"

if [ -f "$bak" ]; then
    cp -f "$bak" "$GAME/TaskKeyHookWD.dll"
    chmod 644 "$GAME/TaskKeyHookWD.dll"
    rm -f "$real"
    echo "restored original from TaskKeyHookWD.before.dll"
elif [ -f "$real" ]; then
    mv -f "$real" "$GAME/TaskKeyHookWD.dll"
    echo "restored original from TaskKeyHookWD_real.dll"
else
    echo "error: no backup found (neither TaskKeyHookWD.before.dll nor TaskKeyHookWD_real.dll)." >&2
    echo "The current TaskKeyHookWD.dll was left untouched." >&2
    exit 1
fi
echo "proxy removed. To also undo the Proton ntdll patch:"
echo "  scripts/patch-proton-ntdll.sh <proton-dir> --restore"
