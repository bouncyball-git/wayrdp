# How other open-source RDP servers handle the encode pipeline

A cross-project survey (codec selection, damage tracking, frame scheduling) done to
validate wayrdp's architecture against the mature implementations. Conducted by
multi-source web research + reading the FreeRDP shadow source locally; claims below
were adversarially verified. **Snapshot date: 2026-06** — see *Time-sensitivity*.

## TL;DR

wayrdp's default — **full-frame AVC420 (H.264), one codec per frame, relying on
H.264 inter-frame P-frames, with an in-flight cap of 2** — is exactly the canonical
open-source RDP server architecture. The two closest analogs (KDE KRdp and GNOME
Remote Desktop, both Wayland + PipeWire + FreeRDP-server, same as us) ship precisely
this. The per-rectangle ClearCodec+AVC region scheduler was a detour: **no
open-source RDP server does per-region codec mixing**, and **none ships a working
ClearCodec encoder**.

## The four definitive answers

### 1. Nobody does per-rectangle codec mixing — one codec per frame, always
Unanimous across KRdp, GNOME Remote Desktop, FreeRDP shadow, and Weston.
- **FreeRDP shadow** (`shadow_client_send_surface_gfx`): an if/else priority cascade
  — `AV1 → AVC444 → AVC420 → RemoteFX → Progressive → Planar → Uncompressed` — with an
  immediate return per branch, applied to the whole damage region (collapsed to one
  bounding rect first).
- **KRdp**: `EncodingMode` enum is just `{ H264, Progressive }`. No mixing.
- **Weston RDP backend**: `if (RemoteFxCodec) else if (NSCodec) else raw`.
- **GNOME Remote Desktop**: binary — AVC420 if a hardware-accel session, else RFX
  Progressive.

Per-region mixing IS real, but only in **Microsoft's closed-source Azure Virtual
Desktop** ("mixed-mode": a text codec + AVC for video, sent as multiple
`WIRE_TO_SURFACE_PDU_1` PDUs each with its own `codecId` between StartFrame/EndFrame).
The RDPGFX wire format permits it; no open-source server implements it.

### 2. Full-frame AVC420 + P-frames is the default for the closest analogs
- **KRdp** defaults `negotiatedMode = Progressive`, then upgrades to `H264` if the
  client supports AVC420 (`avcSupported && yuv420Supported`). The H.264 path sends one
  full-frame rect and sets the P-frame flag once `has_first_frame` is true.
- **GNOME Remote Desktop** gates AVC on cap flags (`FreeRDP_GfxH264`,
  `FreeRDP_GfxAVC444v2`) and relies on AVC420 P-frames
  (`quantQualityVals[i].p = has_first_frame ? 1 : 0`). (Its *software/no-GPU* default
  is actually RFX Progressive; AVC needs NVENC/VAAPI.)
- **lamco-rdp-server** (Rust/IronRDP): ships H.264-only (AVC420/AVC444) over EGFX.

RemoteFX Progressive is the universal **fallback** for non-H.264 clients (mobile,
no-GPU). So "full-frame AVC" is the H.264 branch, not the only behavior — exactly
wayrdp's model (AVC default, Progressive fallback on the v8.1 path).

### 3. No open-source RDP server has a working ClearCodec *encoder*
- FreeRDP `clear_compress()` is a `TODO: not implemented` stub (decoder-only).
- IronRDP's server-side EGFX API has no ClearCodec encoder.
- lamco's "Multi-Codec Graphics Pipeline" / ClearCodec is an **unmerged proposal**
  (IronRDP issue #1158, open as of this snapshot) — **not shipping code**. lamco's
  actual releases (latest v1.4.2) are H.264-only.

Implication: wayrdp's `src/encode/clearcodec.c` is, as far as this survey found, the
**only open-source server-side ClearCodec encoder that exists**. ClearCodec *is* the
mandatory lossless text codec in MS-RDPEGFX (the "custom text codec" in Microsoft's
mixed-mode), so the encoder is the prerequisite for ever doing real mixed-mode — but
the scheduling/classifier around it is the hard, unsolved-in-open-source part.

### 4. Scroll/blocky/framerate problems are fixed by damage + flow control, not mixing
- **KRdp** caps in-flight frames at **2** (`MaximumInFlightFrames = 2`, gated by
  `hasInFlightCapacity()`), tracks `frameDelay = encodedFrames - totalFramesDecoded`
  from `RDPGFX_FRAME_ACKNOWLEDGE` PDUs, and **dynamically sets the target framerate**
  (`frameRate = max(1.0, average * 0.5)` → `setMaxFramerate`).
- **GNOME Remote Desktop** runs damage detection after colour conversion and **drops
  zero-damage frames** before encode.
- **Weston** decomposes damage via `pixman_region32_rectangles` and encodes only the
  damaged region.

## The one insight that explains wayrdp's slow scheduler

> KRdp's and GNOME's **full-frame AVC path does NOT damage-track** — it sends the
> whole rect and lets H.264 compress the unchanged regions. Damage tracking is applied
> only to their **RemoteFX Progressive** fallback path.

wayrdp's region scheduler added a full-frame `memcmp` (damage compute) to the AVC
path that **none of the analogs do** — roughly doubling per-frame memory traffic and
dropping the frame rate, which is why scrolling "didn't keep up." Plain `--codec avc`
(no damage compute) matches the analogs and scrolls correctly. **Lesson: do not
damage-track the AVC path.**

## Two cheap refinements this survey surfaced

1. **Adaptive framerate from ack-delay.** wayrdp uses a fixed 15 ms frame poll; KRdp
   derives the target framerate from measured frame-acknowledge delay and lowers it
   under congestion. A small, proven win for slow links.
2. **Never damage-track the AVC path** (above). If the `mixed` scheduler is ever
   revisited, the AVC branch must skip the full-frame `memcmp` (use a cheap *sampled*
   motion check only to decide motion-vs-idle).

## Decision for wayrdp (recorded; do not relitigate)

- **Default = full-frame AVC420** (`--codec auto`). Matches KRdp/GNOME exactly.
- `--codec clear` = lossless ClearCodec (our from-scratch encoder).
- `--codec mixed` = the per-frame region scheduler, **opt-in / experimental**
  (correct but lower frame rate than plain AVC until refinement #2 lands).
- Per-rectangle (sparse-AVC-region) mixing is **abandoned**: it misrenders on mstsc,
  and the analogs sidestep the issue by always sending full-frame AVC.

The only architecturally *better* path is Microsoft's closed-source mixed-mode, which
would require: the ClearCodec encoder (done ✓) **+** a content classifier **+**
resolving the mstsc sparse-`regionRects` rendering issue. A real project, not a tweak.

## Open questions (unresolved by the survey)

- Do KRdp/GNOME ever force an IDR keyframe on large damage to recover the AVC stream
  from decoder desync (the usual cause of "blocky after scroll")?
- Does any server send AVC420 with `regionRects` that are a *subset* of the surface,
  and does **mstsc** render that correctly? (wayrdp's empirical answer: a sparse
  subset misrenders on mstsc — new data; the analogs avoid it via full-frame AVC.)
- Is there any **C** reference ClearCodec encoder anywhere, or must mixed-mode be
  built from the MS-RDPEGFX spec (~2,500 lines)?

## Time-sensitivity

IronRDP/lamco's multi-codec work is actively evolving (issue #1158 open; lamco
advertises "v1.5.0 coming soon"). A real ClearCodec encoder could land in IronRDP/lamco
after this 2026-06 snapshot — re-check before concluding it will never exist. It would
be **Rust**, though; wayrdp is C, so adoption would mean a port or a clean-room build.

## Sources (primary unless noted)

- KDE KRdp — https://github.com/KDE/krdp
- GNOME Remote Desktop MR #294 — https://gitlab.gnome.org/GNOME/gnome-remote-desktop/-/merge_requests/294
- FreeRDP shadow — https://github.com/FreeRDP/FreeRDP/blob/master/server/shadow/shadow_client.c
- Weston RDP backend — https://github.com/microsoft/weston-mirror/blob/b84745b/libweston/backend-rdp/rdp.c
- IronRDP multi-codec proposal — https://github.com/Devolutions/IronRDP/issues/1158
- lamco-rdp-server — https://github.com/lamco-admin/lamco-rdp-server
- MS-RDPEGFX (ClearCodec mandatory; wire format) — https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/31c6e2b1-335b-4a75-9454-bb2309958c21
- Azure Virtual Desktop "Graphics encoding over RDP" (mixed-mode) — https://learn.microsoft.com/en-us/azure/virtual-desktop/graphics-encoding
