# wayrdp — Implementation Plan

> **For the agent picking this up:** this is a self-contained build plan for a
> new project. Read it top to bottom, then read `CLAUDE.md` in the repo root.
> Work **phase by phase**; each phase has a concrete *Done when* you can verify
> before moving on. When a FreeRDP API detail matters, **read the real headers**
> (`pkg-config --cflags freerdp3`) and the clone at `~/devel/nic/FreeRDP` —
> never guess a signature. A working Go prototype of this exact product lives at
> `~/devel/nic/gopher-rdp-server-master`; port its *logic* (portal handshake,
> PipeWire consumer, pointer-mapping math, encoder setup), not its architecture
> (it hand-rolled the RDP protocol; we do not).

---

## 1. Mission

A **Wayland-native, single-session RDP server** in **pure C**, built on
**libfreerdp**'s server API. It attaches to the **running** Wayland session of
the user it runs as, captures via `xdg-desktop-portal` ScreenCast + PipeWire,
encodes RemoteFX Progressive / H.264, streams over **RDPGFX**, and injects input
via `uinput`. *"wayvnc, but RDP."* Admin-only; no headless/virtual display.

## 2. Scope & non-goals

**In scope:** single live session capture; RDPGFX (AVC420 + RemoteFX
Progressive); keyboard + absolute pointer; multi-monitor/HiDPI pointer mapping;
PAM auth; single-owner admin session model; KDE/GNOME/wlroots portals.

**Non-goals:** headless/virtual displays; legacy GDI/bitmap codecs; RemoteApp;
audio (initially); clipboard/drives (later, optional); Windows/macOS hosts.

## 3. Locked decisions (do not relitigate)

1. **Pure C.** We live inside a C codebase (libfreerdp/WinPR are C; FreeRDP's
   `server/shadow` is C). Consistency with the host idiom beats C++ RAII when you
   are a guest in a C house. Pay the safety tax with tooling (§9), not language.
2. **Build on libfreerdp's server stack** — `freerdp_listener` / `freerdp_peer`
   and the `*_server_context` channels (esp. `rdpgfx_server_context`). Do **not**
   reimplement the connection sequence, MCS/GCC, licensing, or the RDPGFX wire
   format. Model the daemon on `server/shadow`.
3. **WinPR is the stdlib** — `wStream` (bounds-checked I/O), `WLog`, collections,
   threading, `sysinfo`. House style: single-exit `goto cleanup`, explicit
   `_new`/`_free` ownership pairs.
4. **The Wayland capture subsystem is the only novel piece** — it slots in beside
   shadow's X11 subsystem. Everything else is wiring libfreerdp.
5. **License Apache-2.0** (libfreerdp compatibility).

## 4. Hard-won lessons — MUST carry over

These were paid for in days of debugging on the prototype. Honor them.

- **RDPGFX caps version vs Microsoft mobile clients (the 0xD06 bug).** The MS
  **iOS/Android** client sets `RDPGFX_CAPS_FLAG_AVC_DISABLED` and advertises GFX
  caps up to v10.x. If the server **confirms a 10.x version**, the mobile client
  expects an AVC/H.264 graphics pipeline it just opted out of and aborts with
  **error 0xD06** *immediately after GFX setup, before any frame*. **Fix: for
  non-AVC codecs, confirm v8.1 (`0x00080105`), not the advertised 10.x.** AVC
  clients (mstsc, FreeRDP) may keep 10.x so AVC420/444 stays available. With
  `rdpgfx_server_context` this is a version field, not manual wire-building —
  find where it sets the confirmed capset and clamp it.
- **KDE portal will not persist a ScreenCast session that also includes
  RemoteDesktop.** To get silent reconnect (restore token, consent once),
  capture uses a **pure ScreenCast** portal session, and **input goes through
  `uinput`** (evdev), not the portal. Do not combine them.
- **RemoteFX Progressive RGB input:** use FreeRDP's `progressive_compress`
  (feed `PIXEL_FORMAT_BGRX32` directly). It is production-tested. Do **not** use
  xrdp's librfxcodec for RGB input — its RGB→YUV path is unexercised (xrdp only
  feeds it pre-converted YUV) and produces colored-mosaic garbage.
- **Pointer mapping (multi-monitor/HiDPI):** a uinput absolute device is
  stretched by libinput across the **whole logical desktop**. Range the device to
  the desktop bounding box and map RDP surface coords into the *captured output's*
  logical sub-rectangle. Sources: desktop bounds from the compositor
  (`kscreen-doctor -j` on KDE), output position/size from the portal stream.
  The prototype's `pointer.go` has the exact, layout-independent math — port it.
- **NLA:** the prototype's CredSSP/SPNEGO stack was incomplete and broke
  `xfreerdp` (Kerberos-first). With libfreerdp, NLA is handled by the library —
  use it properly rather than hand-rolling. Start with TLS-only, enable NLA via
  libfreerdp settings once the basics work.
- **Surface size:** strict clients require the RDPGFX surface ≤ the client
  desktop; clamp it.

## 5. Architecture & module layout

```
src/
  main.c              CLI, signals, daemon lifecycle
  server.{c,h}        freerdp_listener + peer accept; per-client thread
  peer.{c,h}          freerdp_peer callbacks: Capabilities/PostConnect/Activate
  gfx.{c,h}           rdpgfx_server_context lifecycle + the v8.1 caps clamp
  session.{c,h}       admin ownership model, capture→encode→send loop wiring
  auth.{c,h}          PAM (CGO-free, libpam directly)
  capture/
    capture.h         subsystem interface (see §6)
    portal.{c,h}      xdg-desktop-portal ScreenCast control plane (D-Bus)
    pipewire.c        PipeWire data plane → BGRx frames
  input/
    input.h           subsystem interface (see §6)
    uinput.c          uinput keyboard + absolute pointer
    pointer.{c,h}     RDP coords → compositor logical coords
  encode/
    encoder.h         subsystem interface (see §6)
    progressive.c     RemoteFX Progressive via progressive_compress
    h264.c            AVC420 via libavcodec (NVENC/VAAPI/x264) — later
  log.h               logging (migrate to WinPR WLog once peer loop exists)
```

Threading: one accept loop; one thread per peer (shadow's model). The
capture/encode loop runs on the peer thread (single session → at most one peer
streams). Keep the hot loop allocation-free.

## 6. Subsystem interfaces (the contracts to implement)

Keep these stable; they are the seams between libfreerdp wiring and the
Wayland-specific code.

```c
/* capture/capture.h */
typedef struct wayrdp_capture wayrdp_capture;
typedef struct {
    int width, height;        /* captured pixel size */
    int origin_x, origin_y;   /* output's logical position (pointer mapping) */
    int log_w, log_h;         /* output's logical size */
} wayrdp_capture_info;
wayrdp_capture* wayrdp_capture_open(const char* restore_token_path);
void wayrdp_capture_info_get(wayrdp_capture*, wayrdp_capture_info*);
int  wayrdp_capture_grab(wayrdp_capture*, const uint8_t** bgrx, int* stride);
void wayrdp_capture_close(wayrdp_capture*);

/* encode/encoder.h — RemoteFX Progressive (RDPGFX codec 0x0009) */
typedef struct wayrdp_encoder wayrdp_encoder;
wayrdp_encoder* wayrdp_encoder_open(int width, int height);
int  wayrdp_encoder_frame(wayrdp_encoder*, const uint8_t* bgrx, int stride,
                          const uint8_t** out, size_t* out_len); /* 0 ok, >0 no-change, <0 err */
void wayrdp_encoder_close(wayrdp_encoder*);

/* input/input.h — uinput */
typedef struct wayrdp_input wayrdp_input;
typedef struct { int desk_x, desk_y, desk_w, desk_h;   /* desktop bbox */
                 int out_x, out_y, out_w, out_h; } wayrdp_input_geometry; /* output sub-rect */
wayrdp_input* wayrdp_input_open(const wayrdp_input_geometry*);
void wayrdp_input_key(wayrdp_input*, int scancode, bool extended, bool down);
void wayrdp_input_motion(wayrdp_input*, int x, int y);
void wayrdp_input_button(wayrdp_input*, int button, bool down);
void wayrdp_input_close(wayrdp_input*);
```

## 7. Implementation phases

Each phase ends with a concrete, testable result. Commit at each green phase.

### Phase 0 — Scaffold & build skeleton
- CMake (`cmake_minimum_required 3.16`, C11, `compile_commands.json`).
  `option(WAYRDP_SANITIZE)` → `-fsanitize=address,undefined`. Find deps with
  `pkg_check_modules` (initially **not** REQUIRED so stubs build before wiring).
- `main.c`: arg parse (`--port`, `--bind`, `--help`, `--version`), SIGINT/TERM →
  stop flag, call `wayrdp_server_run()`.
- Stub `server.c`, the three subsystem `.c` files (return `-ENOSYS` + a TODO log),
  `log.h`.
- GitHub Actions CI: build with sanitizers on.
- **Done when:** `cmake -S . -B build && cmake --build build` succeeds and
  `./build/wayrdp --help` runs.

### Phase 1 — RDP listener + a connection that stays up
- `freerdp_listener` bound to the port; `PeerAccepted` spawns a peer thread.
- Wire `freerdp_peer`: TLS cert (self-signed for dev), settings, the
  Capabilities/PostConnect/Activate callbacks; **NLA off / TLS-only** to start.
- Read `server/shadow/shadow_client.c` for the exact peer lifecycle.
- **Done when:** `xfreerdp /v:127.0.0.1 /port:3389 +auth-only-off` (TLS) connects,
  negotiates capabilities, and holds the connection (black screen) with no crash.

### Phase 2 — RDPGFX channel + the 0xD06 fix
- Open `rdpgfx_server_context` on the peer; handle CapsAdvertise; send CapsConfirm,
  ResetGraphics, CreateSurface, MapSurfaceToOutput.
- **Apply the v8.1 clamp (§4).** Verify by connecting both `xfreerdp` and the
  **Microsoft Android client** — the latter must reach GFX-ready with **no 0xD06**.
- **Done when:** MS mobile client connects past setup (blank screen, no error);
  xfreerdp likewise.

### Phase 3 — Wayland capture subsystem
- `portal.c`: D-Bus to `org.freedesktop.portal.ScreenCast` — CreateSession,
  SelectSources (persist mode, store restore token at `restore_token_path`),
  Start, OpenPipeWireRemote → fd + node id. Port the exact sequence from the
  prototype's `portal/portal.go` (uses godbus; translate to sd-bus or libdbus).
- `pipewire.c`: connect the stream to the node, negotiate BGRx, deliver frames +
  geometry via the `wayrdp_capture` interface. Port `capture/pw.go`.
- **Done when:** frames flow; log frame size + the output geometry.

### Phase 4 — Encode + stream a live picture
- `progressive.c`: `progressive_context_new(TRUE)` + `progressive_compress`
  (BGRX32, full-frame REGION16). Port `encode/rfx/rfx.go`.
- Feed compressed frames to `rdpgfx_server_context` (Start/SurfaceBits or the
  WireToSurface2 progressive path + EndFrame).
- **Done when:** the live KDE desktop renders on **both** xfreerdp and the MS
  Android client, sustained, with the client sending FrameAcknowledge back.

### Phase 5 — Input
- `uinput.c`: keyboard + absolute pointer device. `pointer.c`: range the abs
  device to the desktop bbox; map RDP coords into the captured output sub-rect.
  Port `input/uinput.go` + `pointer.go` (the math is layout/HiDPI-independent).
- Handle libfreerdp's input callbacks (keyboard/unicode/mouse) on the peer.
- **Done when:** mouse movement, clicks, and typing work, correct on a
  multi-monitor and a HiDPI layout.

### Phase 6 — Auth + session ownership
- `auth.c`: PAM via `/etc/pam.d/wayrdp`. Admin-user allowlist; single owner at a
  time; reconnect window; `loginctl terminate-user` on logoff/ownership release.
  Port the model from the prototype's `server.go`/`session.go` access control.
- Then enable **NLA** through libfreerdp settings and verify mstsc + xfreerdp.
- **Done when:** only allowed users connect; ownership transitions are clean.

### Phase 7 — Packaging
- `/etc/pam.d/wayrdp`, udev rule for `/dev/uinput`, systemd **user** service,
  `install.sh`/`uninstall.sh` (rewrite ExecStart for PREFIX), a `.conf` parser
  (config keys == CLI flag names; CLI overrides file).

### Phase 8 — Hardening
- **Fuzz** the client→server PDU parsing paths (libFuzzer harness).
- ASan/UBSan soak under real sessions.
- Multiple encoders (NVENC→VAAPI→x264 auto-fallback), codec negotiation
  (AVC420 for desktop clients, Progressive for mobile), multi-monitor selection.

## 8. Build & dependencies

`freerdp3`, `freerdp-server3`, `winpr3`, `libpipewire-0.3`, `dbus-1` (or sd-bus),
`libavcodec`, `libavutil`, libpam; `/dev/uinput` access. CMake + pkg-config.
The prototype's build needed `CGO_CFLAGS_ALLOW` for PipeWire's
`-fno-strict-overflow`; in C you just compile normally.

## 9. Safety & testing discipline (non-optional — this is the C tax)

- **CI builds with `-fsanitize=address,undefined` from Phase 0.**
- **Fuzz every parser** that touches client bytes (Phase 8, but design parsers
  fuzzable from the start: pure functions over `(buf, len)`).
- **Bounds-check every read** with WinPR `Stream_CheckAndLogRequiredLength`
  before `Stream_Read_*` — copy the pattern from libfreerdp's own parsers.
- `-Wall -Wextra` clean; treat warnings as smells.
- Manual test matrix per phase: `xfreerdp` (Linux), **mstsc** (Windows), **MS RDP
  Android** (the strict one that found 0xD06). A change isn't done until the
  Android client is happy.

## 10. FreeRDP reference map (read these in `~/devel/nic/FreeRDP`)

- `server/shadow/shadow_server.c`, `shadow_client.c` — the daemon + peer model.
- `server/shadow/shadow_subsystem.{c,h}` — the capture subsystem interface to
  mirror for Wayland (look at the X11 subsystem as the template).
- `channels/rdpgfx/server/rdpgfx_main.c` — the GFX server context (caps confirm,
  surface commands) — this is where the v8.1 clamp lives.
- `libfreerdp/codec/progressive.c` — `progressive_compress` signature & usage.
- `include/freerdp/listener.h`, `peer.h`, `freerdp.h` — server entry points.

## 11. Open questions (decide as you reach them)

- sd-bus vs libdbus-1 for the portal (sd-bus = fewer deps if systemd present).
- Whether to vendor only the progressive codec later to drop the full freerdp dep
  (deferred — keep the dependency until the rest works; revisit in Phase 8).
- AVC444 vs AVC420 for desktop clients.

## 12. Definition of done (v0.1)

The MS Android client **and** xfreerdp **and** mstsc each get a live, input-
responsive KDE desktop over RDPGFX (Progressive for mobile, AVC for desktop),
authenticated via PAM, with the single-owner admin model — built clean under
ASan/UBSan, with the PDU parsers fuzzed.
