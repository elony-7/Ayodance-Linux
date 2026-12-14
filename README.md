# ayodance-linux

**Current Stable release: v0.3.12** (see the GitHub Release of the same
name for pre-built binaries + checksums).

Play **Audition AyoDance** (Indonesia, Megaxus) on Linux through Wine/Proton,
without modifying the game's own files.

The project ships two small, reversible changes:

1. **A 5-byte NOP patch** in your Proton runner's 32-bit `ntdll.so`
   (`scripts/patch-proton-ntdll.sh`). Audition calls `NtFreeVirtualMemory`
   with a misaligned `MEM_RELEASE` address; Wine rejects it and the game
   exits during startup. The patch removes that one alignment check.
2. **A `dwmapi.dll` shim inside the Proton runner** (single-file C++ in
   `src/TaskKeyHookWD_proxy.cpp`). Its
   84 exports (37 named + 47 ordinal) forward to `dwmapi_orig.dll` beside it (a forwards-only
   64-bit stub sits in `x86_64-windows/` so the global `dwmapi=n`
   override doesn't break 64-bit processes like `umu.exe`→`msi.dll`);
   the shim proper
   activates only inside `Audition.exe` (process guard in `DllMain`) and
   repairs, in-process, the handful of places where Wine/Proton behaviour
   diverges from Windows: the protected module's manual mapping under
   Wine, D3D9 device-parent table corruption, device teardown ordering,
   and a few null-deref sites in post-login scene setup.
   **Zero files inside the game folder are ever added, renamed, or
   modified** — everything lives in the runner (`Proton-Ayodance`).

No game binaries, memory dumps, or logs are part of this repository.

## Current status

- ✅ Patcher, splash, loading progress, and the **Dancer Login screen render**
- ✅ XIGNCODE3 initialization handled by a Wine compatibility shim (emulated session); login server session
  establishes and the **CAPTCHA (“code”) image + code are delivered**
- ✅ Correct credentials + CAPTCHA are accepted by the server and the client
  advances into post-login scene setup
- ✅ **Lobby reached and playing** (2026-12-11, user-confirmed in a
  zero-env Faugus session): after login the client enters the lobby,
  renders, stays connected, and gameplay works (see “Known-working
  configuration” below)
- ✅ **dwmapi port built & verified** (2026-12-12): clean build, all 84
  exports forward correctly; hook logic mirrors the in-game-verified
  Rust twin build-for-build
- ✅ **Runner-contained `dwmapi.dll` architecture verified** (2026-12-12):
  the shim lives in the Proton runner (`Proton-Ayodance`) with zero
  game-folder changes. (An earlier `version.dll` carrier loaded too
  late — post-unpack — for the SysEnter hook; `dwmapi.dll` is statically
  imported by `Audition.exe` and loads at import time like the old
  proxy did. Verified in-game: stub calls, `LightEnable` CURRENT,
  packets + ops repairs flowing.)
- ✅ **Multi-round heartbeat sessions verified** (~49–50 minutes in-game,
  zero gameplay freezes): XIGNCODE3 heartbeats are answered cleanly by
  the in-process stub across rounds
- ✅ **Clean exits**: the periodic “Koneksi terputus.” shutdown is the
  normal server-disconnect path. `reset-unpin` teardown protection
  (2000-ref cushion) plus `PostQuitMessage` forwarding give clean
  exits on server disconnect and on manual Quit (Alt+F4)

## Known-working configuration (lobby reached, 2026-12-11)

Zero-env play is the default now (verified with no `AYODANCE_*`
variables set — just launch via Faugus per above). The explicit
diagnostic form that first reached the lobby:

```bash
./scripts/dev-run.sh /tmp/ayodance-shim-pin-clean3 \
  AYODANCE_FAKE_XIGN=1 AYODANCE_NETLOG=1 AYODANCE_STUBLIGHT=1 \
  AYODANCE_PINDEVICE=1 AYODANCE_TRACE_D3D=1
# or simply:
./scripts/run-known-good.sh
```

Click **Start** on the patcher, then log in (CAPTCHA as usual). Verified
behaviour in that session: login screen → CAPTCHA → auth exchange →
lobby renders and stays up; protocol packets keep flowing in-lobby
(loopback exchange on both sockets). Notes:

- `AYODANCE_PINDEVICE=1` keeps the D3D9 device object alive across the
  login→lobby transition (Audition releases it to refcount 0 and reuses
  the same object without recreating it).
- During lobby texture creation the device-parent ops cell is repeatedly
  overwritten with small texture dimensions; the in-process VEH repair
  restores it (hundreds of times per session — expected, by design).
- The `[[0x3C6AE40]+0]` wrapper overwrite and the wined3d apply/reset
  export hooks are **off by default** (they caused the pre-lobby crashes);
  see the docs §11 before enabling them.

## Prerequisites

- A working Wine/Proton setup for AyoDance (Steam, Faugus Launcher, or Lutris)
  with a 32-bit-capable Proton runner you can patch (see below).
- To build from source: MinGW-w64 i686 g++ and x86_64 gcc
  (Debian/Ubuntu: `g++-mingw-w64-i686 gcc-mingw-w64-x86-64`;
  Fedora: `mingw32-gcc-c++ mingw64-gcc-c++`; Arch: `mingw-w64-gcc`).
- Or download a prebuilt `TaskKeyHookWD.dll` from GitHub Releases.

## Installation (end users)

### Fastest way — one command

Paste this in a terminal; it downloads the latest release, finds your
Proton runner and AyoDance install automatically (asks only if there's
a choice), patches/installs everything, and points your Faugus entry
at the right runner:

```bash
curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux/master/scripts/install-easy.sh -o /tmp/ayodance-install-easy.sh && bash /tmp/ayodance-install-easy.sh
```

Prerequisites: internet, a Proton runner installed (Steam/Faugus/etc.),
and AyoDance already installed somewhere (if it isn't found, the script
tells you exactly what to install first and to re-run). No runner copy
is shipped: the script patches the runner you already have, and checks
its exact version — the verified build is **Proton-Wineland
`wineland-11.0-20261202`** (other builds get a warning first). Preview
only:

```bash
AYODANCE_EASY_DRYRUN=1 AYODANCE_EASY_ASSUME_YES=1 \
  curl -fsSL https://raw.githubusercontent.com/elony-7/Ayodance-Linux/master/scripts/install-easy.sh -o /tmp/ayodance-install-easy.sh && bash /tmp/ayodance-install-easy.sh
```

Manual steps (what the script does for you) follow.

### 1. Patch your Proton runner (one time, per Proton build)

```bash
./scripts/patch-proton-ntdll.sh /path/to/your-proton-directory
```

This locates `lib/wine/i386-unix/ntdll.so` inside the Proton directory,
verifies the exact byte signature of the gate, saves `ntdll.so.bak`, and
applies the 5-byte NOP. Re-running is safe (it detects an already-patched
file). Undo with `--restore`:

```bash
./scripts/patch-proton-ntdll.sh /path/to/your-proton-directory --restore
```

### 2. Build (or take the release DLL) and install into the runner

```bash
./scripts/build.sh            # or: make
./scripts/install.sh /path/to/your-proton-directory
```

`install.sh` runs `patch-proton.sh`: the `ntdll.so` fix above plus the
`dwmapi.dll` shim installed into `files/lib/wine/i386-windows/` (stock
`dwmapi.dll` backed up as `dwmapi.dll.bak`, copied to
`dwmapi_orig.dll` for forwarding) and a default
`WINEDLLOVERRIDES += dwmapi=n` injected into the runner's `proton`
launch script. Existing Wine prefixes discovered on this machine
(Faugus library, default Faugus/Lutris paths) get the shim synced into
their `syswow64/` too, so a stale stock `dwmapi.dll` there can never
shadow it; the runner `version` file is also touched so Proton refreshes
older prefixes on next launch. The game folder is never touched.
(Upgrading from the
old game-folder proxy release? Run
`scripts/uninstall.sh --restore-game <ayodance-dir>` once to restore
the genuine `TaskKeyHookWD.dll` and remove the renamed copy.)

### 3. Play (Faugus — no command line per run)

1. In Faugus, **Add Game** (or edit the existing AyoDance entry):
   - **Title:** anything, e.g. `Audition Ayodance`
   - **Path:** `<AyoDance dir>/patcher.exe` — *not* `Audition.exe`
     (the patcher supplies the `/T3ENTER` token the game needs)
   - **Prefix:** a fresh/empty folder, e.g. `~/Faugus/Ayodance`
   - **Runner:** `Proton-Ayodance` — the Rust build's runner name
     (a shortcut to your patched runner in
     `~/.local/share/Steam/compatibilitytools.d/`, distinct from the
     C++ build's `Proton-Ayodance`; restart Faugus after install so
     the list refreshes)
   - **Launch Arguments:** `PROTON_USE_WINED3D=1 WINEDLLOVERRIDES=dwmapi=n`
     — all AyoDance fixes are on by default (`dwmapi=n` is also
     injected into the runner's `proton` script by the installer)
2. Click **Play**, then **Start** on the patcher, and log in as usual.

That's it — no `AYODANCE_*` variables, no terminal on game day. The
one-time terminal steps above are only needed once per Proton runner.

### Uninstall / rollback

```bash
./scripts/uninstall.sh /path/to/your-proton-directory
# upgrading from the old game-folder proxy? also run:
./scripts/uninstall.sh --restore-game /path/to/AyoDance
```

No checkout handy? Download the release tarball and run its uninstaller
(create the extract dir first — `tar -C` requires it to exist):

```bash
mkdir -p /tmp/ayodance-rust-uninstall
curl -fsSL https://github.com/elony-7/Ayodance-Linux/releases/download/v0.3.12/ayodance-linux-0.3.12.tar.gz -o /tmp/ayodance-rust.tar.gz
tar -xzf /tmp/ayodance-rust.tar.gz -C /tmp/ayodance-rust-uninstall
/tmp/ayodance-rust-uninstall/ayodance-linux-0.3.12/scripts/uninstall.sh ~/.local/share/Steam/compatibilitytools.d/Proton-Ayodance --prefix ~/Faugus/Ayodance
```

(Adjust the tarball version to the latest release. The uninstaller also
removes the `Proton-Ayodance` shortcut symlink if present.)

This restores the runner fully (`ntdll.so`, stock `dwmapi.dll`, original
`proton` launch script; `dwmapi_orig.dll` removed), and with
`--restore-game` puts back the genuine `TaskKeyHookWD.dll`.

## Developer workflow

```bash
./scripts/dev-run.sh /tmp/ayodance-shim/run-001 AYODANCE_NETLOG=1
# kills the prefix wineserver, launches patcher.exe via umu-run;
# logs land in the given dir and
# /tmp/opencode/ayodance-shim/shim.log
```

`dev-run.sh` takes the log directory first and optional `ENV=VAL` assignments
after it (same convention as the old `run.sh`). Key knobs:

| Variable | Default | Meaning |
|---|---|---|
| `AYODANCE_NO_FAKE_XIGN` | unset | Disable the XIGNCODE3 compatibility shim (real loader path; login fails under Wine with error `0x57`) |
| `AYODANCE_NETLOG=1` | off | Log send/recv payloads (hex) — noisy, for protocol work |
| `AYODANCE_STUBLIGHT` / `AYODANCE_NO_STUBLIGHT` | on | Stub wined3d light/stateblock functions (post-login crash workaround) |
| `AYODANCE_PINDEVICE` / `AYODANCE_NO_PINDEVICE` | on | Keep the D3D9 device alive across the login→lobby transition (lobby-critical) |
| `AYODANCE_PIN_MODE` | `reset-unpin` | Device pinning mode: `reset-unpin` (default; releases pass through during the teardown window opened by the DirectInput release path, with a 2000-ref cushion so the device survives teardown), `full` (pin forever), `login-only`, `off` |
| `AYODANCE_TRACE_D3D=1` | off | Verbose D3D lifecycle logging only; the watcher/hooks run regardless |
| `AYODANCE_DECREF_ALWAYS=1` | off | Swallow device decrefs forever instead of startup-only |
| `AYODANCE_SYNCCONNECT=1` | off | Debug: synchronous-connect shim (breaks the working native flow — leave off) |
| `AYODANCE_UNWRAP=1` | off | Debug: log `pDevice` at D3DX texture calls |
| `AYODANCE_NOHOOK=1` | off | Skip the XIGNCODE trace hooks after install (diagnostic A/B) |
| `PROTON_USE_WINED3D=0` | `1` | Use DXVK instead of wined3d (experimental; see docs) |

## Release packaging

```bash
./scripts/package-release.sh 0.1.0
# -> dist/ayodance-linux-0.1.0.tar.gz  (DLL + scripts + README + LICENSE)
```

## Repository layout

```
src/        proxy DLL source (single-file C++, dwmapi.def)
shim64/     64-bit dwmapi forwarder stub (dwmapi64.c + dwmapi.def)
scripts/    build / patch-proton / install / uninstall / dev-run / package
build/      compiled output (git-ignored)
dist/       release tarballs (git-ignored)
```

## License

LGPL-2.1-or-later — see `LICENSE`. This is an independent compatibility project; Audition
and AyoDance are trademarks of their respective owners. No game assets are
distributed here.

## Troubleshooting

- **Game exits immediately / black window**: ensure the Proton patch was
  applied to the exact runner your launcher uses (`scripts/patch-proton.sh`
  on that runner, or re-run the one-liner installer). The shim lives in
  the runner (`dwmapi.dll` + `dwmapi_orig.dll` in `i386-windows/`), not
  in the game folder.
- **“Error terdeteksi / Please try after N seconds” dialog**: expected during
  the first seconds on the login screen (a local countdown state machine);
  click OK and continue. It does not block login.
- **CAPTCHA box stays grey**: you are running without the compatibility shim —
  check `AYODANCE_NO_FAKE_XIGN` is not set in your launcher environment.
- **“Koneksi terputus.” dialog, then the game closes (~30–50 min in)**:
  normal server-disconnect shutdown, not a freeze. Relaunch and log in again.
- **Alt+Tab loses keyboard/mouse until refocus**: a switch that actually
  transfers Wine's foreground window (e.g. keyboard Alt-Tab to another X11
  window under GNOME/Wayland) can leave DirectInput polling dead until the
  game window is focused again — click the game window to refocus. Dock
  clicks and workspace switches that don't move Wine foreground are unaffected.
- **Launcher-specific env**: Steam launch options / Faugus / Lutris runners
  that scrub environment variables are fine — release defaults need none.
