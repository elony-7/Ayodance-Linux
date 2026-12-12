#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Backwards-compatible wrapper: ntdll-only patching (see patch-proton.sh).
exec "$(dirname "$0")/patch-proton.sh" "$@" --ntdll-only
