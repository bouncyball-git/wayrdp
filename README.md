# wayrdp

A **Wayland-native, single-session RDP server** in pure C — *"wayvnc, but RDP."*

`wayrdp` attaches to your **running** Wayland session, captures it via
`xdg-desktop-portal` ScreenCast + PipeWire, encodes **RemoteFX Progressive /
H.264 (NVENC·VAAPI·x264)**, streams it over **RDPGFX**, and injects input via
`uinput`. It is **admin-only**: it shares the live session of the user it runs
as — no headless or virtual display.

It is built on **libfreerdp**'s server API (`freerdp_peer` + the
`*_server_context` channels), modelled on FreeRDP's `server/shadow`, and adds
the one subsystem upstream lacks: a **Wayland (portal + PipeWire) capture**.

> Status: **early scaffold.** The build skeleton, project structure, and
> subsystem interfaces are in place; the FreeRDP server loop and the
> capture/encode/input subsystems are stubs marked `TODO`. See
> [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Why another one

- **wayvnc** is VNC, not RDP.
- **KRdp** is C++/Qt.
- **lamco-rdp-server** is Rust/IronRDP.

`wayrdp` is the **pure-C / libfreerdp** point in that space: maximal alignment
with the C RDP ecosystem, the shadow server as a reference skeleton, and a
Wayland capture subsystem that slots in next to shadow's X11 one.

This is the successor to a Go prototype that proved the approach end-to-end
(hardware capture→encode, multi-monitor pointer mapping, the full RDPGFX
pipeline). wayrdp keeps the lessons and leans on libfreerdp instead of
hand-rolling the protocol.

## Build

```bash
cmake -S . -B build -DWAYRDP_SANITIZE=ON
cmake --build build
./build/wayrdp --help
```

### Dependencies

| Purpose            | Package (pkg-config)                  |
|--------------------|---------------------------------------|
| RDP server stack   | `freerdp3`, `freerdp-server3`, `winpr3` |
| Wayland capture    | `libpipewire-0.3`, `dbus-1` (portal)  |
| Encoding           | `libavcodec`, `libavutil`             |
| Auth               | libpam                                |
| Input              | `/dev/uinput` access (udev rule or root) |

The initial scaffold builds as pure-C stubs, so `cmake && make` works before the
libraries are wired in; each dependency becomes required as its subsystem lands.

## Runtime requirements (planned, mirrors the prototype)

- `/etc/pam.d/wayrdp` for PAM auth.
- `/dev/uinput` access (udev rule granting the `input` group, or run as root).
- `xdg-desktop-portal` + a backend (e.g. `-kde`), `pipewire`, `wireplumber`.

## License

Apache-2.0 — see [LICENSE](LICENSE). (Chosen for compatibility with libfreerdp,
which is Apache-2.0.)
