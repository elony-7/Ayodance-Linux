#!/bin/bash
# Backwards-compatible wrapper: ntdll-only patching (see patch-proton.sh).
exec "$(dirname "$0")/patch-proton.sh" "$@" --ntdll-only
