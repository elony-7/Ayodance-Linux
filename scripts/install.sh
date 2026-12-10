#!/bin/bash
# Install the proxy DLL into an AyoDance directory.
#   Usage: scripts/install.sh <path-to-ayodance-dir> [path-to-proxy-dll]
# The original TaskKeyHookWD.dll is preserved as TaskKeyHookWD.before.dll
# and renamed to TaskKeyHookWD_real.dll (the proxy loads it).  Safe to re-run.
set -eu

GAME="${1:?usage: install.sh <ayodance-dir> [proxy-dll]}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${2:-$ROOT/build/TaskKeyHookWD.dll}"

[ -f "$GAME/Audition.exe" ] || { echo "error: $GAME/Audition.exe not found; is this the AyoDance folder?" >&2; exit 1; }
[ -f "$SRC" ] || { echo "error: proxy DLL not found at $SRC (run scripts/build.sh first)" >&2; exit 1; }
[ -f "$GAME/TaskKeyHookWD.dll" ] || { echo "error: $GAME/TaskKeyHookWD.dll not found" >&2; exit 1; }

orig="$GAME/TaskKeyHookWD.dll"
real="$GAME/TaskKeyHookWD_real.dll"
bak="$GAME/TaskKeyHookWD.before.dll"
size=$(stat -c%s "$orig")

if [ ! -f "$real" ]; then
    # Heuristic: the genuine module is 124232 bytes; our proxy is far smaller.
    if [ "$size" -lt 100000 ]; then
        echo "error: $orig looks like a proxy already, but ${real##*/} is missing." >&2
        echo "Restore the genuine DLL first, then re-run install." >&2
        exit 1
    fi
    [ -f "$bak" ] || cp -p "$orig" "$bak"
    mv "$orig" "$real"
    echo "preserved original -> TaskKeyHookWD_real.dll (backup: TaskKeyHookWD.before.dll)"
else
    echo "original module already preserved as TaskKeyHookWD_real.dll"
    [ -f "$bak" ] || cp -p "$real" "$bak"
fi

cp -f "$SRC" "$GAME/TaskKeyHookWD.dll"
chmod 644 "$GAME/TaskKeyHookWD.dll"
echo "installed proxy -> $GAME/TaskKeyHookWD.dll"
echo "next: patch your Proton runner (scripts/patch-proton-ntdll.sh <proton-dir>),"
echo "then launch the game through your launcher and click Start on the patcher."
