# Multi-codec / region scheduler — built, tried, removed (decision record)

Status: **removed.** A per-frame ClearCodec/AVC420 region scheduler (`--codec
mixed`) was built and live-tested, then deleted. This records why, so it isn't
re-attempted without new information. The cross-project evidence behind the
decision is in [RDP-SERVER-SURVEY.md](RDP-SERVER-SURVEY.md).

## What was tried

The idea (from Lamco's marketing of a "Multi-Codec Graphics Pipeline") was to route
each part of the screen to the codec that fits it — **static text/UI → ClearCodec
(lossless), motion/photo → AVC420 (H.264)** — to get sharp text *and* cheap video
in one session. Two forms were implemented:

1. **Per-rectangle mixing** — ClearCodec rects + a partial-metablock AVC420 frame
   composited in one RDPGFX frame.
2. **Per-frame switching** — whole-frame AVC420 on motion, all-ClearCodec when idle.

## Why it was removed

- **Per-rectangle mixing misrenders on mstsc.** Bisected: `--codec clear` (pure
  ClearCodec) renders correctly, `--codec avc` (full-frame H.264) renders correctly,
  but sparse AVC420 `regionRects` + same-frame ClearCodec produced wrong rectangles.
  No open-source server does this and there is no reference encoder to validate
  against, so it was abandoned.
- **Per-frame switching is slower than plain AVC** with no clear win. Its per-frame
  full-surface `memcmp` (damage compute on the AVC path) roughly doubles memory
  traffic and drops the frame rate, so scrolling "didn't keep up." A lossy-restore
  "trickle" added to re-sharpen after motion produced a visible block-by-block crawl.
- **The field doesn't do this.** KRdp, GNOME Remote Desktop, Weston, and FreeRDP
  shadow all pick **one codec per frame**; none ships a ClearCodec encoder or
  per-region mixing. Only Microsoft's closed-source Azure "mixed-mode" does — and it
  needs a ClearCodec encoder **plus** a content classifier nobody open-source has
  built. See [RDP-SERVER-SURVEY.md](RDP-SERVER-SURVEY.md).

**Conclusion:** the validated, field-standard architecture is *default to full-frame
AVC420 (H.264), one codec per frame, rely on H.264 inter-frame P-frames* — which is
wayrdp's `--codec auto` default.

## What remains

- **`--codec auto`** (default) — full-frame AVC420, RemoteFX Progressive fallback for
  mobile. The core path.
- **`--codec clear`** *(experimental)* — the from-scratch ClearCodec encoder
  (`src/encode/clearcodec.c`) + tile-diff damage tracking (`src/encode/damage.c`).
  Kept because it is a genuine, validated artifact (the only open-source server-side
  ClearCodec encoder), and useful for lossless text on a fast LAN. Heavy on
  photographic/video content.

## If multi-codec is ever revisited

The *only* architecturally better path is Microsoft-style mixed-mode, which requires:
the ClearCodec encoder (exists ✓) **+** a content classifier **+** resolving why
mstsc misrenders subset AVC420 `regionRects`. And per the survey, IronRDP/lamco may
eventually ship a real ClearCodec encoder + classifier (issue #1158) worth porting —
re-check before rebuilding from scratch.
