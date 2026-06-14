#ifndef WAYRDP_SCHEDULER_H
#define WAYRDP_SCHEDULER_H

#include <stddef.h>
#include <stdint.h>

#include <freerdp/channels/rdpgfx.h>

#include "damage.h"  /* wayrdp_rect */
#include "encoder.h" /* wayrdp_h264_encoder */

/* Multi-codec region scheduler (docs/MULTICODEC.md P2b). Given a frame's damage
 * rectangles, it routes each one to the codec that fits: flat/text rects →
 * ClearCodec (lossless, pixel-perfect), busy/photographic rects → AVC420 (H.264,
 * cheap on motion). Both composite onto one surface in a single frame — the
 * client confirmed a 10.x capset, which accepts ClearCodec and AVC420 together.
 *
 * Classification reuses the ClearCodec size as the busyness signal: a rect that
 * compresses poorly under ClearCodec (high bytes/pixel) is photographic and goes
 * to AVC. The AVC rects share one full-surface H.264 frame (prediction intact)
 * whose metablock advertises only those rects for blit. */

typedef struct
{
	uint32_t       codec_id; /* RDPGFX_CODECID_CLEARCODEC or RDPGFX_CODECID_AVC420 */
	wayrdp_rect    rect;     /* surface destination rectangle */
	const uint8_t* data;     /* scheduler-owned, valid until the next frame */
	size_t         length;
	void*          extra; /* &RDPGFX_AVC420_BITMAP_STREAM for AVC420, else NULL */
} wayrdp_sched_cmd;

typedef struct wayrdp_scheduler wayrdp_scheduler;

/* Open a scheduler for an w×h surface. The H.264 leg is optional: if no backend
 * opens, every rect is routed to ClearCodec (still a working damage path).
 * Returns NULL only if the ClearCodec leg can't open. */
wayrdp_scheduler* wayrdp_scheduler_open(int width, int height, int bitrate_kbps,
                                        wayrdp_h264_encoder h264_enc);

/* Schedule one frame's `n_rects` damage rects into a command list, written to
 * cmds[0..*n_cmds): one full-surface AVC420 command if the frame is motion (large
 * changed area), else one ClearCodec command per changed rect. `max_cmds` must be
 * at least n_rects + 1. Send the commands in order within one StartFrame/EndFrame.
 * Returns 0 on success, <0 on error. */
int wayrdp_scheduler_frame(wayrdp_scheduler* s, const uint8_t* bgrx, int stride,
                           const wayrdp_rect* rects, int n_rects, wayrdp_sched_cmd* cmds,
                           int max_cmds, int* n_cmds);

/* Whether the AVC (H.264) leg is available (else scheduler is ClearCodec-only). */
int wayrdp_scheduler_has_avc(const wayrdp_scheduler* s);

void wayrdp_scheduler_close(wayrdp_scheduler* s);

#endif /* WAYRDP_SCHEDULER_H */
