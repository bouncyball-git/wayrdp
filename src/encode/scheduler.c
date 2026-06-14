#include <stdlib.h>

#include "clearcodec.h"
#include "h264.h"
#include "scheduler.h"

/* When the changed area exceeds this percentage of the surface, the frame is
 * treated as "motion" and sent as one full-surface AVC420 frame (smooth, cheap on
 * scroll/drag/video). Below it, the frame is lossless ClearCodec. Biased low so
 * any real interaction takes the fast AVC path; only tiny changes (typing, cursor)
 * stay on pixel-perfect ClearCodec. */
#define SCHED_MOTION_PCT 1

struct wayrdp_scheduler
{
	int                width, height;
	wayrdp_clearcodec* clear; /* required */
	wayrdp_h264*       h264;  /* optional — NULL routes everything to ClearCodec */

	wayrdp_cc_out* cc;   /* per-rect ClearCodec output (scratch, sized to n) */
	int            cc_n;
	int            motion_active; /* last frame was AVC (motion) → drives keyframe/settle */

	RDPGFX_AVC420_BITMAP_STREAM avc_stream; /* holds the per-frame AVC metablock */
};

wayrdp_scheduler* wayrdp_scheduler_open(int width, int height, int bitrate_kbps,
                                        wayrdp_h264_encoder h264_enc)
{
	struct wayrdp_scheduler* s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->width = width;
	s->height = height;
	s->clear = wayrdp_clearcodec_open(width, height);
	if (!s->clear)
	{
		free(s);
		return NULL;
	}
	/* H.264 is best-effort: without it the scheduler degrades to ClearCodec-only. */
	s->h264 = wayrdp_h264_open(width, height, bitrate_kbps, h264_enc);
	return s;
}

int wayrdp_scheduler_has_avc(const wayrdp_scheduler* s)
{
	return s->h264 != NULL;
}

/* Emit one ClearCodec command for rect i, stamping its seqNumber in send order. */
static void emit_clear(wayrdp_scheduler* s, const wayrdp_rect* rects, int i, wayrdp_sched_cmd* cmds,
                       int* nc)
{
	wayrdp_clearcodec_seq_stamp(s->clear, i);
	cmds[(*nc)++] = (wayrdp_sched_cmd){ .codec_id = RDPGFX_CODECID_CLEARCODEC,
		                                .rect = rects[i],
		                                .data = s->cc[i].data,
		                                .length = s->cc[i].length,
		                                .extra = NULL };
}

int wayrdp_scheduler_frame(wayrdp_scheduler* s, const uint8_t* bgrx, int stride,
                           const wayrdp_rect* rects, int n, wayrdp_sched_cmd* cmds, int max_cmds,
                           int* n_cmds)
{
	*n_cmds = 0;
	if (n < 0 || max_cmds < 1 || (n > 0 && max_cmds < n + 1))
		return -1;

	/* Per-frame codec choice. Both legs are proven-correct in isolation; we never
	 * mix codecs within a frame or send sparse AVC regions (that combination
	 * misrenders on real clients).
	 *
	 *  - Motion (large changed area — scroll, drag, video) → one full-surface AVC420
	 *    frame: smooth, fast, the exact path that renders cleanly. A keyframe is
	 *    forced whenever AVC *resumes* after a gap, so a P-frame never references a
	 *    frame the client never received (the cause of intermittent stale regions).
	 *  - Settle: the first frame after motion stops sends one clean full-surface AVC
	 *    keyframe, so the final image is always complete (no half-updated screen).
	 *  - Tiny changes / idle → lossless ClearCodec for the changed rects, so freshly
	 *    drawn text is pixel-perfect. */
	if (s->h264)
	{
		size_t area = 0;
		for (int i = 0; i < n; i++)
			area += (size_t)rects[i].w * (size_t)rects[i].h;
		const int motion = area * 100 > (size_t)s->width * (size_t)s->height * SCHED_MOTION_PCT;

		if (motion || s->motion_active)
		{
			const wayrdp_rect full = { 0, 0, s->width, s->height };
			/* Keyframe on resume (motion after a gap) and on settle (motion → idle). */
			const int key = !s->motion_active || !motion;
			if (wayrdp_h264_frame_regions(s->h264, bgrx, stride, &full, 1, key, &s->avc_stream) ==
			    0)
			{
				cmds[0] = (wayrdp_sched_cmd){ .codec_id = RDPGFX_CODECID_AVC420,
					                          .rect = full,
					                          .data = s->avc_stream.data,
					                          .length = s->avc_stream.length,
					                          .extra = &s->avc_stream };
				*n_cmds = 1;
				s->motion_active = motion; /* settle (motion==0) ends the AVC run */
				return 0;
			}
			/* H.264 produced nothing (warm-up/error): force a keyframe next time and
			 * fall through to ClearCodec for this frame. */
			s->motion_active = 0;
		}
	}

	if (n == 0)
		return 0; /* nothing changed and no settle pending */

	/* ClearCodec damage path: every changed rect, lossless. */
	if (n > s->cc_n)
	{
		wayrdp_cc_out* p = realloc(s->cc, (size_t)n * sizeof(*p));
		if (!p)
			return -1;
		s->cc = p;
		s->cc_n = n;
	}
	if (wayrdp_clearcodec_encode_rects(s->clear, bgrx, stride, rects, n, s->cc) != 0)
		return -1;

	int nc = 0;
	for (int i = 0; i < n; i++)
		emit_clear(s, rects, i, cmds, &nc);

	*n_cmds = nc;
	return 0;
}

void wayrdp_scheduler_close(wayrdp_scheduler* s)
{
	if (!s)
		return;
	wayrdp_clearcodec_close(s->clear);
	wayrdp_h264_close(s->h264);
	free(s->cc);
	free(s);
}
