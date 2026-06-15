#include <stdlib.h>

#include <freerdp/codec/color.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/codec/region.h>

#include "../log.h"
#include "progressive.h"

/* RemoteFX Progressive via FreeRDP's progressive_compress, fed BGRX32 directly —
 * the production-tested RGB path (docs/PLAN.md §4). Ported from the Go
 * prototype's encode/rfx/rfx.go. */
struct wayrdp_progressive
{
	PROGRESSIVE_CONTEXT* ctx;
	int                  width, height;
};

wayrdp_progressive* wayrdp_progressive_open(int width, int height)
{
	if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX)
	{
		wlog_error("progressive: invalid size %dx%d", width, height);
		return NULL;
	}

	struct wayrdp_progressive* p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->ctx = progressive_context_new(TRUE); /* TRUE = compressor */
	if (!p->ctx)
	{
		wlog_error("progressive: progressive_context_new failed");
		free(p);
		return NULL;
	}
	p->width = width;
	p->height = height;
	return p;
}

int wayrdp_progressive_frame(wayrdp_progressive* p, const uint8_t* bgrx, int stride,
                             const wayrdp_rect* rects, int n, int full, const uint8_t** out,
                             size_t* out_len)
{
	REGION16 region;
	region16_init(&region);

	if (full || n <= 0 || !rects)
	{
		/* Whole-surface encode (forced repaint / no damage info). */
		RECTANGLE_16 rect = {
			.left = 0, .top = 0, .right = (UINT16)p->width, .bottom = (UINT16)p->height
		};
		if (!region16_union_rect(&region, &region, &rect))
		{
			region16_uninit(&region);
			return -1;
		}
	}
	else
	{
		/* Union the damaged rects (clamped to the surface) so progressive_compress
		 * only touches the tiles that actually changed — a mostly-static screen then
		 * costs a handful of tiles instead of the whole 2560x1440 surface. */
		for (int i = 0; i < n; i++)
		{
			int x = rects[i].x, y = rects[i].y, w = rects[i].w, h = rects[i].h;
			if (x < 0)
			{
				w += x;
				x = 0;
			}
			if (y < 0)
			{
				h += y;
				y = 0;
			}
			if (w > p->width - x)
				w = p->width - x;
			if (h > p->height - y)
				h = p->height - y;
			if (w <= 0 || h <= 0)
				continue;
			RECTANGLE_16 rect = {
				.left = (UINT16)x, .top = (UINT16)y, .right = (UINT16)(x + w),
				.bottom = (UINT16)(y + h)
			};
			if (!region16_union_rect(&region, &region, &rect))
			{
				region16_uninit(&region);
				return -1;
			}
		}
		if (region16_n_rects(&region) == 0)
		{
			region16_uninit(&region); /* nothing valid to send */
			return 1;
		}
	}

	BYTE*  dst = NULL;
	UINT32 dst_size = 0;
	int    rc = progressive_compress(p->ctx, bgrx, (UINT32)stride * (UINT32)p->height,
	                                 PIXEL_FORMAT_BGRX32, (UINT32)p->width, (UINT32)p->height,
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

void wayrdp_progressive_close(wayrdp_progressive* p)
{
	if (!p)
		return;
	if (p->ctx)
		progressive_context_free(p->ctx);
	free(p);
}
