#include <stdlib.h>
#include <time.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/codec/color.h>

#include "encode/damage.h"
#include "encode/encoder.h"
#include "log.h"
#include "session.h"

/* Cap on frames sent but not yet acknowledged, so we don't outrun the client. */
#define WAYRDP_MAX_INFLIGHT 2

/* If the inflight gate stays blocked this long, assume the client isn't acking and
 * stop gating (a freeze is worse than briefly outrunning a non-acking client). */
#define WAYRDP_ACK_TIMEOUT_MS 500

/* Max changed rectangles sent per frame (matches the capture's damage cap). */
#define WAYRDP_MAX_DAMAGE_RECTS 96

struct wayrdp_session
{
	wayrdp_capture*      cap; /* shared, not owned */
	RdpgfxServerContext* gfx; /* not owned */
	wayrdp_encoder*      enc; /* owned */
	uint16_t             surface_id;
	int                  width, height;
	uint32_t             frame_id;
	uint32_t             last_ack;
	uint32_t             start_ms;       /* session_start wall time, for first-paint latency */
	uint32_t             stall_since_ms; /* when the inflight gate first blocked (0 = not) */
	int                  ack_suspended;  /* client won't ack (SUSPEND PDU or timeout) → no gate */
	/* Until the first frame is actually transmitted, keep forcing the capture to
	 * deliver a full-surface frame every tick. A pipelined encoder (NVENC) buffers
	 * several inputs before emitting its first packet, so a single forced frame onto
	 * an idle screen would get stuck inside the encoder — we must keep feeding it. */
	int                  need_initial;
	/* Damage path (ClearCodec): we send only the rects the compositor reports as
	 * changed (from the capture's VideoDamage). rects != NULL iff this path is on. */
	wayrdp_rect*          rects;   /* owned scratch for damage rects */
	wayrdp_encoded_frame* eframes; /* owned scratch for per-rect encoded output */
	int                   max_rects;
	/* Client-requested refresh regions (RefreshRect), to repaint on the next frame
	 * in addition to compositor damage — e.g. a re-expose, or a keepalive probe. */
	wayrdp_rect           refresh[WAYRDP_MAX_DAMAGE_RECTS];
	int                   refresh_n;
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
	s->start_ms = now_ms();

	/* gfx already CONFIRMED `codec`, so failing to open it would diverge from what
	 * the client expects — fail the session cleanly instead. */
	s->enc = wayrdp_encoder_open(codec, info.width, info.height, bitrate_kbps, h264_enc);
	if (!s->enc)
	{
		wlog_error("session: encoder open failed for the negotiated codec");
		free(s);
		return NULL;
	}

	/* ClearCodec streams only the rects the compositor reports as changed (the
	 * experimental damage path). Allocation failure is non-fatal — full frames. */
	if (wayrdp_encoder_supports_damage(s->enc))
	{
		s->rects = malloc(sizeof(wayrdp_rect) * WAYRDP_MAX_DAMAGE_RECTS);
		s->eframes = malloc(sizeof(wayrdp_encoded_frame) * WAYRDP_MAX_DAMAGE_RECTS);
		if (s->rects && s->eframes)
			s->max_rects = WAYRDP_MAX_DAMAGE_RECTS;
		else
		{
			free(s->rects);
			free(s->eframes);
			s->rects = NULL;
			s->eframes = NULL;
			wlog_warn("session: damage scratch alloc failed — streaming full frames");
		}
	}

	/* The capture only emits frames on compositor damage, so a client connecting
	 * onto an idle desktop would otherwise see nothing until something moves. Latch
	 * "need_initial" so each tick forces a full-surface frame until one is actually
	 * sent (a pipelined encoder may swallow the first few). */
	s->need_initial = 1;

	const char* codec_label = codec == WAYRDP_CODEC_AVC420       ? "AVC420 / H.264"
	                          : codec == WAYRDP_CODEC_CLEARCODEC ? "ClearCodec (lossless)"
	                                                             : "RemoteFX Progressive";
	wlog_info("session: streaming %dx%d (%s%s) to surface %u", info.width, info.height, codec_label,
	          s->rects ? ", damage-tracked" : "", surface_id);
	return s;
}

/* This grab's damage = compositor VideoDamage plus any pending client RefreshRect
 * regions (consumed). On a full repaint the client rects are subsumed. */
static int collect_damage(wayrdp_session* s, wayrdp_rect* out, int max, int* full)
{
	int n = wayrdp_capture_damage(s->cap, out, max, full);
	if (!*full)
	{
		for (int i = 0; i < s->refresh_n && n < max; i++)
			out[n++] = s->refresh[i];
	}
	s->refresh_n = 0;
	return n;
}

/* Damage path: send only the rects the compositor reported as changed (from the
 * capture's VideoDamage — no diffing here), each as its own ClearCodec
 * SurfaceCommand batched in one StartFrame/EndFrame. Returns 0 sent, <0 on error. */
static int tick_damage(wayrdp_session* s, const uint8_t* bgrx, int stride)
{
	int full = 0;
	int n = collect_damage(s, s->rects, s->max_rects, &full);
	if (full || n <= 0)
	{
		/* Whole-surface repaint (first frame / no damage meta / too fragmented). */
		s->rects[0] = (wayrdp_rect){ .x = 0, .y = 0, .w = s->width, .h = s->height };
		n = 1;
	}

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

/* Full-frame path (AVC420 / Progressive): encode the whole surface and send it as
 * one SurfaceFrameCommand. Returns 0 sent, 1 no frame this tick (encoder still
 * buffering), <0 on error. */
static int tick_full(wayrdp_session* s, const uint8_t* bgrx, int stride)
{
	/* Pass the compositor's damage (plus any client RefreshRect regions) to the
	 * encoder. Progressive compresses only the changed tiles (one stream, still one
	 * full-surface SurfaceCommand); AVC420 ignores it. A forced repaint arrives as
	 * full=1 (see grab) → whole surface. */
	wayrdp_rect dmg[WAYRDP_MAX_DAMAGE_RECTS];
	int         full = 0;
	int         n = collect_damage(s, dmg, WAYRDP_MAX_DAMAGE_RECTS, &full);

	wayrdp_encoded_frame frame;
	int                  rc = wayrdp_encoder_frame(s->enc, bgrx, stride, dmg, n, full, &frame);
	if (rc != 0)
		return rc > 0 ? 1 : -1; /* >0: encoder produced no new data (pipeline warmup) */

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

int wayrdp_session_tick(wayrdp_session* s)
{
	/* Flow control: keep at most WAYRDP_MAX_INFLIGHT unacknowledged frames — unless the
	 * client has stopped acking. MS mobile clients suspend frame-acks (handled in the
	 * ack callback); some just never ack at all, so as a safety net we also disable the
	 * gate if it stays blocked past WAYRDP_ACK_TIMEOUT_MS. Either way the screen must
	 * never freeze waiting on an ack that isn't coming. */
	if (!s->ack_suspended && s->frame_id - s->last_ack >= WAYRDP_MAX_INFLIGHT)
	{
		const uint32_t now = now_ms();
		if (s->stall_since_ms == 0)
			s->stall_since_ms = now;
		if (now - s->stall_since_ms >= WAYRDP_ACK_TIMEOUT_MS)
		{
			wlog_warn("session: GFX frame-acks stalled %ums (frame_id=%u last_ack=%u) — "
			          "disabling ack flow control",
			          now - s->stall_since_ms, s->frame_id, s->last_ack);
			s->ack_suspended = 1; /* latched for the rest of the session */
		}
		else
			return 1;
	}
	else
		s->stall_since_ms = 0;

	/* Until the initial paint is delivered, force a full-surface frame every tick so
	 * we keep feeding a pipelined encoder until it emits — and so a client landing on
	 * an idle desktop gets the current screen rather than a blank one. */
	if (s->need_initial)
		wayrdp_capture_request_full(s->cap);

	const uint8_t* bgrx = NULL;
	int            stride = 0;
	int            rc = wayrdp_capture_grab(s->cap, &bgrx, &stride);
	if (rc != 0)
		return rc > 0 ? 1 : -1; /* >0: no new frame */

	rc = s->rects ? tick_damage(s, bgrx, stride) : tick_full(s, bgrx, stride);
	if (rc == 0 && s->need_initial)
	{
		s->need_initial = 0; /* a frame went out — stop forcing */
		wlog_info("session: initial full frame delivered (%u ms after session start)",
		          now_ms() - s->start_ms);
	}
	return rc;
}

void wayrdp_session_ack(wayrdp_session* s, uint32_t frame_id)
{
	if (frame_id > s->last_ack)
		s->last_ack = frame_id;
}

void wayrdp_session_suspend_acks(wayrdp_session* s)
{
	if (!s->ack_suspended)
	{
		s->ack_suspended = 1;
		wlog_info("session: client suspended GFX frame-acks — ack flow control disabled");
	}
}

void wayrdp_session_request_full(wayrdp_session* s)
{
	s->need_initial = 1; /* next tick forces a full-surface frame (see tick logic) */
}

void wayrdp_session_request_rects(wayrdp_session* s, const wayrdp_rect* rects, int n)
{
	if (!s || !rects || n <= 0)
		return;
	/* Queue the requested regions and make the capture re-hand us the current frame
	 * even if nothing changed, so the next tick can repaint just those tiles (a
	 * client RefreshRect on a static screen). Accumulate up to the rect cap. */
	for (int i = 0; i < n && s->refresh_n < WAYRDP_MAX_DAMAGE_RECTS; i++)
	{
		const wayrdp_rect r = rects[i];
		if (r.w <= 0 || r.h <= 0)
			continue;
		s->refresh[s->refresh_n++] = r;
	}
	if (s->refresh_n > 0)
		wayrdp_capture_redeliver(s->cap);
}

void wayrdp_session_stop(wayrdp_session* s)
{
	if (!s)
		return;
	free(s->rects);
	free(s->eframes);
	wayrdp_encoder_close(s->enc);
	free(s);
}
