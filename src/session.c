#include <stdlib.h>
#include <time.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/codec/color.h>

#include "encode/damage.h"
#include "encode/encoder.h"
#include "encode/scheduler.h"
#include "log.h"
#include "session.h"

/* Cap on frames sent but not yet acknowledged, so we don't outrun the client. */
#define WAYRDP_MAX_INFLIGHT 2

/* Max changed rectangles sent per frame before the damage tracker collapses them
 * to a bounding box (docs/MULTICODEC.md P2a). */
#define WAYRDP_MAX_DAMAGE_RECTS 96

/* Damage tile size (also ClearCodec's natural tile/glyph granularity). */
#define WAYRDP_DAMAGE_TILE 64

struct wayrdp_session
{
	wayrdp_capture*      cap; /* shared, not owned */
	RdpgfxServerContext* gfx; /* not owned */
	wayrdp_encoder*      enc; /* owned */
	uint16_t             surface_id;
	int                  width, height;
	uint32_t             frame_id;
	uint32_t             last_ack;
	wayrdp_scheduler*    scheduler; /* owned; set instead of enc in SCHEDULED mode */
	wayrdp_sched_cmd*    cmds;      /* owned scratch for scheduler command list */
	wayrdp_damage*       damage; /* owned; NULL unless the codec uses the damage path */
	wayrdp_rect*         rects;  /* owned scratch for damage rects */
	wayrdp_encoded_frame* eframes; /* owned scratch for per-rect encoded output */
	int                  max_rects;
};

static uint32_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

wayrdp_session* wayrdp_session_start(wayrdp_capture* cap, RdpgfxServerContext* gfx,
                                     uint16_t surface_id, wayrdp_codec codec, int bitrate_kbps,
                                     wayrdp_h264_encoder h264_enc)
{
	wayrdp_capture_info info;
	wayrdp_capture_info_get(cap, &info);

	struct wayrdp_session* s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->cap = cap;
	s->gfx = gfx;
	s->surface_id = surface_id;
	s->width = info.width;
	s->height = info.height;

	/* SCHEDULED owns a scheduler (ClearCodec + AVC420); other codecs open a plain
	 * encoder. gfx already CONFIRMED `codec`, so failing to open it would diverge
	 * from what the client expects — fail the session cleanly instead. */
	if (codec == WAYRDP_CODEC_SCHEDULED)
		s->scheduler = wayrdp_scheduler_open(info.width, info.height, bitrate_kbps, h264_enc);
	else
		s->enc = wayrdp_encoder_open(codec, info.width, info.height, bitrate_kbps, h264_enc);
	if (!s->scheduler && !s->enc)
	{
		wlog_error("session: encoder open failed for the negotiated codec");
		free(s);
		return NULL;
	}

	/* The scheduler and the ClearCodec encoder both stream per-rect, so they need
	 * the damage tracker. Allocation failure on the ClearCodec-only path falls back
	 * to full frames; on the scheduler path it is fatal (no full-frame mode). */
	const int wants_damage =
	    s->scheduler || (s->enc && wayrdp_encoder_supports_damage(s->enc));
	if (wants_damage)
	{
		s->damage = wayrdp_damage_new(info.width, info.height, WAYRDP_DAMAGE_TILE);
		s->rects = malloc(sizeof(wayrdp_rect) * WAYRDP_MAX_DAMAGE_RECTS);
		s->eframes = malloc(sizeof(wayrdp_encoded_frame) * WAYRDP_MAX_DAMAGE_RECTS);
		s->cmds = malloc(sizeof(wayrdp_sched_cmd) * (WAYRDP_MAX_DAMAGE_RECTS + 1));
		if (s->damage && s->rects && s->eframes && s->cmds)
			s->max_rects = WAYRDP_MAX_DAMAGE_RECTS;
		else if (s->scheduler)
		{
			wlog_error("session: damage allocation failed");
			wayrdp_session_stop(s);
			return NULL;
		}
		else
		{
			wayrdp_damage_free(s->damage);
			free(s->rects);
			free(s->eframes);
			free(s->cmds);
			s->damage = NULL;
			s->rects = NULL;
			s->eframes = NULL;
			s->cmds = NULL;
			wlog_warn("session: damage tracking unavailable — streaming full frames");
		}
	}

	const char* codec_label = codec == WAYRDP_CODEC_AVC420       ? "AVC420 / H.264"
	                          : codec == WAYRDP_CODEC_CLEARCODEC ? "ClearCodec (lossless)"
	                          : codec == WAYRDP_CODEC_SCHEDULED
	                              ? (wayrdp_scheduler_has_avc(s->scheduler)
	                                     ? "scheduled: ClearCodec + AVC420"
	                                     : "scheduled: ClearCodec (no AVC backend)")
	                              : "RemoteFX Progressive";
	wlog_info("session: streaming %dx%d (%s%s) to surface %u", info.width, info.height, codec_label,
	          s->damage ? ", damage-tracked" : "", surface_id);
	return s;
}

/* Damage path: send only the changed rectangles, each as its own ClearCodec
 * SurfaceCommand, batched in one StartFrame/EndFrame. Returns 0 sent, 1 nothing
 * to send, <0 on error. */
static int tick_damage(wayrdp_session* s, const uint8_t* bgrx, int stride)
{
	const int n = wayrdp_damage_compute(s->damage, bgrx, stride, s->rects, s->max_rects);
	if (n == 0)
		return 1; /* nothing changed — send nothing */

	/* Encode all changed rects in one batch (parallel for large frames), then send
	 * them in order — seqNumbers were stamped in this same order. */
	if (wayrdp_encoder_frame_rects(s->enc, bgrx, stride, s->rects, n, s->eframes) != 0)
	{
		wlog_error("session: rect batch encode failed");
		return -1;
	}

	const uint32_t       fid = ++s->frame_id;
	RDPGFX_START_FRAME_PDU start = { .frameId = fid, .timestamp = now_ms() };
	if (s->gfx->StartFrame(s->gfx, &start) != CHANNEL_RC_OK)
	{
		wlog_error("session: StartFrame failed");
		return -1;
	}

	size_t total = 0;
	for (int i = 0; i < n; i++)
	{
		const wayrdp_rect r = s->rects[i];
		RDPGFX_SURFACE_COMMAND cmd = {
			.surfaceId = s->surface_id,
			.codecId = s->eframes[i].codec_id,
			.format = PIXEL_FORMAT_BGRX32,
			.left = (UINT32)r.x,
			.top = (UINT32)r.y,
			.right = (UINT32)(r.x + r.w),
			.bottom = (UINT32)(r.y + r.h),
			.width = (UINT32)r.w,
			.height = (UINT32)r.h,
			.length = (UINT32)s->eframes[i].length,
			.data = (BYTE*)s->eframes[i].data,
			.extra = NULL,
		};
		if (s->gfx->SurfaceCommand(s->gfx, &cmd) != CHANNEL_RC_OK)
		{
			wlog_error("session: SurfaceCommand failed");
			return -1;
		}
		total += s->eframes[i].length;
	}

	RDPGFX_END_FRAME_PDU end = { .frameId = fid };
	if (s->gfx->EndFrame(s->gfx, &end) != CHANNEL_RC_OK)
	{
		wlog_error("session: EndFrame failed");
		return -1;
	}
	if (fid % 60 == 0)
		wlog_info("session: %u frames sent, last ack %u (%d rects, %zu bytes)", fid, s->last_ack, n,
		          total);
	return 0;
}

/* Scheduler path: classify the changed rects into a mix of ClearCodec and AVC420
 * commands and send them in one frame. Returns 0 sent, 1 nothing to send, <0. */
static int tick_scheduled(wayrdp_session* s, const uint8_t* bgrx, int stride)
{
	/* Note: n may be 0 (no change) — the scheduler still runs so it can emit a
	 * one-shot "settle" keyframe right after motion stops. It returns 0 commands
	 * when there is genuinely nothing to send. */
	const int n = wayrdp_damage_compute(s->damage, bgrx, stride, s->rects, s->max_rects);

	int ncmd = 0;
	if (wayrdp_scheduler_frame(s->scheduler, bgrx, stride, s->rects, n, s->cmds, s->max_rects + 1,
	                           &ncmd) != 0)
	{
		wlog_error("session: scheduler frame failed");
		return -1;
	}
	if (ncmd == 0)
		return 1;

	const uint32_t        fid = ++s->frame_id;
	RDPGFX_START_FRAME_PDU start = { .frameId = fid, .timestamp = now_ms() };
	if (s->gfx->StartFrame(s->gfx, &start) != CHANNEL_RC_OK)
	{
		wlog_error("session: StartFrame failed");
		return -1;
	}

	size_t total = 0;
	int    navc = 0;
	for (int i = 0; i < ncmd; i++)
	{
		const wayrdp_sched_cmd* c = &s->cmds[i];
		RDPGFX_SURFACE_COMMAND  cmd = {
			 .surfaceId = s->surface_id,
			 .codecId = c->codec_id,
			 .format = PIXEL_FORMAT_BGRX32,
			 .left = (UINT32)c->rect.x,
			 .top = (UINT32)c->rect.y,
			 .right = (UINT32)(c->rect.x + c->rect.w),
			 .bottom = (UINT32)(c->rect.y + c->rect.h),
			 .width = (UINT32)c->rect.w,
			 .height = (UINT32)c->rect.h,
			 .length = (UINT32)c->length,
			 .data = (BYTE*)c->data,
			 .extra = c->extra,
		};
		if (s->gfx->SurfaceCommand(s->gfx, &cmd) != CHANNEL_RC_OK)
		{
			wlog_error("session: SurfaceCommand failed");
			return -1;
		}
		total += c->length;
		if (c->codec_id == RDPGFX_CODECID_AVC420)
			navc++;
	}

	RDPGFX_END_FRAME_PDU end = { .frameId = fid };
	if (s->gfx->EndFrame(s->gfx, &end) != CHANNEL_RC_OK)
	{
		wlog_error("session: EndFrame failed");
		return -1;
	}
	if (fid % 60 == 0)
		wlog_info("session: %u frames sent, last ack %u (%d cmds, %d avc, %zu bytes)", fid,
		          s->last_ack, ncmd, navc, total);
	return 0;
}

int wayrdp_session_tick(wayrdp_session* s)
{
	/* Flow control: keep at most WAYRDP_MAX_INFLIGHT unacknowledged frames. */
	if (s->frame_id - s->last_ack >= WAYRDP_MAX_INFLIGHT)
		return 1;

	const uint8_t* bgrx = NULL;
	int            stride = 0;
	int            rc = wayrdp_capture_grab(s->cap, &bgrx, &stride);
	if (rc != 0)
		return rc > 0 ? 1 : -1; /* >0: no new frame */

	if (s->scheduler)
		return tick_scheduled(s, bgrx, stride);
	if (s->damage)
		return tick_damage(s, bgrx, stride);

	wayrdp_encoded_frame frame;
	rc = wayrdp_encoder_frame(s->enc, bgrx, stride, &frame);
	if (rc != 0)
		return rc > 0 ? 1 : -1; /* >0: encoder produced no new data */

	const uint32_t fid = ++s->frame_id;

	RDPGFX_SURFACE_COMMAND cmd = {
		.surfaceId = s->surface_id,
		.codecId = frame.codec_id,
		.format = PIXEL_FORMAT_BGRX32,
		.left = 0,
		.top = 0,
		.right = (UINT32)s->width,
		.bottom = (UINT32)s->height,
		.width = (UINT32)s->width,
		.height = (UINT32)s->height,
		.length = (UINT32)frame.length,
		.data = (BYTE*)frame.data,
		.extra = frame.extra, /* &RDPGFX_AVC420_BITMAP_STREAM for AVC420 */
	};
	RDPGFX_START_FRAME_PDU start = { .frameId = fid, .timestamp = now_ms() };
	RDPGFX_END_FRAME_PDU   end = { .frameId = fid };

	UINT err = s->gfx->SurfaceFrameCommand(s->gfx, &cmd, &start, &end);
	if (err != CHANNEL_RC_OK)
	{
		wlog_error("session: SurfaceFrameCommand failed (0x%08X)", err);
		return -1;
	}
	if (fid % 60 == 0)
		wlog_info("session: %u frames sent, last ack %u (%u bytes/frame)", fid, s->last_ack,
		          (unsigned)frame.length);
	return 0;
}

void wayrdp_session_ack(wayrdp_session* s, uint32_t frame_id)
{
	if (frame_id > s->last_ack)
		s->last_ack = frame_id;
}

void wayrdp_session_stop(wayrdp_session* s)
{
	if (!s)
		return;
	wayrdp_damage_free(s->damage);
	free(s->rects);
	free(s->eframes);
	free(s->cmds);
	wayrdp_scheduler_close(s->scheduler);
	wayrdp_encoder_close(s->enc);
	free(s);
}
