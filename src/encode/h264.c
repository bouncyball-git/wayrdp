#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <freerdp/codec/color.h>
#include <freerdp/codec/h264.h>

#include "../log.h"
#include "h264.h"

/* AVC420 via FreeRDP's H264_CONTEXT. The backend (VAAPI/NVENC/x264) is chosen by
 * libfreerdp at runtime, so the "multi-encoder fallback" is handled upstream. */
struct wayrdp_h264
{
	H264_CONTEXT*               ctx;
	int                         width, height;
	RDPGFX_AVC420_BITMAP_STREAM last; /* holds the metablock to free next time */
	bool                        have_last;
};

bool wayrdp_h264_available(int width, int height)
{
	if (width <= 0 || height <= 0)
		return false;
	H264_CONTEXT* ctx = h264_context_new(TRUE);
	if (!ctx)
		return false;
	bool ok = h264_context_reset(ctx, (UINT32)width, (UINT32)height);
	h264_context_free(ctx);
	return ok;
}

wayrdp_h264* wayrdp_h264_open(int width, int height, int bitrate_kbps)
{
	if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX)
		return NULL;

	H264_CONTEXT* ctx = h264_context_new(TRUE); /* TRUE = compressor */
	if (!ctx)
	{
		wlog_warn("h264: no H.264 encoder backend available — AVC420 disabled");
		return NULL;
	}
	if (!h264_context_reset(ctx, (UINT32)width, (UINT32)height))
	{
		wlog_error("h264: context_reset failed");
		h264_context_free(ctx);
		return NULL;
	}

	/* FreeRDP defaults to 1 Mbps VBR camera-video, which makes desktop text
	 * unreadable. Tune for screen content: a configurable (or resolution-scaled)
	 * bitrate at ~0.15 bits/pixel/frame, 30fps, screen-content usage profile. */
	const UINT32 fps = 30;
	const UINT32 bitrate = bitrate_kbps > 0
	                           ? (UINT32)bitrate_kbps * 1000U
	                           : (UINT32)((uint64_t)width * (uint64_t)height * fps * 3 / 20);
	h264_context_set_option(ctx, H264_CONTEXT_OPTION_USAGETYPE, H264_SCREEN_CONTENT_REAL_TIME);
	h264_context_set_option(ctx, H264_CONTEXT_OPTION_RATECONTROL, H264_RATECONTROL_VBR);
	h264_context_set_option(ctx, H264_CONTEXT_OPTION_BITRATE, bitrate);
	h264_context_set_option(ctx, H264_CONTEXT_OPTION_FRAMERATE, fps);
	h264_context_set_option(ctx, H264_CONTEXT_OPTION_QP, 22);
	wlog_info("h264: %dx%d, screen-content VBR %u kbps @ %ufps", width, height, bitrate / 1000, fps);

	struct wayrdp_h264* h = calloc(1, sizeof(*h));
	if (!h)
	{
		h264_context_free(ctx);
		return NULL;
	}
	h->ctx = ctx;
	h->width = width;
	h->height = height;
	return h;
}

int wayrdp_h264_frame(wayrdp_h264* h, const uint8_t* bgrx, int stride,
                      RDPGFX_AVC420_BITMAP_STREAM* out)
{
	/* The previous frame's metablock was handed to the GFX channel synchronously
	 * and is no longer needed; free it before producing the next one. */
	if (h->have_last)
	{
		free_h264_metablock(&h->last.meta);
		h->have_last = false;
	}
	memset(&h->last, 0, sizeof(h->last));

	RECTANGLE_16 rect = {
		.left = 0,
		.top = 0,
		.right = (UINT16)h->width,
		.bottom = (UINT16)h->height,
	};
	INT32 rc = avc420_compress(h->ctx, bgrx, PIXEL_FORMAT_BGRX32, (UINT32)stride, (UINT32)h->width,
	                           (UINT32)h->height, &rect, &h->last.data, &h->last.length,
	                           &h->last.meta);
	if (rc < 0)
		return -1;
	if (rc == 0)
		return 1; /* no new data */

	h->have_last = true;
	*out = h->last;
	return 0;
}

void wayrdp_h264_close(wayrdp_h264* h)
{
	if (!h)
		return;
	if (h->have_last)
		free_h264_metablock(&h->last.meta);
	if (h->ctx)
		h264_context_free(h->ctx);
	free(h);
}
