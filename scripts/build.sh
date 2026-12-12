#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Build the dwmapi.dll shim (32-bit, CRT-free) + 64-bit forwarder stub.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CXX="${CXX:-i686-w64-mingw32-g++}"
command -v "$CXX" >/dev/null 2>&1 || {
    echo "error: $CXX not found. Install mingw-w64 (package: g++-mingw-w64-i686 / mingw-w64)." >&2
    exit 1
}
CXX64="${CXX64:-x86_64-w64-mingw32-gcc}"
command -v "$CXX64" >/dev/null 2>&1 || {
    echo "error: $CXX64 not found (needed for the 64-bit dwmapi.dll stub)." >&2
    exit 1
}

mkdir -p build
"$CXX" -c -O2 -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
    -o build/proxy.o src/TaskKeyHookWD_proxy.cpp
"$CXX" -shared -nostartfiles -nodefaultlibs -s -Wl,--entry,DllMain \
    -o build/dwmapi.dll build/proxy.o src/dwmapi.def -lkernel32
echo "built build/dwmapi.dll ($(stat -c%s build/dwmapi.dll) bytes)"

"$CXX64" -O2 -shared -nostartfiles -nodefaultlibs -Wl,--entry,DllMain \
    -o build/dwmapi64.dll shim64/dwmapi64.c shim64/dwmapi.def -lkernel32
echo "built build/dwmapi64.dll ($(stat -c%s build/dwmapi64.dll) bytes)"
