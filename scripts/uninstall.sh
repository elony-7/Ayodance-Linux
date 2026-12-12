#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Undo the runner preparation, and optionally restore a game folder that
# still carries the old TaskKeyHookWD.dll proxy from a previous release.
#
#   Usage:
#     scripts/uninstall.sh <path-to-proton-dir>          # restore runner (ntdll + dwmapi.dll + proton script)
#     scripts/uninstall.sh --restore-game <ayodance-dir> # restore genuine TaskKeyHookWD.dll, drop _real copy
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

if [ "${1:-}" = "--restore-game" ]; then
    GAME="${2:?usage: uninstall.sh --restore-game <ayodance-dir>}"
    [ -f "$GAME/Audition.exe" ] || { echo "error: $GAME/Audition.exe not found; is this the AyoDance folder?" >&2; exit 1; }
    bak="$GAME/TaskKeyHookWD.before.dll"
    real="$GAME/TaskKeyHookWD_real.dll"
    if [ -f "$bak" ]; then
        cp -f "$bak" "$GAME/TaskKeyHookWD.dll"
        chmod 644 "$GAME/TaskKeyHookWD.dll"
        echo "restored original from TaskKeyHookWD.before.dll"
        if [ -f "$real" ]; then
            rm -f "$real"
            echo "removed TaskKeyHookWD_real.dll"
        fi
    elif [ -f "$real" ]; then
        mv -f "$real" "$GAME/TaskKeyHookWD.dll"
        echo "restored original from TaskKeyHookWD_real.dll"
    else
        echo "error: no backup found (neither TaskKeyHookWD.before.dll nor TaskKeyHookWD_real.dll)." >&2
        echo "The current TaskKeyHookWD.dll was left untouched." >&2
        exit 1
    fi
    echo "game folder restored to its original state."
    exit 0
fi

PROTON="${1:?usage: uninstall.sh <proton-dir> [--prefix <prefix> ...] | --restore-game <ayodance-dir>}"
shift
ARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) ARGS+=(--prefix "${2:?--prefix needs a path}"); shift 2 ;;
        *) echo "error: unknown argument $1" >&2; exit 2 ;;
    esac
done
TARGET_NAME=""
[ -L "$PROTON" ] && TARGET_NAME="$(basename "$(readlink -f "$PROTON")")"
"$ROOT/scripts/patch-proton.sh" "$PROTON" --restore "${ARGS[@]}"
# If the target was the installer's shortcut symlink (proton-ayodance-fix),
# remove it so the runner list is exactly as it was before install.
if [ -L "$PROTON" ]; then
    rm -f "$PROTON"
    echo "removed runner shortcut: $PROTON"
fi
# Revert a Faugus entry that the installer pointed at the shortcut:
# restore its runner to the shortcut's target name and drop the
# dwmapi=n / version=n override tokens. Skipped while Faugus is
# running (it would overwrite games.json from memory on exit).
FAUGUS_JSON="$HOME/.local/share/faugus-launcher/games.json"
if [ -n "$TARGET_NAME" ] && [ -f "$FAUGUS_JSON" ]; then
    if pgrep -f 'faugus[.]launcher|faugus[.]runner' >/dev/null 2>&1; then
        echo "note: Faugus is running; in its game entry set Runner back to '$TARGET_NAME' and remove WINEDLLOVERRIDES=dwmapi=n from Launch Arguments."
    elif command -v python3 >/dev/null 2>&1; then
        cp -f "$FAUGUS_JSON" "${FAUGUS_JSON}.bak-ayodance-uninstall"
        python3 - "$FAUGUS_JSON" "$(basename "$PROTON")" "$TARGET_NAME" <<'PYEOF' || echo "warning: Faugus entry revert failed; please set it in the GUI (Runner = $TARGET_NAME, remove dwmapi=n from Launch Arguments)."
import json, re, sys
path, old_runner, new_runner = sys.argv[1], sys.argv[2], sys.argv[3]
data = json.load(open(path))
games = data if isinstance(data, list) else data.get("games", [])
changed = 0
for g in games:
    if str(g.get("runner", "")) == old_runner:
        g["runner"] = new_runner
        out = []
        for a in str(g.get("launch_arguments", "")).split():
            if a.startswith("WINEDLLOVERRIDES="):
                parts = [t for t in re.split(r"[,;]", a.split("=", 1)[1])
                         if t and not t.startswith(("dwmapi=", "version="))]
                if parts:
                    out.append("WINEDLLOVERRIDES=" + ",".join(parts))
            else:
                out.append(a)
        g["launch_arguments"] = " ".join(out)
        changed += 1
if changed:
    json.dump(data, open(path, "w"), indent=4)
    print(f"reverted {changed} Faugus entr{'y' if changed == 1 else 'ies'} to runner '{new_runner}'")
else:
    print("no Faugus entry pointed at the shortcut; nothing to revert")
PYEOF
    fi
fi
echo "runner restored. (To also clean an old proxy install in the game folder:"
echo "  scripts/uninstall.sh --restore-game <ayodance-dir>)"
