# wayrdp

A **Wayland-native, single-session RDP server** in pure C — *"wayvnc, but RDP."*

`wayrdp` attaches to your **running** Wayland session, captures it via
`xdg-desktop-portal` ScreenCast + PipeWire, encodes **AVC420 / H.264** (for
desktop clients) or **RemoteFX Progressive** (for mobile clients), streams over
**RDPGFX**, and injects input via `uinput`. It is **admin-only**: it shares the
live session of the user it runs as — no headless or virtual display.

It is built on **libfreerdp**'s server API (`freerdp_peer` + the
`*_server_context` channels), modelled on FreeRDP's `server/shadow`, and adds
the one subsystem upstream lacks: a **Wayland (portal + PipeWire) capture**.

> Status: **v0.1 — functionally complete.** Live desktop streams to mstsc,
> FreeRDP (`xfreerdp3`/`sdl-freerdp3`) and the Microsoft RDP mobile clients,
> with keyboard + absolute pointer input, PAM auth, and a single-owner session
> model. Built clean under ASan/UBSan with the config/compositor parsers fuzzed.
> Design rationale and the phase-by-phase build plan: [docs/PLAN.md](docs/PLAN.md).

## Features

- **Live Wayland capture** — pure ScreenCast portal session (persistent restore
  token, consent once) + PipeWire, BGRx frames, zero-copy double-buffering.
- **RDPGFX streaming** with per-client codec negotiation:
  - **AVC420 / H.264** for desktop clients, encoded via libavcodec with a
    **NVENC → VAAPI → x264** auto-fallback (`--h264-encoder auto|nvenc|vaapi|x264`),
    tuned for sharp screen-content text.
  - **RemoteFX Progressive** for clients that disable AVC (e.g. the MS mobile
    client), with the **v8.1 caps clamp** that avoids the `0xD06` abort.
  - **ClearCodec** (lossless, pixel-perfect text) via `--codec clear`
    *(experimental)* — a from-scratch encoder (FreeRDP ships only a decoder),
    verified byte-for-byte against FreeRDP's `clear_decompress`. Heavy on
    photographic/video content; the default (`auto`) full-frame AVC420 is the
    fastest and smoothest for interactive use.
- **Input** via a `uinput` virtual keyboard + absolute pointer, with
  multi-monitor / HiDPI-correct pointer mapping (the device is ranged to the
  whole logical desktop; RDP coords map into the captured output's sub-rect).
- **Auth & session model** — TLS + PAM password auth, or **NLA** (CredSSP/NTLM)
  set via `wayrdp --set-nla-password` (auto-enabled once the SAM file exists; its
  secret is separate from the login password, an NTLM limitation). An admin-user
  allowlist, a single active owner with a reconnect window. On disconnect the
  session is left running as-is by default; `--lock-on-release` opts into
  `loginctl lock-session` to protect the physical screen.
- **Packaging** — PAM service, udev rule, systemd *user* service, a config file
  (keys == CLI flags), and `install.sh` / `uninstall.sh`.

## Why another one

- **wayvnc** is VNC, not RDP.
- **KRdp** is C++/Qt.
- **lamco-rdp-server** is Rust/IronRDP.

`wayrdp` is the **pure-C / libfreerdp** point in that space: maximal alignment
with the C RDP ecosystem, the shadow server as a reference skeleton, and a
Wayland capture subsystem that slots in next to shadow's X11 one. It is the
successor to a Go prototype that proved the approach end-to-end; wayrdp keeps the
hard-won lessons and leans on libfreerdp instead of hand-rolling the protocol.

## Build

```bash
./build.sh                 # debug build      -> build/debug/wayrdp
./build.sh release         # optimized, NVENC -> build/release/wayrdp
./build.sh asan            # ASan + UBSan     -> build/asan/wayrdp
./build.sh lsan            # LeakSanitizer    -> build/lsan/wayrdp
./build.sh fuzz            # libFuzzer harnesses (needs clang)
```

Or drive CMake directly:

```bash
cmake -S . -B build/cmake && cmake --build build/cmake && ./build/cmake/wayrdp --help
```

CMake options: `WAYRDP_SANITIZE` (`none`/`address`/`leak`), `WAYRDP_DIAGNOSTICS`
(the `--*-test` modes; ON for dev, OFF for release), `WAYRDP_FUZZ` (libFuzzer
parser harnesses; requires `CC=clang`). Note: NVENC can't initialise under
AddressSanitizer, so the `asan` build falls back to x264.

### Dependencies

| Purpose          | pkg-config / library                                   |
|------------------|--------------------------------------------------------|
| RDP server stack | `freerdp3`, `freerdp-server3`, `winpr3`, `winpr-tools3` |
| Wayland capture  | `libpipewire-0.3`, `libsystemd` (sd-bus portal client)  |
| H.264 encoding   | `libavcodec`, `libavutil`, `libswscale`                 |
| Auth             | `libpam`                                                |
| Input            | `/dev/uinput` (udev rule grants the `input` group)      |

NVENC needs the NVIDIA driver + `libnvidia-encode`; VAAPI needs a working
VA-API driver on the render node; x264 (`libx264` via libavcodec) is the
always-available software fallback. Note: NVENC can't initialise under
AddressSanitizer, so `-DWAYRDP_SANITIZE=ON` dev builds fall back to x264 —
release builds use NVENC.

## Install

```bash
./install.sh        # PREFIX=/usr/local by default
```

Installs the release binary, `/etc/pam.d/wayrdp`, the `/dev/uinput` udev rule +
`uinput` module autoload, adds you to the `input` group, a systemd **user**
service, and a default `~/.config/wayrdp/wayrdp.conf`.

**Reboot afterward** — a new `input` group only reaches graphical-session
processes after a full reboot (a GUI log out/in usually doesn't refresh it, and
`sg`/`newgrp` can't be used because they break the desktop portal's screen-cast).
Then:

```bash
systemctl --user enable --now wayrdp
```

The first connection pops a one-time screen-share consent dialog (pick a
monitor); the restore token makes subsequent runs silent. Use `--reset-consent`
to re-pick a monitor.

## Usage

```bash
wayrdp --port 3389                       # TLS-only + PAM, leave session unlocked on disconnect
wayrdp --lock-on-release                 # lock the desktop when the owner disconnects
wayrdp --allow-user alice --allow-user bob
wayrdp --h264-encoder nvenc              # force NVENC (else auto: nvenc→vaapi→x264)
wayrdp --h264-bitrate 8000               # cap AVC420 at 8 Mbps (0 = auto)
wayrdp --codec clear                     # force lossless ClearCodec (experimental)
wayrdp --no-avc                          # never H.264; force RemoteFX Progressive
wayrdp --set-nla-password                # set the NLA password (enables NLA), then exit
```

Connect from any RDP client, e.g.:

```bash
sdl-freerdp3 /v:HOST:3389 /u:USER /p:PASS /gfx:avc420   # or /gfx:progressive
```

All flags have config-file equivalents (key == long flag name); CLI overrides the
file. See `wayrdp --help` and `packaging/wayrdp.conf.example`.

### Diagnostics (dev builds)

`--capture-test` (grab frames → PPM), `--input-test` (inject a cursor/keyboard
sequence), `--auth-test` (exercise the ownership state machine),
`--clearcodec-test` (round-trip the ClearCodec encoder against FreeRDP's decoder),
`--damage-test` (unit-test the tile-diff damage tracker).

## Runtime requirements

- `xdg-desktop-portal` + a backend (e.g. `-kde`), `pipewire`, `wireplumber`.
- `/etc/pam.d/wayrdp` (installed by `install.sh`).
- `/dev/uinput` write access (the udev rule + `input` group, or run as root).
- Multi-monitor desktop bounds are read from `kscreen-doctor` on KDE (single
  output assumed elsewhere).

## License

Apache-2.0 (chosen for compatibility with libfreerdp, which is Apache-2.0). A
`LICENSE` file still needs to be added to the repo.
