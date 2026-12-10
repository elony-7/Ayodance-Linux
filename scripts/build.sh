#!/bin/bash
# Build the TaskKeyHookWD.dll proxy (32-bit, CRT-free).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CXX="${CXX:-i686-w64-mingw32-g++}"
command -v "$CXX" >/dev/null 2>&1 || {
    echo "error: $CXX not found. Install mingw-w64 (package: mingw-w64-i686-dev / mingw-w64)." >&2
    exit 1
}

mkdir -p build
"$CXX" -c -O2 -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables \
    -o build/proxy.o src/TaskKeyHookWD_proxy.cpp
"$CXX" -shared -nostartfiles -nodefaultlibs -s -Wl,--entry,DllMain \
    -o build/TaskKeyHookWD.dll build/proxy.o src/TaskKeyHookWD.def -lkernel32

echo "built build/TaskKeyHookWD.dll ($(stat -c%s build/TaskKeyHookWD.dll) bytes)"
