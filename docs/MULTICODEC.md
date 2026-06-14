# Multi-codec region scheduler (design)

Status: **design / not yet implemented.** Phase 1 (ClearCodec as a whole-frame
negotiable codec, `--codec clear`) is done; this document plans the scheduler
that makes ClearCodec production-appropriate by mixing it with AVC420 per region,
the way Lamco's "Multi-Codec Graphics Pipeline" does.

## Why

- **AVC420 / H.264** is 4:2:0 — smooth on photos/video/gradients, but lossy on
  chroma, so colored text edges fringe. Cheap per pixel.
- **ClearCodec** is lossless — pixel-perfect text/UI, and small *when content has
  runs* (solid fills, glyphs). But residual RLE explodes on photographic content
  (worst case ~4 bytes/pixel), so **whole-frame ClearCodec is a non-starter for
  general desktops.**

Neither codec is right for the whole screen. The win is routing each region to
the codec that fits it: **static text/UI → ClearCodec, motion/photo → AVC420.**

## The enabler

RDPGFX allows **multiple `SurfaceCommand`s per frame**, each with its own
`codecId` and rectangle, all inside one `StartFrame`/`EndFrame` on the **same
surface**. So one frame can carry ClearCodec rects (text) *and* an AVC420 update
(everything moving) composited together. Our `SurfaceFrameCommand` call in
`session.c` already does one command per frame; the scheduler issues N.

A second enabler: the **AVC420 metablock is a list of `regionRects` + per-rect
QP** (MS-RDPEGFX 2.2.4.4). The client only updates the listed rects. So we can
keep **one full-frame H.264 encoder** (temporal prediction intact — it always
sees the whole frame) but advertise only the AVC-classified dirty rects in the
metablock. No need to make H.264 encode arbitrary sub-rectangles.

## Pipeline (per captured frame)

```
grab BGRx ──► damage ──► classify ──► merge ──► emit (one StartFrame)
              (dirty     (each dirty   (tiles    ├─ ClearCodec cmd per text rect
               tiles)     tile: text    → rects)  ├─ AVC420 cmd: full-frame YUV,
                          vs photo)               │   metablock rects = photo rects
                                                  └─ EndFrame
```

1. **Damage** (`src/encode/damage.{c,h}`) — keep the previous frame; split the
   surface into a fixed tile grid (start 64×64, aligned to ClearCodec's glyph
   model). Mark a tile dirty by per-tile hash (FNV/xxhash) or `memcmp` vs the
   previous frame. Output: dirty tile coordinates. *Standalone win even before
   multi-codec: sending only dirty rects beats full frames.*
2. **Classify** (`src/encode/classify.c`) — per dirty tile → `CLEAR` or `AVC`.
   v1 heuristic: unique-colour count (sampled) or ClearCodec residual ratio vs a
   threshold. Few colours / high RLE ratio → `CLEAR`; else `AVC`. Must be cheap
   (hot loop).
3. **Merge** — coalesce adjacent same-class dirty tiles into a minimal rect set
   (greedy row-run + vertical coalesce); cap the rect count.
4. **Emit** — one `StartFrame`; for each `CLEAR` rect a ClearCodec
   `SurfaceCommand` (sub-rect encode); one AVC420 `SurfaceCommand` whose YUV is
   the full frame but whose metablock `regionRects` are the `AVC` rects; one
   `EndFrame`.

## Components / changes

| Piece | Change |
|---|---|
| `encode/damage.{c,h}` | new: previous-frame store + per-tile dirty detection |
| `encode/classify.c` | new: per-tile text-vs-photo heuristic |
| `encode/clearcodec.c` | extend `_frame` to encode a **sub-rect** `(x,y,w,h)` of the BGRx buffer (already takes stride; add offsets). Optionally add the **glyph cache** (port `glyph_cache.rs`) — repeated glyph tiles become tiny `GLYPH_HIT` payloads, ClearCodec's real wire win. |
| `encode/h264.c` | let the AVC420 metablock carry a **caller-supplied rect list** instead of a single full-frame region |
| `session.c` | replace the single-command tick with the schedule→multiplex loop above |
| `encoder.{c,h}` | the dispatcher grows a "scheduled/multi" mode that owns a ClearCodec **and** an H.264 encoder at once (today it owns exactly one) |

## Conformance / risks to validate (in order)

1. **Client composites mixed commands** — AVC420 partial-metablock rects +
   ClearCodec rects in the *same* frame on the *same* surface. Validate
   `xfreerdp3` first (its `clear.c` is our proven oracle), then **mstsc** (the
   client that gave us 0xD06 once already).
2. **ClearCodec sub-rect** — residual must cover exactly the sub-rect's `w*h`
   pixels (decoder hard-fails otherwise — `clear.c` `pixelIndex != pixelCount`).
3. **ClearCodec seqNumber across multiple commands/frame** — the decoder tracks
   one running seqNumber across *all* ClearCodec commands on the context. Each
   rect is one encode (one `seq++`), sent in order. Our encoder already does
   `(seq+1)%256` per call — keep every Clear command in send order, never skip.
4. **Classifier stability** — a tile flip-flopping CLEAR↔AVC frame to frame
   wastes bandwidth and can shimmer. Add hysteresis (stick with the last codec
   unless the score crosses a margin).
5. **Cost** — damage hash + classify must stay well under the frame budget at
   2560×1440. Profile; consider sampling tiles, SIMD memcmp.

## Phasing

- **P1 — done.** ClearCodec whole-frame, operator-selected (`--codec clear`).
- **P2a — done.** Tile-diff damage (`encode/damage.c`, exact per-tile compare vs a
  retained previous frame) → row-run rect coalescing → only changed rects sent,
  each as its own ClearCodec `SurfaceCommand` batched in one frame. Idle desktop
  sends nothing. Encoder also got an **SSE2 run-scanner** (~2.4× on flat content)
  and a **per-rect worker pool** (large frames encode rects in parallel; seq
  stamped in send order). Tests: `--damage-test`, `--clearcodec-test` (incl. a
  parallel multi-rect round-trip).
- **P2b — done.** The region scheduler (`encode/scheduler.c`): per-rect classify
  by ClearCodec bytes/pixel (flat/text → ClearCodec lossless, busy → AVC420),
  composited in one frame on a confirmed 10.x surface. AVC rects share one
  full-surface H.264 frame whose metablock advertises only those rects
  (`wayrdp_h264_frame_regions`); ClearCodec seqNumbers are stamped only for the
  rects actually sent (`encode_rects` + `seq_stamp`). A **whole-frame-AVC fast
  path** routes frames whose damage exceeds ~40% of the surface (window drag /
  scroll) to one cheap H.264 frame instead of many large ClearCodec rects.
  Default codec when AVC is available; `--codec clear` / `--codec avc` force a
  single codec. Test: `--scheduler-test`. Validated live on mstsc (negotiates
  v10.x, mixes Clear+AVC, stays responsive).
  Known limit: flat content painted by AVC during a large-motion frame stays
  slightly lossy until it next changes (a post-drag cleanup pass is future work).
- **P2c.** ClearCodec glyph cache (repeated-tile `GLYPH_HIT`).
- **P2d.** Tuning (tile size, threshold, hysteresis, rect caps) + mstsc
  validation.

## Prior art

How the mature open-source RDP servers (KRdp, GNOME Remote Desktop, Weston, FreeRDP
shadow) and lamco/IronRDP handle this exact problem — and why wayrdp defaults to
full-frame AVC420 instead of per-region mixing — is surveyed in
[RDP-SERVER-SURVEY.md](RDP-SERVER-SURVEY.md). Short version: **all of them pick one
codec per frame; none ships a ClearCodec encoder or per-region mixing.** Per-region
mixing exists only in Microsoft's closed-source Azure "mixed-mode".

## Reference

- Encoder modelled on IronRDP `ironrdp-graphics/src/clearcodec/` (MIT/Apache),
  used as a *reference* for the residual strategy; the wire format is pinned to
  MS-RDPEGFX 2.2.4.1 and verified byte-for-byte against FreeRDP's
  `clear_decompress` decoder (the mstsc-equivalent oracle).
- The glyph cache / V-bar layers in that crate are decode-side; our encoder is
  residual-only by design (P2c adds glyph caching as the one encode-side cache
  that pays off).
