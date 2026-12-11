#!/bin/bash
# AyoDance Linux (Rust) — one-command setup.
#
#   curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux/master/scripts/install-easy.sh -o /tmp/ayodance-install-easy.sh && bash /tmp/ayodance-install-easy.sh
#
# What it does, in order (each step is skippable/re-runnable):
#   1. downloads the latest release tarball (prebuilt dwmapi.dll; falls
#      back to a git clone + local build if no release is published yet)
#   2. finds your Proton runner (Steam / Faugus / Lutris / Bottles /
#      Heroic), preferring the exact verified build, and patches it:
#      ntdll Themida fix + dwmapi.dll shim in Proton-Ayodance
#   3. if Faugus is present and not running: points your AyoDance entry
#      at Proton-Ayodance with PROTON_USE_WINED3D=1 and
#      WINEDLLOVERRIDES=dwmapi=n (backed up first); otherwise prints
#      the exact GUI fields to set
#
# Nothing inside the AyoDance game folder is ever touched: the shim
# lives entirely inside the Proton runner.
#
# Overrides: PROTON_DIR=..., AYODANCE_EASY_ASSUME_YES=1,
#            AYODANCE_EASY_DRYRUN=1 (detect + print plan, change nothing)
# Undo:      scripts/patch-proton.sh <runner> --restore   (runner fully reverted)
#            scripts/uninstall.sh --restore-game <game-dir>  (only for old proxy installs)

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
#   bash <(curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux/master/scripts/install-easy.sh)
if [ ! -t 0 ] && [ -p /dev/stdin ] && { true </dev/tty; } 2>/dev/null; then
    echo "error: piped execution (curl | bash) breaks this installer's prompts." >&2
    echo "Please re-run with:" >&2
    echo "  curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux/master/scripts/install-easy.sh -o /tmp/ayodance-install-easy.sh && bash /tmp/ayodance-install-easy.sh" >&2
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
PKG_DIR="" DLL="" DLL64="" PATCH_SH="" INSTALL_SH=""
try_local() {
    local src="${BASH_SOURCE[0]:-}"
    [ -n "$src" ] && [ -f "$src" ] || return 1
    local dir
    dir="$(cd "$(dirname "$src")" 2>/dev/null && pwd)" || return 1
    [ -f "$dir/patch-proton.sh" ] && [ -f "$dir/install.sh" ] || return 1
    if [ -f "$dir/../build/dwmapi.dll" ]; then
        PKG_DIR="$dir/.."; DLL="$PKG_DIR/build/dwmapi.dll"; DLL64="$PKG_DIR/build/dwmapi64.dll"
    elif [ -f "$dir/../dwmapi.dll" ]; then
        PKG_DIR="$dir/.."; DLL="$PKG_DIR/dwmapi.dll"; DLL64="$PKG_DIR/dwmapi64.dll"
    else
        return 1
    fi
    PATCH_SH="$dir/patch-proton.sh"; INSTALL_SH="$dir/install.sh"
    return 0
}

try_release() {
    local tag="" ver asset url
    tag="$(curl -fsSL "https://api.github.com/repos/${REPO}/releases/latest" 2>/dev/null \
           | grep -o '"tag_name"[[:space:]]*:[[:space:]]*"[^"]*"' | head -n1 \
           | sed 's/.*"\(v[^"]*\)".*/\1/')" || tag=""
    [ -n "$tag" ] || tag="v0.2.2"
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
    [ -n "$PKG_DIR" ] && [ -f "$PKG_DIR/dwmapi.dll" ] || return 1
    DLL="$PKG_DIR/dwmapi.dll"; DLL64="$PKG_DIR/dwmapi64.dll"
    PATCH_SH="$PKG_DIR/scripts/patch-proton.sh"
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
    PKG_DIR="${WORK}/src"; DLL="${WORK}/src/build/dwmapi.dll"; DLL64="${WORK}/src/build/dwmapi64.dll"
    PATCH_SH="${WORK}/src/scripts/patch-proton.sh"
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
say "dwmapi.dll ready: $DLL"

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
    TOOLS_R=(); TOOLS_A=(); TOOLS_V=(); TOOLS_W=(); TOOLS_B=(); TOOLS_C=()
    for root in "${roots[@]}"; do
        [ -d "$root" ] || continue
        for d in "$root"/*/; do
            [ -d "$d" ] || continue
            d="${d%/}"
            so="$(proton_so "$d")" || continue
            if [ "$(runner_version "$d")" = "$VERIFIED_VERSION" ]; then
                case "${d##*/}" in
                    Proton-Ayodance) TOOLS_R+=("$d") ;;
                    *Ayodance-R*|*ayodance-r*) ;;
                    *[Aa]yodance*) TOOLS_A+=("$d") ;;
                    *) TOOLS_V+=("$d") ;;
                esac
            else
                case "${d##*/}" in
                    *Ayodance-R*|*ayodance-r*) ;;
                    *wineland*|*Wineland*) TOOLS_W+=("$d") ;;
                    *) if proton_is_patched "$so"; then TOOLS_B+=("$d"); else TOOLS_C+=("$d"); fi ;;
                esac
            fi
        done
    done
    PROTONS=("${TOOLS_R[@]}" "${TOOLS_A[@]}" "${TOOLS_V[@]}" "${TOOLS_W[@]}" "${TOOLS_B[@]}" "${TOOLS_C[@]}")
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

# (No game-folder discovery: nothing is installed into the game folder.
# The shim lives inside the Proton runner; the game only needs to exist
# and be launched with Proton-Ayodance as its runner.)


# ------------------------------------------------- existing prefix sync --
# A prefix created before the shim was installed keeps a stale stock
# dwmapi.dll in syswow64/ that shadows the runner shim. Discover such
# prefixes (Faugus library, default Faugus path, manual path, Lutris
# YAMLs) and pass them to patch-proton.sh --prefix so it syncs them.
# Missing/none is fine: brand-new prefixes inherit the DLLs at creation.
find_prefixes() {
    PREFIXES=()
    add_prefix_candidate() {
        local c="${1%/}"
        [ -n "$c" ] && [ -d "$c/drive_c/windows/syswow64" ] || return 0
        local existing
        for existing in "${PREFIXES[@]}"; do
            [ "$existing" = "$c" ] && return 0
        done
        PREFIXES+=("$c")
    }
    local fj pfx yml
    for fj in "$HOME/.local/share/faugus-launcher/games.json" \
              "$HOME/.config/faugus-launcher/games.json"; do
        [ -f "$fj" ] || continue
        while IFS= read -r pfx; do
            add_prefix_candidate "$pfx"
        done <<EOF
$(python3 - "$fj" <<'PYEOF'
import json, sys
try:
    data = json.load(open(sys.argv[1]))
except Exception:
    sys.exit(0)
games = data if isinstance(data, list) else data.get("games", [])
for g in games:
    t = str(g.get("title", "")).lower()
    pp = str(g.get("path", "")).lower()
    if "ayodance" in t or "audition" in t or "ayodance" in pp or "audition" in pp:
        if g.get("prefix"):
            print(g["prefix"])
PYEOF
)
EOF
    done
    add_prefix_candidate "$HOME/Faugus/Ayodance"
    add_prefix_candidate "$HOME/Faugus/ayodance"
    add_prefix_candidate "$HOME/Games/ayodance-prefix"
    for yml in "$HOME"/.local/share/lutris/games/*.yml; do
        [ -f "$yml" ] || continue
        grep -qiE "Audition\.exe|patcher\.exe" "$yml" || continue
        pfx="$(grep -E '^[[:space:]]*prefix:' "$yml" | head -n1 \
               | sed -E 's/^[[:space:]]*prefix:[[:space:]]*//; s/^"//; s/"$//' | tr -d '\r')"
        add_prefix_candidate "$pfx"
    done
}
find_prefixes

if [ "$DRYRUN" = "1" ]; then
    echo
    echo "DRY RUN — would now:"
    echo "  1. patch runner $PROTON: ntdll fix + dwmapi.dll shim (in Proton-Ayodance)"
    if [ "${#PREFIXES[@]}" -gt 0 ]; then
        for pfx in "${PREFIXES[@]}"; do echo "  2. sync existing prefix: $pfx"; done
    else
        echo "  2. no existing prefixes found to sync (new prefixes inherit automatically)"
    fi
    echo "  3. point Faugus entry at Proton-Ayodance + PROTON_USE_WINED3D=1 + WINEDLLOVERRIDES=dwmapi=n"
    echo "  (game folder is never touched)"
    echo "Nothing was changed."
    exit 0
fi

# -------------------------------------------------------------------- patch
say "Patching runner (ntdll fix + dwmapi.dll shim, signature-verified, backups kept)…"
PREFIX_ARGS=()
for pfx in "${PREFIXES[@]}"; do PREFIX_ARGS+=(--prefix "$pfx"); done
"$PATCH_SH" "$PROTON" --dll "$DLL" ${DLL64:+--dll64 "$DLL64"} "${PREFIX_ARGS[@]}" || die "patch refused for $PROTON (its ntdll differs from the verified build). Pick a different runner and re-run, or set PROTON_DIR=<other runner>." 4
if [ "${#PREFIXES[@]}" -gt 0 ]; then
    say "Synced shim into existing prefix(es): ${PREFIXES[*]}"
else
    say "No existing prefixes found to sync (new prefixes inherit the shim automatically; the runner version-file touch forces Proton to refresh older ones on next launch)."
fi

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


# ------------------------------------------------------------------- faugus
FAUGUS_JSON="$HOME/.local/share/faugus-launcher/games.json"
if [ -f "$FAUGUS_JSON" ]; then
    if pgrep -f "faugus[.]launcher|faugus[.]runner" >/dev/null 2>&1; then
        warn "Faugus is currently running, so I won't edit its config. In Faugus: Edit your AyoDance game → Runner = $RUNNER_NAME, Launch Arguments = PROTON_USE_WINED3D=1 WINEDLLOVERRIDES=dwmapi=n (restart Faugus first so the runner list refreshes)."
    elif prompt_yn "Point your Faugus AyoDance entry at $RUNNER_NAME + PROTON_USE_WINED3D=1 + WINEDLLOVERRIDES=dwmapi=n? (a backup is written first)" 1; then
        cp -f "$FAUGUS_JSON" "${FAUGUS_JSON}.bak-ayodance-easy"
        python3 - "$FAUGUS_JSON" "$RUNNER_NAME" <<'PYEOF' || warn "Faugus config update failed; please set it in the GUI (Runner = $RUNNER_NAME, Launch Arguments includes PROTON_USE_WINED3D=1 WINEDLLOVERRIDES=dwmapi=n)."
import json, re, sys
path, runner = sys.argv[1], sys.argv[2]
data = json.load(open(path))
games = data if isinstance(data, list) else data.get("games", [])
changed = 0
for g in games:
    p = str(g.get("path", ""))
    title = str(g.get("title", "")).lower()
    if p.endswith("patcher.exe") and ("ayodance" in title or "audition" in title or "ayodance" in p.lower()):
        g["runner"] = runner
        out, dllovr = [], ""
        for a in str(g.get("launch_arguments", "")).split():
            if a.startswith("PROTON_USE_WINED3D="):
                out.append("PROTON_USE_WINED3D=1")
            elif a.startswith("WINEDLLOVERRIDES="):
                dllovr = a.split("=", 1)[1]
            else:
                out.append(a)
        if "PROTON_USE_WINED3D=1" not in out:
            out.append("PROTON_USE_WINED3D=1")
        parts = [t for t in re.split(r"[,;]", dllovr) if t and not t.startswith(("dwmapi=", "version="))]
        parts.append("dwmapi=n")
        out.append("WINEDLLOVERRIDES=" + ",".join(parts))
        g["launch_arguments"] = " ".join(out)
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
  $PKG_DIR/scripts/uninstall.sh "$PROTON"
  (upgrading from the old game-dir proxy? also run:
   $PKG_DIR/scripts/uninstall.sh --restore-game <your-ayodance-dir>)
EOF
