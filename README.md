# ayodance-linux

Play **Audition AyoDance** (Indonesia, Megaxus) on Linux through Wine/Proton,
without modifying the game's own files.

The project ships two small, reversible changes:

1. **A 5-byte NOP patch** in your Proton runner's 32-bit `ntdll.so`
   (`scripts/patch-proton-ntdll.sh`). Audition calls `NtFreeVirtualMemory`
   with a misaligned `MEM_RELEASE` address; Wine rejects it and the game
   exits during startup. The patch removes that one alignment check.
2. **A proxy `TaskKeyHookWD.dll`** (`src/TaskKeyHookWD_proxy.cpp`) that sits
   where the game's XIGNCODE3 keyboard-hook module normally loads. It loads the
   genuine module (`TaskKeyHookWD_real.dll`) unchanged and repairs, in-process,
   the handful of places where Wine/Proton behaviour diverges from Windows:
   the protected module's manual mapping under Wine, D3D9 device-parent
   table corruption, device teardown ordering, and a few null-deref sites in
   post-login scene setup. The original DLL is always preserved for rollback.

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
- ⚠️ XIGNCODE3 server heartbeats are answered by our in-process stub; long
  in-lobby sessions are still being verified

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
- To build from source: `i686-w64-mingw32-g++`
  (Debian/Ubuntu: `sudo apt install g++-mingw-w64-i686`; Fedora:
  `sudo dnf install mingw32-gcc-c++`).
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

### 2. Build (or take the release DLL) and install the proxy

```bash
./scripts/build.sh            # or: make
./scripts/install.sh /path/to/AyoDance
```

`install.sh` preserves the genuine module DLL as
`TaskKeyHookWD.before.dll`, renames the original to
`TaskKeyHookWD_real.dll` (which the proxy loads at runtime), and copies the
proxy into place. It refuses to run if the folder doesn't look like an
AyoDance install.

### 3. Play (Faugus — no command line per run)

1. In Faugus, **Add Game** (or edit the existing AyoDance entry):
   - **Title:** anything, e.g. `Audition Ayodance`
   - **Path:** `<AyoDance dir>/patcher.exe` — *not* `Audition.exe`
     (the patcher supplies the `/T3ENTER` token the game needs)
   - **Prefix:** a fresh/empty folder, e.g. `~/Faugus/Ayodance`
   - **Runner:** `Proton-Ayodance` — the name the installer creates
     (a shortcut to your patched runner in
     `~/.local/share/Steam/compatibilitytools.d/`; if Faugus was open
     during install, restart it so the list refreshes)
   - **Launch Arguments:** `PROTON_USE_WINED3D=1` — this is the only
     variable needed; all AyoDance fixes are on by default
2. Click **Play**, then **Start** on the patcher, and log in as usual.

That's it — no `AYODANCE_*` variables, no terminal on game day. The two
one-time terminal steps above are only needed once per Proton build /
game install. (Manual equivalent of `install.sh` in a file manager:
rename `TaskKeyHookWD.dll` → `TaskKeyHookWD_real.dll`, keep a copy as
`TaskKeyHookWD.before.dll`, then copy the proxy in as `TaskKeyHookWD.dll`.)

### Uninstall / rollback

```bash
./scripts/uninstall.sh /path/to/AyoDance
```

This restores the genuine `TaskKeyHookWD.dll` from backup and removes the
renamed copy. Run the Proton patch script with `--restore` to undo step 1.

## Developer workflow

```bash
./scripts/dev-run.sh /tmp/ayodance-shim/run-001 AYODANCE_NETLOG=1
# builds, deploys the proxy to the game dir, kills the prefix wineserver,
# launches patcher.exe via umu-run; logs land in the given dir and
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
| `AYODANCE_TRACE_D3D=1` | off | Verbose D3D lifecycle logging only; the watcher/hooks run regardless |
| `AYODANCE_DECREF_ALWAYS=1` | off | Swallow device decrefs forever instead of startup-only |
| `AYODANCE_SYNCCONNECT=1` | off | Debug: synchronous-connect shim (breaks the working native flow — leave off) |
| `AYODANCE_UNWRAP=1` | off | Debug: log `pDevice` at D3DX texture calls |
| `AYODANCE_NOHOOK=1` | off | Don't load the genuine module (diagnostic A/B) |
| `PROTON_USE_WINED3D=0` | `1` | Use DXVK instead of wined3d (experimental; see docs) |

## Release packaging

```bash
./scripts/package-release.sh 0.1.0
# -> dist/ayodance-linux-0.1.0.tar.gz  (DLL + scripts + README + LICENSE)
```

## Repository layout

```
src/        proxy DLL source (single-file C++, .def)
scripts/    build / patch-proton / install / uninstall / dev-run / package
build/      compiled output (git-ignored)
dist/       release tarballs (git-ignored)
```

## License

MIT — see `LICENSE`. This is an independent compatibility project; Audition
and AyoDance are trademarks of their respective owners. No game assets are
distributed here.

## Troubleshooting

- **Game exits immediately / black window**: ensure the Proton patch was
  applied to the exact runner your launcher uses, and that the proxy DLL is
  the one from `scripts/build.sh`. Re-run install and check that
  `TaskKeyHookWD_real.dll` exists next to it.
- **“Error terdeteksi / Please try after N seconds” dialog**: expected during
  the first seconds on the login screen (a local countdown state machine);
  click OK and continue. It does not block login.
- **CAPTCHA box stays grey**: you are running without the compatibility shim —
  check `AYODANCE_NO_FAKE_XIGN` is not set in your launcher environment.
- **Launcher-specific env**: Steam launch options / Faugus / Lutris runners
  that scrub environment variables are fine — release defaults need none.
