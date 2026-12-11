#!/bin/bash
# AyoDance Linux — one-command setup.
#
#   curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux/master/scripts/install-easy.sh | bash
#
# What it does, in order (each step is skippable/re-runnable):
#   1. downloads the latest release tarball (prebuilt proxy DLL; falls
#      back to a git clone + local build if no release is published yet)
#   2. finds your Proton runner (Steam / Faugus / Lutris / Bottles /
#      Heroic) and applies the ntdll patch (verifies signature first)
#   3. finds your AyoDance game folder (Faugus library, common paths,
#      or asks you for the path)
#   4. installs the proxy DLL (original preserved as *_real.dll backup)
#   5. if Faugus is present and not running: points your AyoDance entry
#      at the patched runner + PROTON_USE_WINED3D=1 (backed up first);
#      otherwise prints the exact GUI fields to set
#
# Overrides: GAME_DIR=..., PROTON_DIR=..., AYODANCE_EASY_ASSUME_YES=1,
#            AYODANCE_EASY_DRYRUN=1 (detect + print plan, change nothing)
# Undo:      ~/.local/share/ayodance-linux-easy/<version>/scripts/uninstall.sh <game-dir>
#            plus patch-proton-ntdll.sh <proton-dir> --restore

set -u

REPO="elony-7/Ayodance-Linux"
BASE_URL="https://github.com/${REPO}"
WORK="${XDG_DATA_HOME:-$HOME/.local/share}/ayodance-linux-easy"
DRYRUN="${AYODANCE_EASY_DRYRUN:-0}"
ASSUME_YES="${AYODANCE_EASY_ASSUME_YES:-0}"

# `curl ... | bash` feeds this script on stdin, so interactive prompts
# would consume the script itself (and redirecting fd 0 mid-parse makes
# curl die with "Failure writing output"). Detect that form and point at
# the process-substitution form, where stdin stays the terminal:
#   bash <(curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux-in-Rust/master/scripts/install-easy.sh)
if [ ! -t 0 ] && [ -p /dev/stdin ] && { true </dev/tty; } 2>/dev/null; then
    echo "error: piped execution (curl | bash) breaks this installer's prompts." >&2
    echo "Please re-run with:" >&2
    echo "  curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux-in-Rust/master/scripts/install-easy.sh -o /tmp/ayodance-install-easy.sh && bash /tmp/ayodance-install-easy.sh" >&2
    exit 1
fi

say()  { printf '\n==> %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die()  { printf '\nERROR: %s\n' "$*" >&2; exit "${2:-1}"; }

have() { command -v "$1" >/dev/null 2>&1; }

prompt_yn() { # prompt_yn "question" default(0/1) -> rc 0 = yes
    local q="$1" def="${2:-0}" ans=""
    [ "$ASSUME_YES" = "1" ] && [ "$def" = "1" ] && return 0
    [ "$ASSUME_YES" = "1" ] && return 1
    if [ "$def" = "1" ]; then printf '%s [Y/n] ' "$q"; else printf '%s [y/N] ' "$q"; fi
    read -r ans || ans=""
    case "$ans" in
        y|Y|yes|YES) return 0 ;;
        n|N|no|NO)   return 1 ;;
        *)           [ "$def" = "1" ] ;;
    esac
}

# pick LABEL item1 item2 ... -> echoes chosen item; default = first
pick() {
    local label="$1"; shift
    local n=$# i=1 choice=""
    if [ "$n" = "1" ] || [ "$ASSUME_YES" = "1" ]; then printf '%s' "$1"; return 0; fi
    # List + prompt go to stderr: stdout is captured by $(pick) for the result.
    {
        printf '\n%s\n' "$label"
        for it in "$@"; do printf '  %d) %s\n' "$i" "$it"; i=$((i + 1)); done
        printf 'Choose [1]: '
    } >&2
    read -r choice || choice=""
    case "$choice" in
        ''|*[!0-9]*) choice=1 ;;
    esac
    if [ "$choice" -lt 1 ] || [ "$choice" -gt "$n" ]; then choice=1; fi
    i=1
    for it in "$@"; do
        if [ "$i" = "$choice" ]; then printf '%s' "$it"; return 0; fi
        i=$((i + 1))
    done
    printf '%s' "$1"
}

for tool in python3 tar; do
    have "$tool" || die "missing tool: $tool — please install it (usually: sudo apt/dnf/pacman install $tool) and re-run."
done
FETCH=""
if have curl; then FETCH=curl; elif have wget; then FETCH=wget; else
    die "missing tool: curl or wget — please install one and re-run."
fi

download() { # download URL DEST
    if [ "$FETCH" = "curl" ]; then curl -fsSL -o "$2" "$1"; else wget -q -O "$2" "$1"; fi
}

# ---------------------------------------------------------------- obtain pkg
PKG_DIR="" DLL="" PATCH_SH="" INSTALL_SH=""
try_local() {
    local src="${BASH_SOURCE[0]:-}"
    [ -n "$src" ] && [ -f "$src" ] || return 1
    local dir
    dir="$(cd "$(dirname "$src")" 2>/dev/null && pwd)" || return 1
    [ -f "$dir/patch-proton-ntdll.sh" ] && [ -f "$dir/install.sh" ] || return 1
    if [ -f "$dir/../build/TaskKeyHookWD.dll" ]; then
        PKG_DIR="$dir/.."; DLL="$PKG_DIR/build/TaskKeyHookWD.dll"
    elif [ -f "$dir/../TaskKeyHookWD.dll" ]; then
        PKG_DIR="$dir/.."; DLL="$PKG_DIR/TaskKeyHookWD.dll"
    else
        return 1
    fi
    PATCH_SH="$dir/patch-proton-ntdll.sh"; INSTALL_SH="$dir/install.sh"
    return 0
}

try_release() {
    local tag="" ver asset url
    tag="$(curl -fsSL "https://api.github.com/repos/${REPO}/releases/latest" 2>/dev/null \
           | grep -o '"tag_name"[[:space:]]*:[[:space:]]*"[^"]*"' | head -n1 \
           | sed 's/.*"\(v[^"]*\)".*/\1/')" || tag=""
    [ -n "$tag" ] || tag="v0.2.0"
    ver="${tag#v}"
    asset="ayodance-linux-${ver}.tar.gz"
    url="${BASE_URL}/releases/download/${tag}/${asset}"
    say "Downloading ${asset} (${tag})…"
    mkdir -p "$WORK" || die "cannot create $WORK"
    rm -rf "${WORK:?}/$asset.d" "${WORK}/current"
    mkdir -p "${WORK}/$asset.d" || die "cannot create work dir"
    download "$url" "${WORK}/$asset" || return 1
    tar -xzf "${WORK}/$asset" -C "${WORK}/$asset.d" || return 1
    PKG_DIR="${WORK}/$asset.d/ayodance-linux-${ver}"
    [ -d "$PKG_DIR" ] || PKG_DIR="$(find "${WORK}/$asset.d" -maxdepth 1 -type d -name 'ayodance-linux-*' | head -n1)"
    [ -n "$PKG_DIR" ] && [ -f "$PKG_DIR/TaskKeyHookWD.dll" ] || return 1
    DLL="$PKG_DIR/TaskKeyHookWD.dll"
    PATCH_SH="$PKG_DIR/scripts/patch-proton-ntdll.sh"
    INSTALL_SH="$PKG_DIR/scripts/install.sh"
    ln -sfn "$PKG_DIR" "${WORK}/current"
    return 0
}

try_clone_build() {
    warn "no published release tarball found; falling back to git clone + local build."
    have git || die "git is also missing. Install git + curl + python3 (and a MinGW compiler), then re-run. See README 'Prerequisites'."
    mkdir -p "$WORK" || die "cannot create $WORK"
    rm -rf "${WORK}/src"
    git clone --depth 1 "${BASE_URL}.git" "${WORK}/src" || die "git clone failed."
    if ! have i686-w64-mingw32-g++; then
        echo "A compiler is needed for the fallback build (32-bit MinGW g++):"
        echo "  Arch:   sudo pacman -S mingw-w64-gcc"
        echo "  Debian/Ubuntu: sudo apt install g++-mingw-w64-i686"
        echo "  Fedora: sudo dnf install mingw32-gcc-c++"
        if prompt_yn "Try installing it now?" 0; then
            if have pacman; then sudo pacman -S --noconfirm mingw-w64-gcc
            elif have apt-get; then sudo apt-get update && sudo apt-get install -y g++-mingw-w64-i686
            elif have dnf; then sudo dnf install -y mingw32-gcc-c++
            else die "could not detect package manager; install MinGW manually and re-run."
            fi
        else
            die "compiler missing; install MinGW (see above) and re-run."
        fi
    fi
    (cd "${WORK}/src" && ./scripts/build.sh) || die "build failed."
    PKG_DIR="${WORK}/src"; DLL="${WORK}/src/build/TaskKeyHookWD.dll"
    PATCH_SH="${WORK}/src/scripts/patch-proton-ntdll.sh"
    INSTALL_SH="${WORK}/src/scripts/install.sh"
    ln -sfn "$PKG_DIR" "${WORK}/current"
    return 0
}

say "AyoDance Linux — easy setup"
if try_local; then
    say "Using local checkout at $PKG_DIR (no download needed)."
else
    try_release || try_clone_build
fi
[ -n "$DLL" ] && [ -f "$DLL" ] || die "could not obtain the proxy DLL."
say "Proxy DLL ready: $DLL"

# ------------------------------------------------------------------- proton
proton_so() {
    local d="$1"
    for cand in "$d/files/lib/wine/i386-unix/ntdll.so" "$d/lib/wine/i386-unix/ntdll.so"; do
        [ -f "$cand" ] && { printf '%s' "$cand"; return 0; }
    done
    return 1
}
VERIFIED_VERSION="wineland-11.0-20261202"
runner_version() {
    local v=""
    [ -f "$1/version" ] && v="$(awk '{print $NF}' "$1/version" 2>/dev/null)"
    printf '%s' "${v:-unknown}"
}
proton_is_patched() {
    local so="$1"
    python3 - "$so" <<'PYEOF'
import sys
data = open(sys.argv[1], "rb").read()
patched = bytes.fromhex("FFFFFF89F083EC08" "0F1F440000" "89851CFFFFFF8D85")
sys.exit(0 if data.count(patched) == 1 else 1)
PYEOF
}

find_protons() {
    local roots=() d
    if [ -n "${PROTON_DIR:-}" ]; then
        # explicit override wins over auto-detection/preference order
        if proton_so "${PROTON_DIR%/}" >/dev/null; then
            PROTONS=("${PROTON_DIR%/}")
            return 0
        fi
        warn "PROTON_DIR=$PROTON_DIR has no i386-unix/ntdll.so; ignoring it."
    fi
    roots+=("$HOME/.local/share/Steam/compatibilitytools.d"
            "$HOME/.steam/steam/compatibilitytools.d"
            "$HOME/.local/share/faugus-launcher/components/proton"
            "$HOME/Games/lutris/runners/wine"
            "$HOME/.local/share/bottles/runners"
            "$HOME/.config/heroic/tools/proton"
            "$HOME/.config/heroic/tools/wine")
    TOOLS_A=(); TOOLS_V=(); TOOLS_W=(); TOOLS_B=(); TOOLS_C=()
    for root in "${roots[@]}"; do
        [ -d "$root" ] || continue
        for d in "$root"/*/; do
            [ -d "$d" ] || continue
            d="${d%/}"
            so="$(proton_so "$d")" || continue
            if [ "$(runner_version "$d")" = "$VERIFIED_VERSION" ]; then
                case "${d##*/}" in
                    *[Aa]yodance*) TOOLS_A+=("$d") ;;
                    *) TOOLS_V+=("$d") ;;
                esac
            else
                case "${d##*/}" in
                    *wineland*|*Wineland*) TOOLS_W+=("$d") ;;
                    *) if proton_is_patched "$so"; then TOOLS_B+=("$d"); else TOOLS_C+=("$d"); fi ;;
                esac
            fi
        done
    done
    PROTONS=("${TOOLS_A[@]}" "${TOOLS_V[@]}" "${TOOLS_W[@]}" "${TOOLS_B[@]}" "${TOOLS_C[@]}")
    # Dedupe by resolved path (e.g. ~/.steam root symlinks the same runners).
    {
        declare -A _seen=()
        _dedup=()
        for _d in "${PROTONS[@]}"; do
            _r="$(readlink -f "$_d" 2>/dev/null || printf '%s' "$_d")"
            if [ -z "${_seen[$_r]:-}" ]; then _seen[$_r]=1; _dedup+=("$_d"); fi
        done
        PROTONS=("${_dedup[@]}")
    }
}

say "Looking for a Proton runner… (Steam / Faugus / Lutris / Bottles / Heroic)"
find_protons
[ "${#PROTONS[@]}" -gt 0 ] || die "no Proton runner found. Install Proton-Wineland first: in Faugus open Runners and download Proton-Wineland (the verified build is $VERIFIED_VERSION), then re-run this command. No runner copy is shipped — this script patches the runner you already have." 2
PROTON="$(pick 'Found these Proton runners — which should run AyoDance?' "${PROTONS[@]}")"
PVER="$(runner_version "$PROTON")"
say "Runner: $PROTON (version: $PVER)"
RUNNER_NAME="$(basename "$PROTON")"
if [ "$PVER" != "$VERIFIED_VERSION" ]; then
    warn "not the exact verified build ($VERIFIED_VERSION). The patch signature is still verified before patching, but lobby behavior is only proven on $VERIFIED_VERSION."
    prompt_yn "Continue with this runner anyway?" 1 || die "aborted before patching. Install $VERIFIED_VERSION (Faugus > Runners > Proton-Wineland) and re-run." 2
fi

# --------------------------------------------------------------------- game
valid_game() { [ -f "$1/Audition.exe" ] && [ -f "$1/patcher.exe" ] && [ -f "$1/TaskKeyHookWD.dll" ]; }

find_games() {
    GAMES=()
    local gp
    # Faugus library entries pointing at a patcher.exe
    if [ -f "$HOME/.local/share/faugus-launcher/games.json" ]; then
        while IFS= read -r gp; do
            [ -n "$gp" ] && valid_game "$gp" && GAMES+=("$gp")
        done <<EOF
$(python3 - "$HOME/.local/share/faugus-launcher/games.json" <<'PYEOF'
import json, os, sys
try:
    data = json.load(open(sys.argv[1]))
except Exception:
    sys.exit(0)
games = data if isinstance(data, list) else data.get("games", [])
for g in games:
    p = str(g.get("path", ""))
    if p.endswith("patcher.exe"):
        d = os.path.dirname(p)
        if os.path.isfile(os.path.join(d, "Audition.exe")):
            print(d)
PYEOF
)
EOF
    fi
    local pat
    for pat in \
        "$HOME/Games/Ayodance" "$HOME/Games/Audition" "$HOME/Games/AyoDance" \
        "$HOME"/Games/Ayodance* "$HOME"/Games/Audition* \
        "$HOME/Desktop/Ayodance"* "$HOME/Documents/Ayodance"* \
        /run/media/"$USER"/*/Games/Ayodance /run/media/"$USER"/*/Games/Audition* \
        /run/media/"$USER"/*/*/Ayodance /run/media/"$USER"/*/*/Audition* \
        /mnt/*/Games/Ayodance ; do
        valid_game "$pat" && GAMES+=("$pat")
    done
    # dedupe preserving order
    local out_g=() g seen=""
    for g in "${GAMES[@]}"; do
        case " $seen " in *" $g "*) ;; *) out_g+=("$g"); seen="$seen $g";; esac
    done
    GAMES=("${out_g[@]}")
}

say "Looking for your AyoDance installation…"
if [ -n "${GAME_DIR:-}" ]; then
    valid_game "$GAME_DIR" || die "GAME_DIR=$GAME_DIR does not look like an AyoDance folder (needs Audition.exe + patcher.exe + TaskKeyHookWD.dll)." 3
    GAME="$GAME_DIR"
else
    find_games
    if [ "${#GAMES[@]}" -gt 0 ]; then
        GAME="$(pick 'Found AyoDance here — is this your game folder?' "${GAMES[@]}")"
    else
        echo "No installation auto-detected. If you already installed it somewhere, paste/type its path:"
        GAME=""
        local_try=0
        while [ "$local_try" -lt 3 ]; do
            printf 'Game folder path (~ supported): '
            read -r GAME || GAME=""
            GAME="${GAME/#\~/$HOME}"
            GAME="${GAME%/}"
            [ -n "$GAME" ] && valid_game "$GAME" && break
            echo "  → not valid yet (needs Audition.exe + patcher.exe + TaskKeyHookWD.dll)"
            GAME=""; local_try=$((local_try + 1))
        done
        [ -n "$GAME" ] || die "game not found. Install AyoDance first: download the official installer (Megaxus), add its patcher.exe in Faugus with any runner, run it once — then re-run this command." 3
    fi
fi
say "Game folder: $GAME"

if [ "$DRYRUN" = "1" ]; then
    echo
    echo "DRY RUN — would now:"
    echo "  1. patch Proton ntdll in: $PROTON"
    echo "  2. install proxy into:    $GAME"
    echo "  3. create 'Proton-Ayodance' shortcut to it (if missing), point Faugus at it + PROTON_USE_WINED3D=1"
    echo "Nothing was changed."
    exit 0
fi

# -------------------------------------------------------------------- patch
say "Patching Proton ntdll (one-time, signature-verified, backup kept)…"
"$PATCH_SH" "$PROTON" || die "patch refused for $PROTON (its ntdll differs from the verified build). Pick a different runner and re-run, or set PROTON_DIR=<other runner>." 4

# Our verified runner "Proton-Ayodance" is nothing but a patched
# stock Wineland copy, so instead of shipping 1.7 GB we alias the name:
# a symlink in compatibilitytools.d pointing at the patched runner.
# Faugus/Steam list it by that name and future runs prefer it.
if [ "$RUNNER_NAME" != "Proton-Ayodance" ]; then
    ALIAS="$HOME/.local/share/Steam/compatibilitytools.d/Proton-Ayodance"
    if [ ! -e "$ALIAS" ] && prompt_yn "Create the 'Proton-Ayodance' shortcut to this patched runner? (instant symlink, no copy)" 1; then
        mkdir -p "$(dirname "$ALIAS")" && ln -s "$PROTON" "$ALIAS" && RUNNER_NAME="Proton-Ayodance"
        say "Created $ALIAS -> $PROTON"
    elif [ -e "$ALIAS" ]; then
        # Alias already exists: use the canonical name for Faugus only if
        # it points at the runner we just patched, or is itself patched.
        _aso="$(proton_so "$ALIAS" 2>/dev/null || true)"
        if [ -L "$ALIAS" ] && [ "$(readlink -f "$ALIAS")" = "$(readlink -f "$PROTON")" ]; then
            RUNNER_NAME="Proton-Ayodance"
        elif [ -n "$_aso" ] && proton_is_patched "$_aso"; then
            RUNNER_NAME="Proton-Ayodance"
        fi
    fi
fi

# ------------------------------------------------------------------ install
say "Installing proxy DLL into the game folder (original preserved)…"
"$INSTALL_SH" "$GAME" "$DLL" || die "proxy install failed (see above)." 5

# ------------------------------------------------------------------- faugus
FAUGUS_JSON="$HOME/.local/share/faugus-launcher/games.json"
if [ -f "$FAUGUS_JSON" ]; then
    if pgrep -f "faugus[.]launcher|faugus[.]runner" >/dev/null 2>&1; then
        warn "Faugus is currently running, so I won't edit its config. In Faugus: Edit your AyoDance game → Runner = $RUNNER_NAME, Launch Arguments = PROTON_USE_WINED3D=1."
    elif prompt_yn "Point your Faugus AyoDance entry at the patched runner + PROTON_USE_WINED3D=1? (a backup is written first)" 1; then
        cp -f "$FAUGUS_JSON" "${FAUGUS_JSON}.bak-ayodance-easy"
        python3 - "$FAUGUS_JSON" "$RUNNER_NAME" "$GAME" <<'PYEOF' || warn "Faugus config update failed; please set it in the GUI (Runner = patched proton, Launch Arguments includes PROTON_USE_WINED3D=1)."
import json, sys
path, runner, game_dir = sys.argv[1], sys.argv[2], sys.argv[3]
data = json.load(open(path))
games = data if isinstance(data, list) else data.get("games", [])
changed = 0
for g in games:
    p = str(g.get("path", ""))
    title = str(g.get("title", "")).lower()
    if p.endswith("patcher.exe") and (game_dir in p or "ayodance" in title or "audition" in title):
        g["runner"] = runner
        args = str(g.get("launch_arguments", "")).split()
        args = ["PROTON_USE_WINED3D=1" if a.startswith("PROTON_USE_WINED3D=") else a for a in args]
        if "PROTON_USE_WINED3D=1" not in args:
            args.append("PROTON_USE_WINED3D=1")
        g["launch_arguments"] = " ".join(args)
        changed += 1
if changed:
    json.dump(data, open(path, "w"), indent=4)
    print(f"updated {changed} Faugus entr{'y' if changed == 1 else 'ies'}")
else:
    print("no matching Faugus entry found (add one in the GUI)")
PYEOF
    fi
else
    echo "Faugus not found — if you use Steam/Lutris/Bottles instead: select the patched runner ($PROTON) for patcher.exe there."
fi

cat <<EOF

==> DONE — you're ready to play!

   1. Open Faugus → Play "Audition Ayodance" (or double-click your shortcut)
   2. Click Start on the patcher
   3. Log in (CAPTCHA as usual) — lobby, no extra settings needed

Undo anytime:
  $PKG_DIR/scripts/uninstall.sh "$GAME"
  $PATCH_SH "$PROTON" --restore
EOF
