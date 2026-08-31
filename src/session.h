#ifndef WAYRDP_SESSION_H
#define WAYRDP_SESSION_H

#include <stdint.h>

#include <freerdp/server/rdpgfx.h>

#include "capture/capture.h"
#include "encode/encoder.h"

/* The capture→encode→send loop for one streaming peer. Grabs a frame from the
 * (shared) capture, RemoteFX-Progressive encodes it, and ships it over RDPGFX
 * as a surface frame command. See docs/PLAN.md §5/§7 Phase 4. */

typedef struct wayrdp_session wayrdp_session;

/* Max surfaces we stream to (one per monitor when the grab is the whole desktop). */
#define WAYRDP_MAX_SURFACES 16

/* One GFX surface and the region of the capture it shows. A single-output grab uses
 * one region covering the whole capture; a whole-desktop grab uses one per monitor,
 * so an idle monitor costs no encode at all. */
typedef struct
{
	uint16_t surface_id;
	int      x, y, w, h;   /* source region within the capture buffer */
	int      tw, th;       /* encoded/surface size; == w,h means no scaling */
} wayrdp_surface_region;

/* Start streaming the capture to `n_regions` surfaces on `gfx` using `codec` (falls
 * back to Progressive if AVC420 can't be opened). Each region gets its own encoder
 * sized to it. Neither cap nor gfx is owned. Returns NULL on failure. */
wayrdp_session* wayrdp_session_start(wayrdp_capture* cap, RdpgfxServerContext* gfx,
                                     const wayrdp_surface_region* regions, int n_regions,
                                     wayrdp_codec codec, int bitrate_kbps,
                                     wayrdp_h264_encoder h264_enc);

/* Grab + encode + send one frame. Returns 0 if a frame was sent, >0 if there
 * was nothing to send (throttled or no new frame), <0 on error. */
int wayrdp_session_tick(wayrdp_session* s);

/* Record a client FrameAcknowledge (flow control). */
void wayrdp_session_ack(wayrdp_session* s, uint32_t frame_id);

/* Client sent SUSPEND_FRAME_ACKNOWLEDGEMENT (it will no longer ack frames, as MS
 * mobile clients do). Stop gating on acks so the stream doesn't freeze. */
void wayrdp_session_suspend_acks(wayrdp_session* s);

/* Force the next tick to deliver a full-surface frame (e.g. after the client
 * resumes output following a Suppress Output / minimize). */
void wayrdp_session_request_full(wayrdp_session* s);

/* Repaint specific regions on the next tick (client RefreshRect): encodes just
 * these rects (plus any compositor damage) from the current frame, re-delivering it
 * if the screen is static. Cheap — a 1-tile request costs ~one tile. */
void wayrdp_session_request_rects(wayrdp_session* s, const wayrdp_rect* rects, int n);

void wayrdp_session_stop(wayrdp_session* s);

#endif /* WAYRDP_SESSION_H */
