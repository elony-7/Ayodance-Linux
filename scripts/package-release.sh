#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Build a release tarball: dist/ayodance-linux-<version>.tar.gz
#   Usage: scripts/package-release.sh <version>    e.g. 0.1.0
set -eu
VERSION="${1:?usage: package-release.sh <version>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

"$ROOT/scripts/build.sh"

STAGE="dist/ayodance-linux-$VERSION"
rm -rf "$STAGE"
mkdir -p "$STAGE/scripts"
cp build/dwmapi.dll build/dwmapi64.dll "$STAGE/"
cp scripts/patch-proton.sh scripts/patch-proton-ntdll.sh scripts/install.sh scripts/uninstall.sh scripts/install-easy.sh "$STAGE/scripts/"
cp README.md LICENSE "$STAGE/"
chmod +x "$STAGE"/scripts/*.sh

mkdir -p dist
tar -czf "dist/ayodance-linux-$VERSION.tar.gz" -C dist "ayodance-linux-$VERSION"
echo "wrote dist/ayodance-linux-$VERSION.tar.gz ($(stat -c%s dist/ayodance-linux-$VERSION.tar.gz) bytes)"
