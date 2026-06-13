#include <stdlib.h>

#include <freerdp/codec/color.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/codec/region.h>

#include "../log.h"
#include "encoder.h"

/* RemoteFX Progressive encoder (RDPGFX codec 0x0009) via FreeRDP's
 * progressive_compress, fed BGRX32 directly — the production-tested RGB path
 * (see docs/PLAN.md §4). Ported from the Go prototype's encode/rfx/rfx.go. */
struct wayrdp_encoder
{
	PROGRESSIVE_CONTEXT* ctx;
	int                  width, height;
};

wayrdp_encoder* wayrdp_encoder_open(int width, int height)
{
	if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX)
	{
		wlog_error("encoder: invalid size %dx%d", width, height);
		return NULL;
	}

	struct wayrdp_encoder* e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	e->ctx = progressive_context_new(TRUE); /* TRUE = compressor */
	if (!e->ctx)
	{
		wlog_error("encoder: progressive_context_new failed");
		free(e);
		return NULL;
	}
	e->width = width;
	e->height = height;
	return e;
}

int wayrdp_encoder_frame(wayrdp_encoder* e, const uint8_t* bgrx, int stride, const uint8_t** out,
                         size_t* out_len)
{
	REGION16     region;
	RECTANGLE_16 rect = {
		.left = 0,
		.top = 0,
		.right = (UINT16)e->width,
		.bottom = (UINT16)e->height,
	};
	region16_init(&region);
	if (!region16_union_rect(&region, &region, &rect))
	{
		region16_uninit(&region);
		return -1;
	}

	BYTE*  dst = NULL;
	UINT32 dst_size = 0;
	int    rc = progressive_compress(e->ctx, bgrx, (UINT32)stride * (UINT32)e->height,
	                                 PIXEL_FORMAT_BGRX32, (UINT32)e->width, (UINT32)e->height,
	                                 (UINT32)stride, &region, &dst, &dst_size);
	region16_uninit(&region);

	if (rc < 0)
		return -1;
	if (rc == 0)
		return 1; /* no new data */

	*out = dst; /* owned by the progressive context, valid until next compress */
	*out_len = dst_size;
	return 0;
}

void wayrdp_encoder_close(wayrdp_encoder* e)
{
	if (!e)
		return;
	if (e->ctx)
		progressive_context_free(e->ctx);
	free(e);
}
