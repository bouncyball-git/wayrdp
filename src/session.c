#include <stdlib.h>
#include <time.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/codec/color.h>

#include "encode/encoder.h"
#include "log.h"
#include "session.h"

/* Cap on frames sent but not yet acknowledged, so we don't outrun the client. */
#define WAYRDP_MAX_INFLIGHT 2

struct wayrdp_session
{
	wayrdp_capture*      cap; /* shared, not owned */
	RdpgfxServerContext* gfx; /* not owned */
	wayrdp_encoder*      enc; /* owned */
	uint16_t             surface_id;
	int                  width, height;
	uint32_t             frame_id;
	uint32_t             last_ack;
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

	/* No codec fallback here: gfx already CONFIRMED `codec` to the client (it
	 * probed the encoder at this size first), so silently switching codecs would
	 * make the client decode the wrong format. If the encoder fails now, fail the
	 * session cleanly rather than diverge. */
	wayrdp_encoder* enc =
	    wayrdp_encoder_open(codec, info.width, info.height, bitrate_kbps, h264_enc);
	if (!enc)
	{
		wlog_error("session: encoder open failed for the negotiated codec");
		return NULL;
	}

	struct wayrdp_session* s = calloc(1, sizeof(*s));
	if (!s)
	{
		wayrdp_encoder_close(enc);
		return NULL;
	}
	s->cap = cap;
	s->gfx = gfx;
	s->enc = enc;
	s->surface_id = surface_id;
	s->width = info.width;
	s->height = info.height;

	const char* codec_label = codec == WAYRDP_CODEC_AVC420     ? "AVC420 / H.264"
	                          : codec == WAYRDP_CODEC_CLEARCODEC ? "ClearCodec (lossless)"
	                                                             : "RemoteFX Progressive";
	wlog_info("session: streaming %dx%d (%s) to surface %u", info.width, info.height, codec_label,
	          surface_id);
	return s;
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
	wayrdp_encoder_close(s->enc);
	free(s);
}
