<!-- SPDX-License-Identifier: LGPL-2.1-or-later -->
# Changelog

## v0.3.12 — Current Stable

- Port of the Rust v0.3.17 fixes: default pin mode `reset-unpin`
  (teardown window opened by DirectInput release-path `Unacquire`
  callers `0x009C5AF0`/`0x009C5B06`, passthrough device `Release`s
  with a 2000-ref cushion `HELD_FLOOR_N`, close on `Present` /
  swapchain `Present` / `OnDeviceCreated`), `InsnLen` decoder
  extensions (33/FF ModRM, mod0 disp32/SIB, 6A/A1/64 forms) for
  `MakeTrampolineVar`, and `PostQuitMessage` forwarding via
  trampoline instead of swallowing (export left unpatched if
  trampoline creation fails). The periodic “Koneksi terputus.”
  event is the normal server-disconnect shutdown (verified
  ~49–50 min sessions, zero gameplay freezes).
- Script audit fixes: portable `dev-run.sh` defaults (no
  machine-specific paths), working `Makefile` (was referencing a
  nonexistent `.def` and the `CXX ?=` builtin trap), `AYODANCE_PIN_MODE`
  documented.

## v0.3.11

- DirectInput watcher never calls `Acquire` from the background thread
  (avoids `80070005`); the focus-loss latch is main-thread-only.

## v0.3.10

- Port of the DirectInput focus-loss reacquire fix: verified watcher +
  main-thread latch cycle.

## v0.3.9

- Re-license to LGPL-2.1-or-later with SPDX headers.

## v0.3.8

- Port of soak fixes round 3: FF25/E9-aware trampolines, DestroyWindow
  re-entrancy guard, `FreeLibraryAndExitThread` → `ExitThread`
  replacement, wait bracketing.

## v0.3.7

- Port of soak fixes: VirtualQuery stub guard, heartbeat capture,
  exit IAT hooks, DestroyWindow fallback removal, NETLOG ring.
