#!/bin/bash
# Patch the 32-bit ntdll.so inside a Proton build so Audition's
# NtFreeVirtualMemory(MEM_RELEASE) gate passes under Wine.
#
# What it does (exact, verified against Proton-Wineland 11.0):
#   in NtFreeVirtualMemory, the sequence
#       and eax, 0xFFFFF000        (25 00 F0 FF FF)   ; page-align base
#   is replaced with a 5-byte NOP (0F 1F 44 00 00).  Without this, Wine's
#   NtFreeVirtualMemory rejects Audition's misaligned MEM_RELEASE call and
#   the game exits during startup (gate 1).
#
# Usage:
#   scripts/patch-proton-ntdll.sh <path-to-proton-dir> [--restore]
#
# The script locates lib/wine/i386-unix/ntdll.so (or files/lib/...),
# verifies the unique 21-byte signature around the target site, keeps a
# one-time backup at ntdll.so.bak, and is idempotent.  --restore copies
# the backup back.
set -eu

if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
    echo "Usage: scripts/patch-proton-ntdll.sh <proton-dir> [--restore]"
    echo "Applies (or with --restore, reverts) the 5-byte ntdll.so Themida fix in a Proton runner."
    exit 0
fi
PROTON="${1:?usage: patch-proton-ntdll.sh <proton-dir> [--restore]}"
MODE="${2:-patch}"

SO=""
for cand in \
    "$PROTON/files/lib/wine/i386-unix/ntdll.so" \
    "$PROTON/lib/wine/i386-unix/ntdll.so"; do
    if [ -f "$cand" ]; then SO="$cand"; break; fi
done
[ -n "$SO" ] || { echo "error: i386-unix/ntdll.so not found under $PROTON" >&2; exit 1; }

python3 - "$SO" "$MODE" <<'PYEOF'
import os, shutil, sys

so, mode = sys.argv[1], sys.argv[2]
data = bytearray(open(so, "rb").read())

# 21-byte window: 8 context bytes + 5-byte site + 8 context bytes.
STOCK  = bytes.fromhex("FFFFFF89F083EC08" "2500F0FFFF" "89851CFFFFFF8D85")
PATCHD = bytes.fromhex("FFFFFF89F083EC08" "0F1F440000" "89851CFFFFFF8D85")
SITE_OFF_IN_SIG = 8

def find_all(blob, sig):
    out, i = [], 0
    while True:
        j = blob.find(sig, i)
        if j < 0: return out
        out.append(j); i = j + 1

stock_hits  = find_all(data, STOCK)
patched_hits = find_all(data, PATCHD)

if mode == "--restore":
    bak = so + ".bak"
    if os.path.exists(bak):
        shutil.copyfile(bak, so)
        print("restored from backup:", bak)
        sys.exit(0)
    if len(patched_hits) == 1:
        j = patched_hits[0] + SITE_OFF_IN_SIG
        data[j:j+5] = STOCK[SITE_OFF_IN_SIG:SITE_OFF_IN_SIG+5]
        open(so, "wb").write(data)
        print("reverse-patched (no backup found)")
        sys.exit(0)
    print("error: no backup and no patched signature found; nothing to restore", file=sys.stderr)
    sys.exit(1)

if len(patched_hits) == 1 and len(stock_hits) == 0:
    print("already patched:", so)
    sys.exit(0)
if len(stock_hits) != 1:
    print(f"error: expected exactly 1 stock signature, found {len(stock_hits)}.", file=sys.stderr)
    print("This Proton build may differ; refusing to patch.", file=sys.stderr)
    sys.exit(1)

bak = so + ".bak"
if not os.path.exists(bak):
    shutil.copyfile(so, bak)
    print("backup written:", bak)
else:
    print("backup already exists, keeping it:", bak)

os.chmod(so, 0o644)
j = stock_hits[0] + SITE_OFF_IN_SIG
data[j:j+5] = PATCHD[SITE_OFF_IN_SIG:SITE_OFF_IN_SIG+5]
open(so, "wb").write(data)
print("patched site at file offset", j, "in", so)
PYEOF
