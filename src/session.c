#include <stdlib.h>
#include <time.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/codec/color.h>

#include <libswscale/swscale.h>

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

/* One streamed surface: the capture region it shows plus its own encoder. With a
 * whole-desktop grab there is one of these per monitor, so a monitor that didn't
 * change costs no encode and no bytes at all. */
struct wayrdp_out
{
	wayrdp_surface_region reg;
	wayrdp_encoder*       enc; /* owned; sized to reg.w x reg.h */
	/* Damage path (ClearCodec) scratch — rects != NULL iff that path is on. */
	wayrdp_rect*          rects;
	wayrdp_encoded_frame* eframes;
	int                   max_rects;
	/* Server-side downscale: when the client's viewport is smaller than the captured
	 * monitor, encode at the client's size instead of making it scroll. NULL = the
	 * region is streamed 1:1 (the zero-copy path). */
	struct SwsContext*    sws;
	uint8_t*              scaled; /* tw*th BGRx, tight stride */
};

struct wayrdp_session
{
	wayrdp_capture*      cap; /* shared, not owned */
	RdpgfxServerContext* gfx; /* not owned */
	struct wayrdp_out    out[WAYRDP_MAX_SURFACES];
	int                  n_out;
	int                  width, height; /* full capture size */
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
	/* Client-requested refresh regions (RefreshRect), to repaint on the next frame
	 * in addition to compositor damage — e.g. a re-expose, or a keepalive probe. */
	wayrdp_rect          refresh[WAYRDP_MAX_DAMAGE_RECTS];
	int                  refresh_n;
};

static uint32_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void out_close(struct wayrdp_out* o)
{
	if (o->sws)
		sws_freeContext(o->sws);
	o->sws = NULL;
	free(o->scaled);
	o->scaled = NULL;
	free(o->rects);
	free(o->eframes);
	o->rects = NULL;
	o->eframes = NULL;
	wayrdp_encoder_close(o->enc);
	o->enc = NULL;
}

wayrdp_session* wayrdp_session_start(wayrdp_capture* cap, RdpgfxServerContext* gfx,
                                     const wayrdp_surface_region* regions, int n_regions,
                                     wayrdp_codec codec, int bitrate_kbps,
                                     wayrdp_h264_encoder h264_enc)
{
	if (!regions || n_regions < 1 || n_regions > WAYRDP_MAX_SURFACES)
		return NULL;

	wayrdp_capture_info info;
	wayrdp_capture_info_get(cap, &info);

	struct wayrdp_session* s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->cap = cap;
	s->gfx = gfx;
	s->width = info.width;
	s->height = info.height;
	s->start_ms = now_ms();
	s->n_out = n_regions;

	for (int i = 0; i < n_regions; i++)
	{
		struct wayrdp_out* o = &s->out[i];
		o->reg = regions[i];

		/* gfx already CONFIRMED `codec`, so failing to open it would diverge from what
		 * the client expects — fail the session cleanly instead. */
		if (o->reg.tw <= 0 || o->reg.th <= 0) /* caller left it unset — stream 1:1 */
		{
			o->reg.tw = o->reg.w;
			o->reg.th = o->reg.h;
		}
		if (o->reg.tw != o->reg.w || o->reg.th != o->reg.h)
		{
			o->sws = sws_getContext(o->reg.w, o->reg.h, AV_PIX_FMT_BGR0, o->reg.tw, o->reg.th,
			                        AV_PIX_FMT_BGR0, SWS_BILINEAR, NULL, NULL, NULL);
			o->scaled = o->sws ? malloc((size_t)o->reg.tw * o->reg.th * 4) : NULL;
			if (!o->sws || !o->scaled)
			{
				wlog_error("session: scaler %dx%d -> %dx%d failed", o->reg.w, o->reg.h, o->reg.tw,
				           o->reg.th);
				for (int j = 0; j <= i; j++)
					out_close(&s->out[j]);
				free(s);
				return NULL;
			}
			wlog_info("session: surface %u scaling %dx%d -> %dx%d (fits the client viewport)",
			          o->reg.surface_id, o->reg.w, o->reg.h, o->reg.tw, o->reg.th);
		}

		o->enc = wayrdp_encoder_open(codec, o->reg.tw, o->reg.th, bitrate_kbps, h264_enc);
		if (!o->enc)
		{
			wlog_error("session: encoder open failed for the negotiated codec (%dx%d)", o->reg.tw,
			           o->reg.th);
			for (int j = 0; j <= i; j++)
				out_close(&s->out[j]);
			free(s);
			return NULL;
		}

		/* ClearCodec streams only the rects the compositor reports as changed (the
		 * experimental damage path). Allocation failure is non-fatal — full frames. */
		if (wayrdp_encoder_supports_damage(o->enc))
		{
			o->rects = malloc(sizeof(wayrdp_rect) * WAYRDP_MAX_DAMAGE_RECTS);
			o->eframes = malloc(sizeof(wayrdp_encoded_frame) * WAYRDP_MAX_DAMAGE_RECTS);
			if (o->rects && o->eframes)
				o->max_rects = WAYRDP_MAX_DAMAGE_RECTS;
			else
			{
				free(o->rects);
				free(o->eframes);
				o->rects = NULL;
				o->eframes = NULL;
				wlog_warn("session: damage scratch alloc failed — streaming full frames");
			}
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
	if (n_regions == 1)
		wlog_info("session: streaming %dx%d (%s%s) to surface %u", s->out[0].reg.tw,
		          s->out[0].reg.th, codec_label, s->out[0].rects ? ", damage-tracked" : "",
		          s->out[0].reg.surface_id);
	else
		wlog_info("session: streaming %dx%d (%s) as %d per-monitor surfaces — idle monitors are "
		          "not encoded",
		          info.width, info.height, codec_label, n_regions);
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

/* Clip desktop-space damage to an output's region and translate to output-local
 * coordinates. Returns the number of rects written. */
static int local_damage(const wayrdp_surface_region* r, const wayrdp_rect* in, int n,
                        wayrdp_rect* out, int max)
{
	int k = 0;
	for (int i = 0; i < n && k < max; i++)
	{
		const int x0 = in[i].x > r->x ? in[i].x : r->x;
		const int y0 = in[i].y > r->y ? in[i].y : r->y;
		const int ix1 = in[i].x + in[i].w, iy1 = in[i].y + in[i].h;
		const int rx1 = r->x + r->w, ry1 = r->y + r->h;
		const int x1 = ix1 < rx1 ? ix1 : rx1;
		const int y1 = iy1 < ry1 ? iy1 : ry1;
		if (x1 <= x0 || y1 <= y0)
			continue; /* damage doesn't touch this monitor */
		out[k++] = (wayrdp_rect){ .x = x0 - r->x, .y = y0 - r->y, .w = x1 - x0, .h = y1 - y0 };
	}
	return k;
}

/* Top-left of this output's region inside the capture buffer. No copy: the encoder
 * reads reg.h rows of reg.w pixels using the full-desktop stride. */
static const uint8_t* slice(const uint8_t* bgrx, int stride, const wayrdp_surface_region* r)
{
	return bgrx + (size_t)r->y * (size_t)stride + (size_t)r->x * 4;
}

/* The pixels to encode for this output: a zero-copy slice of the capture, or a
 * downscaled copy when the client's viewport is smaller than the monitor. */
static const uint8_t* out_pixels(struct wayrdp_out* o, const uint8_t* bgrx, int stride,
                                 int* out_stride)
{
	const uint8_t* src = slice(bgrx, stride, &o->reg);
	if (!o->sws)
	{
		*out_stride = stride;
		return src;
	}
	const uint8_t* sp[4] = { src, NULL, NULL, NULL };
	int            ss[4] = { stride, 0, 0, 0 };
	uint8_t*       dp[4] = { o->scaled, NULL, NULL, NULL };
	int            ds[4] = { o->reg.tw * 4, 0, 0, 0 };
	sws_scale(o->sws, sp, ss, 0, o->reg.h, dp, ds);
	*out_stride = o->reg.tw * 4;
	return o->scaled;
}

/* Map damage from source pixels into encoded pixels, rounding outward so a scaled
 * rect never leaves a stale fringe. No-op when not scaling. */
static void scale_rects(const struct wayrdp_out* o, wayrdp_rect* r, int n)
{
	if (!o->sws)
		return;
	for (int i = 0; i < n; i++)
	{
		const int x0 = r[i].x * o->reg.tw / o->reg.w;
		const int y0 = r[i].y * o->reg.th / o->reg.h;
		int       x1 = (r[i].x + r[i].w) * o->reg.tw / o->reg.w + 1;
		int       y1 = (r[i].y + r[i].h) * o->reg.th / o->reg.h + 1;
		if (x1 > o->reg.tw)
			x1 = o->reg.tw;
		if (y1 > o->reg.th)
			y1 = o->reg.th;
		r[i] = (wayrdp_rect){ .x = x0, .y = y0, .w = x1 - x0, .h = y1 - y0 };
	}
}

/* Damage path (ClearCodec): send only the changed rects, each as its own
 * SurfaceCommand. Emits no frame markers — the caller brackets the whole tick.
 * Returns the number of commands sent, or <0 on error. */
static int send_damage(wayrdp_session* s, struct wayrdp_out* o, const uint8_t* bgrx, int stride,
                       const wayrdp_rect* dmg, int n, int full)
{
	if (full || n <= 0)
	{
		o->rects[0] = (wayrdp_rect){ .x = 0, .y = 0, .w = o->reg.tw, .h = o->reg.th };
		n = 1;
	}
	else
	{
		for (int i = 0; i < n; i++)
			o->rects[i] = dmg[i];
		scale_rects(o, o->rects, n); /* source pixels -> encoded pixels */
	}

	int            enc_stride = 0;
	const uint8_t* px = out_pixels(o, bgrx, stride, &enc_stride);
	if (wayrdp_encoder_frame_rects(o->enc, px, enc_stride, o->rects, n, o->eframes) != 0)
	{
		wlog_error("session: rect batch encode failed");
		return -1;
	}

	for (int i = 0; i < n; i++)
	{
		const wayrdp_rect      r = o->rects[i];
		RDPGFX_SURFACE_COMMAND cmd = {
			.surfaceId = o->reg.surface_id,
			.codecId = o->eframes[i].codec_id,
			.format = PIXEL_FORMAT_BGRX32,
			.left = (UINT32)r.x,
			.top = (UINT32)r.y,
			.right = (UINT32)(r.x + r.w),
			.bottom = (UINT32)(r.y + r.h),
			.width = (UINT32)r.w,
			.height = (UINT32)r.h,
			.length = (UINT32)o->eframes[i].length,
			.data = (BYTE*)o->eframes[i].data,
			.extra = NULL,
		};
		if (s->gfx->SurfaceCommand(s->gfx, &cmd) != CHANNEL_RC_OK)
		{
			wlog_error("session: SurfaceCommand failed");
			return -1;
		}
	}
	return n;
}

/* Full-surface path (AVC420 / Progressive): encode this output's whole region and
 * send it as one SurfaceCommand. Progressive still compresses only the changed tiles
 * via `dmg`. Emits no frame markers. Returns 1 sent, 0 nothing (encoder buffering),
 * <0 on error. */
static int send_full(wayrdp_session* s, struct wayrdp_out* o, const uint8_t* bgrx, int stride,
                     const wayrdp_rect* dmg, int n, int full)
{
	/* Progressive uses the damage hints, so they must be in encoded coordinates. */
	wayrdp_rect sdmg[WAYRDP_MAX_DAMAGE_RECTS];
	if (o->sws && n > 0)
	{
		for (int i = 0; i < n && i < WAYRDP_MAX_DAMAGE_RECTS; i++)
			sdmg[i] = dmg[i];
		if (n > WAYRDP_MAX_DAMAGE_RECTS)
			n = WAYRDP_MAX_DAMAGE_RECTS;
		scale_rects(o, sdmg, n);
		dmg = sdmg;
	}

	int                  enc_stride = 0;
	const uint8_t*       px = out_pixels(o, bgrx, stride, &enc_stride);
	wayrdp_encoded_frame frame;
	int                  rc = wayrdp_encoder_frame(o->enc, px, enc_stride, dmg, n, full, &frame);
	if (rc != 0)
		return rc > 0 ? 0 : -1; /* >0: encoder produced no new data (pipeline warmup) */

	RDPGFX_SURFACE_COMMAND cmd = {
		.surfaceId = o->reg.surface_id,
		.codecId = frame.codec_id,
		.format = PIXEL_FORMAT_BGRX32,
		.left = 0,
		.top = 0,
		.right = (UINT32)o->reg.tw,
		.bottom = (UINT32)o->reg.th,
		.width = (UINT32)o->reg.tw,
		.height = (UINT32)o->reg.th,
		.length = (UINT32)frame.length,
		.data = (BYTE*)frame.data,
		.extra = frame.extra, /* &RDPGFX_AVC420_BITMAP_STREAM for AVC420 */
	};
	if (s->gfx->SurfaceCommand(s->gfx, &cmd) != CHANNEL_RC_OK)
	{
		wlog_error("session: SurfaceCommand failed");
		return -1;
	}
	return 1;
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

	wayrdp_rect dmg[WAYRDP_MAX_DAMAGE_RECTS];
	int         full = 0;
	int         ndmg = collect_damage(s, dmg, WAYRDP_MAX_DAMAGE_RECTS, &full);

	/* Work out which outputs actually changed before opening a frame, so an idle
	 * monitor costs nothing and a wholly idle tick sends no frame at all. */
	wayrdp_rect ldmg[WAYRDP_MAX_SURFACES][WAYRDP_MAX_DAMAGE_RECTS];
	int         ln[WAYRDP_MAX_SURFACES] = { 0 };
	int         work = 0;
	for (int i = 0; i < s->n_out; i++)
	{
		/* A single surface covers the whole capture, so this is an identity clip; with
		 * one surface per monitor it drops the monitors the damage doesn't touch. */
		ln[i] = local_damage(&s->out[i].reg, dmg, ndmg, ldmg[i], WAYRDP_MAX_DAMAGE_RECTS);
		if (full || ln[i] > 0)
			work++;
	}
	if (!work)
		return 1; /* nothing changed on any monitor — silent, this is the common tick */

	const uint32_t         fid = ++s->frame_id;
	RDPGFX_START_FRAME_PDU start = { .frameId = fid, .timestamp = now_ms() };
	if (s->gfx->StartFrame(s->gfx, &start) != CHANNEL_RC_OK)
	{
		wlog_error("session: StartFrame failed");
		return -1;
	}

	int sent = 0;
	for (int i = 0; i < s->n_out; i++)
	{
		struct wayrdp_out* o = &s->out[i];
		if (!full && ln[i] <= 0)
			continue; /* this monitor is idle — no encode, no bytes */
		int n = o->rects ? send_damage(s, o, bgrx, stride, ldmg[i], ln[i], full)
		                 : send_full(s, o, bgrx, stride, ldmg[i], ln[i], full);
		if (n < 0)
			return -1;
		/* One line per encoded surface: damage in, commands out. A surface that
		 * reports 0 commands means the encoder swallowed the frame (pipeline latency)
		 * — that is what a "client is one frame behind" bug looks like from here. */
		wlog_debug("session: frame %u surface %u: %d rect(s)%s -> %d command(s)", fid,
		           o->reg.surface_id, ln[i], full ? " (full)" : "", n);
		sent += n;
	}

	RDPGFX_END_FRAME_PDU end = { .frameId = fid };
	if (s->gfx->EndFrame(s->gfx, &end) != CHANNEL_RC_OK)
	{
		wlog_error("session: EndFrame failed");
		return -1;
	}

	if (sent == 0)
		return 1; /* encoders still buffering (AVC warmup) — frame carried nothing */

	if (fid % 60 == 0)
		wlog_info("session: %u frames sent, last ack %u (%d surface commands)", fid, s->last_ack,
		          sent);
	if (s->need_initial)
	{
		s->need_initial = 0; /* a frame went out — stop forcing */
		wlog_info("session: initial full frame delivered (%u ms after session start)",
		          now_ms() - s->start_ms);
	}
	return 0;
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
	for (int i = 0; i < s->n_out; i++)
		out_close(&s->out[i]);
	free(s);
}
