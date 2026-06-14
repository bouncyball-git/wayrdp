#include <stdlib.h>
#include <string.h>

#include "damage.h"

struct wayrdp_damage
{
	int      w, h, tile;
	int      tx, ty;     /* tile counts (ceil(w/tile), ceil(h/tile)) */
	int      own_stride; /* stride of the retained previous frame (w*4) */
	uint8_t* prev;       /* previous frame, compact w*4 stride */
	uint8_t* dirty;      /* tx*ty flags, recomputed each frame */
	int      first;      /* 1 until the first compute → forces a full paint */
};

static int idiv_ceil(int a, int b)
{
	return (a + b - 1) / b;
}

wayrdp_damage* wayrdp_damage_new(int w, int h, int tile)
{
	if (w <= 0 || h <= 0 || tile <= 0)
		return NULL;

	struct wayrdp_damage* d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->w = w;
	d->h = h;
	d->tile = tile;
	d->tx = idiv_ceil(w, tile);
	d->ty = idiv_ceil(h, tile);
	d->own_stride = w * 4;
	d->first = 1;
	d->prev = malloc((size_t)d->own_stride * (size_t)h);
	d->dirty = malloc((size_t)d->tx * (size_t)d->ty);
	if (!d->prev || !d->dirty)
	{
		wayrdp_damage_free(d);
		return NULL;
	}
	return d;
}

void wayrdp_damage_reset(wayrdp_damage* d)
{
	if (d)
		d->first = 1;
}

/* Compare a tile to prev and, if changed, copy it into prev. Returns 1 if dirty.
 * Row-by-row so it works for any input stride (capture may pad rows). */
static int tile_dirty_update(wayrdp_damage* d, const uint8_t* bgrx, int stride, int tx, int ty)
{
	const int x0 = tx * d->tile;
	const int y0 = ty * d->tile;
	const int tw = (x0 + d->tile <= d->w) ? d->tile : d->w - x0;
	const int th = (y0 + d->tile <= d->h) ? d->tile : d->h - y0;
	const size_t rowbytes = (size_t)tw * 4;

	int dirty = d->first;
	if (!dirty)
	{
		for (int r = 0; r < th; r++)
		{
			const uint8_t* a = bgrx + (size_t)(y0 + r) * stride + (size_t)x0 * 4;
			const uint8_t* b = d->prev + (size_t)(y0 + r) * d->own_stride + (size_t)x0 * 4;
			if (memcmp(a, b, rowbytes) != 0)
			{
				dirty = 1;
				break;
			}
		}
	}
	if (dirty)
	{
		for (int r = 0; r < th; r++)
		{
			uint8_t*       b = d->prev + (size_t)(y0 + r) * d->own_stride + (size_t)x0 * 4;
			const uint8_t* a = bgrx + (size_t)(y0 + r) * stride + (size_t)x0 * 4;
			memcpy(b, a, rowbytes);
		}
	}
	return dirty;
}

/* Pixel rect for tile-row ty spanning tile columns [tx0, tx1). */
static wayrdp_rect tilerun_rect(const wayrdp_damage* d, int ty, int tx0, int tx1)
{
	const int x0 = tx0 * d->tile;
	const int y0 = ty * d->tile;
	int       x1 = tx1 * d->tile;
	int       y1 = (ty + 1) * d->tile;
	if (x1 > d->w)
		x1 = d->w;
	if (y1 > d->h)
		y1 = d->h;
	return (wayrdp_rect){ .x = x0, .y = y0, .w = x1 - x0, .h = y1 - y0 };
}

int wayrdp_damage_compute(wayrdp_damage* d, const uint8_t* bgrx, int stride, wayrdp_rect* rects,
                          int max_rects)
{
	if (!d || !bgrx || max_rects <= 0)
		return 0;

	int any = 0;
	for (int ty = 0; ty < d->ty; ty++)
		for (int tx = 0; tx < d->tx; tx++)
		{
			const int dirty = tile_dirty_update(d, bgrx, stride, tx, ty);
			d->dirty[ty * d->tx + tx] = (uint8_t)dirty;
			any |= dirty;
		}
	d->first = 0;

	if (!any)
		return 0;

	/* Coalesce: merge horizontally-adjacent dirty tiles in each tile-row into one
	 * rectangle. Cheap, low over-send; vertical merge is a later refinement. */
	int count = 0;
	int overflow = 0;
	for (int ty = 0; ty < d->ty; ty++)
	{
		int tx = 0;
		while (tx < d->tx)
		{
			if (!d->dirty[ty * d->tx + tx])
			{
				tx++;
				continue;
			}
			const int run0 = tx;
			while (tx < d->tx && d->dirty[ty * d->tx + tx])
				tx++;
			if (count < max_rects)
				rects[count] = tilerun_rect(d, ty, run0, tx);
			else
				overflow = 1;
			count++;
		}
	}

	/* Too fragmented for the caller's budget: collapse to one bounding box over
	 * every dirty tile. Rare (needs a near-checkerboard of changes). */
	if (overflow)
	{
		int minx = d->w, miny = d->h, maxx = 0, maxy = 0;
		for (int ty = 0; ty < d->ty; ty++)
			for (int tx = 0; tx < d->tx; tx++)
			{
				if (!d->dirty[ty * d->tx + tx])
					continue;
				wayrdp_rect r = tilerun_rect(d, ty, tx, tx + 1);
				if (r.x < minx)
					minx = r.x;
				if (r.y < miny)
					miny = r.y;
				if (r.x + r.w > maxx)
					maxx = r.x + r.w;
				if (r.y + r.h > maxy)
					maxy = r.y + r.h;
			}
		rects[0] = (wayrdp_rect){ .x = minx, .y = miny, .w = maxx - minx, .h = maxy - miny };
		return 1;
	}

	return count;
}

void wayrdp_damage_free(wayrdp_damage* d)
{
	if (!d)
		return;
	free(d->prev);
	free(d->dirty);
	free(d);
}
