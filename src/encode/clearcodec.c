#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__SSE2__)
#include <immintrin.h>
#endif

#include "../log.h"
#include "clearcodec.h"

/* Encode rects across at most this many worker threads, and only parallelise a
 * frame once it has at least this many rects (small frames aren't worth the
 * thread hand-off). */
#define CC_MAX_WORKERS    8
#define CC_PARALLEL_FLOOR 8

/* ClearCodec encoder, residual (BGR RLE) layer only. MS-RDPEGFX 2.2.4.1.
 *
 * Wire format we emit per frame (CLEARCODEC_BITMAP_STREAM):
 *   u8  glyphFlags         = 0 (no glyph cache, no cache reset)
 *   u8  seqNumber          = running counter, (seq+1) % 256 each frame
 *   u32 residualByteCount  (LE)
 *   u32 bandsByteCount     (LE) = 0
 *   u32 subcodecByteCount  (LE) = 0
 *   residual bytes         (covers every pixel, row-major)
 *
 * Residual segment (CLEARCODEC_RGB_RUN_SEGMENT): B, G, R, then run factors —
 *   run < 0xFF      : [b,g,r, run:u8]
 *   run < 0xFFFF    : [b,g,r, 0xFF, run:u16le]
 *   run >= 0xFFFF   : [b,g,r, 0xFF, 0xFFFF:u16le, run:u32le]
 * The decoder hard-requires the residual to cover exactly width*height pixels
 * (clear.c: pixelIndex != pixelCount is an error) and the seqNumber to match its
 * own running counter (clear.c:1133) — so we never skip or reorder frames. */

#define CLEAR_HEADER_BYTES 14 /* flags(1) + seq(1) + 3x u32 counts */

struct wayrdp_clearcodec
{
	int      width, height;
	uint8_t  seq;
	uint8_t* out; /* growable output buffer, reused across frames (single-rect path) */
	size_t   out_cap;
	int      workers; /* worker threads available for the rects path (>=1) */

	/* Per-rect output pool for the parallel rects path. Buffers are pre-grown
	 * single-threaded (so workers only write), and persist until the next call. */
	uint8_t** rb;     /* rb[i] = buffer for rect i */
	size_t*   rb_cap; /* rb_cap[i] = capacity of rb[i] */
	size_t*   rb_len; /* rb_len[i] = encoded length of rect i */
	int       rb_n;   /* number of allocated slots */
};

static int ensure_cap(wayrdp_clearcodec* c, size_t need)
{
	if (need <= c->out_cap)
		return 0;
	size_t cap = c->out_cap ? c->out_cap : 4096;
	while (cap < need)
		cap *= 2;
	uint8_t* p = realloc(c->out, cap);
	if (!p)
		return -1;
	c->out = p;
	c->out_cap = cap;
	return 0;
}

wayrdp_clearcodec* wayrdp_clearcodec_open(int width, int height)
{
	if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX)
	{
		wlog_error("clearcodec: invalid size %dx%d", width, height);
		return NULL;
	}
	struct wayrdp_clearcodec* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->width = width;
	c->height = height;
	c->seq = 0;
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	c->workers = ncpu > 1 ? (int)(ncpu - 1) : 1;
	if (c->workers > CC_MAX_WORKERS)
		c->workers = CC_MAX_WORKERS;
	/* Pre-size for the worst case (every pixel its own 4-byte segment) so the
	 * hot path never reallocates. */
	if (ensure_cap(c, CLEAR_HEADER_BYTES + (size_t)width * (size_t)height * 4) != 0)
	{
		free(c);
		return NULL;
	}
	return c;
}

/* Append one residual run segment at *p (caller guarantees >=10 bytes free). */
static uint8_t* emit_segment(uint8_t* p, uint8_t b, uint8_t g, uint8_t r, uint32_t run)
{
	*p++ = b;
	*p++ = g;
	*p++ = r;
	if (run < 0xFF)
	{
		*p++ = (uint8_t)run;
	}
	else if (run < 0xFFFF)
	{
		*p++ = 0xFF;
		*p++ = (uint8_t)(run & 0xFF);
		*p++ = (uint8_t)((run >> 8) & 0xFF);
	}
	else
	{
		*p++ = 0xFF;
		*p++ = 0xFF; /* factor2 == 0xFFFF -> read factor3 */
		*p++ = 0xFF;
		*p++ = (uint8_t)(run & 0xFF);
		*p++ = (uint8_t)((run >> 8) & 0xFF);
		*p++ = (uint8_t)((run >> 16) & 0xFF);
		*p++ = (uint8_t)((run >> 24) & 0xFF);
	}
	return p;
}

static void put_u32le(uint8_t* p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
	p[2] = (uint8_t)((v >> 16) & 0xFF);
	p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* Count leading BGRX pixels at `p` (up to `n`) whose B,G,R match `cur` (its X
 * byte is ignored). Hybrid: a cheap scalar test of the first pixel rejects a
 * broken run immediately (the common case in busy content, run length 1), so we
 * only pay the SIMD setup once a run is actually confirmed — then SSE2 extends it
 * 4 pixels per compare (the win on flat content). SSE2 is baseline on x86-64;
 * other arches (e.g. arm64) fall through to the scalar loop. */
static int scan_run_match(const uint8_t* p, int n, uint32_t cur)
{
	if (n <= 0 || p[0] != (uint8_t)cur || p[1] != (uint8_t)(cur >> 8) ||
	    p[2] != (uint8_t)(cur >> 16))
		return 0;

	int i = 1;
#if defined(__SSE2__)
	const __m128i vcur = _mm_set1_epi32((int)cur);
	for (; i + 4 <= n; i += 4)
	{
		const __m128i v = _mm_loadu_si128((const __m128i*)(p + (size_t)i * 4));
		unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcur));
		m |= 0x8888u; /* force the X-byte lane of each of the 4 pixels to "equal" */
		if (m != 0xFFFFu)
			return i + (int)(__builtin_ctz((~m) & 0xFFFFu) >> 2); /* first BGR mismatch */
	}
#endif
	for (; i < n; i++)
	{
		const uint8_t* px = p + (size_t)i * 4;
		if (px[0] != (uint8_t)cur || px[1] != (uint8_t)(cur >> 8) || px[2] != (uint8_t)(cur >> 16))
			break;
	}
	return i;
}

/* Stateless kernel: residual-encode the sub-rect [rx,ry,rw,rh) as one row-major
 * pixel stream and wrap it in a CLEARCODEC_BITMAP_STREAM written into `dst` (the
 * caller guarantees dst has room for header + rw*rh*4). The seqNumber byte is left
 * 0 — the caller stamps it in send order. Returns the encoded length. Runs span
 * rows *within the rect* — the decoder writes this command's residual into a fresh
 * rw×rh tile, so runs must not cross the rect's edges. */
static size_t cc_encode_into(uint8_t* dst, const uint8_t* bgrx, int stride, int rx, int ry, int rw,
                             int rh)
{
	uint8_t*  res = dst + CLEAR_HEADER_BYTES;
	uint8_t*  p = res;
	uint32_t  cur = 0;
	uint32_t  run = 0;
	int       have = 0;
	const int xend = rx + rw;
	for (int y = ry; y < ry + rh; y++)
	{
		const uint8_t* row = bgrx + (size_t)y * (size_t)stride;
		int            x = rx;
		while (x < xend)
		{
			if (!have)
			{
				memcpy(&cur, row + (size_t)x * 4, 4);
				run = 1;
				have = 1;
				x++;
				continue;
			}
			const int k = scan_run_match(row + (size_t)x * 4, xend - x, cur);
			run += (uint32_t)k;
			x += k;
			if (x < xend) /* run broken inside this rect row → emit it, start the next */
			{
				p = emit_segment(p, (uint8_t)cur, (uint8_t)(cur >> 8), (uint8_t)(cur >> 16), run);
				memcpy(&cur, row + (size_t)x * 4, 4);
				run = 1;
				x++;
			}
		}
	}
	if (have)
		p = emit_segment(p, (uint8_t)cur, (uint8_t)(cur >> 8), (uint8_t)(cur >> 16), run);

	const size_t residual_len = (size_t)(p - res);
	dst[0] = 0x00; /* glyphFlags */
	dst[1] = 0x00; /* seqNumber — stamped by the caller in send order */
	put_u32le(dst + 2, (uint32_t)residual_len);
	put_u32le(dst + 6, 0);  /* bandsByteCount    */
	put_u32le(dst + 10, 0); /* subcodecByteCount */
	return CLEAR_HEADER_BYTES + residual_len;
}

static int encode_rect(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride, int rx, int ry,
                       int rw, int rh, const uint8_t** out, size_t* out_len)
{
	if (rw <= 0 || rh <= 0)
		return -1;
	if (ensure_cap(c, CLEAR_HEADER_BYTES + (size_t)rw * (size_t)rh * 4) != 0)
		return -1;

	const size_t len = cc_encode_into(c->out, bgrx, stride, rx, ry, rw, rh);
	c->out[1] = c->seq;
	c->seq = (uint8_t)((c->seq + 1) & 0xFF);
	*out = c->out;
	*out_len = len;
	return 0;
}

int wayrdp_clearcodec_frame(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                            const uint8_t** out, size_t* out_len)
{
	return encode_rect(c, bgrx, stride, 0, 0, c->width, c->height, out, out_len);
}

int wayrdp_clearcodec_frame_rect(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride, int rx,
                                 int ry, int rw, int rh, const uint8_t** out, size_t* out_len)
{
	if (rx < 0 || ry < 0 || rx + rw > c->width || ry + rh > c->height)
		return -1;
	return encode_rect(c, bgrx, stride, rx, ry, rw, rh, out, out_len);
}

/* Worker over a contiguous slice of the rect list. Buffers are pre-grown by the
 * caller, so workers only read `bgrx` and write their own rb[i] — no shared
 * mutable state, no locking. */
struct cc_work
{
	wayrdp_clearcodec* c;
	const uint8_t*     bgrx;
	int                stride;
	const wayrdp_rect* rects;
	int                lo, hi;
};

static void cc_encode_slice(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                            const wayrdp_rect* rects, int lo, int hi)
{
	for (int i = lo; i < hi; i++)
		c->rb_len[i] =
		    cc_encode_into(c->rb[i], bgrx, stride, rects[i].x, rects[i].y, rects[i].w, rects[i].h);
}

static void* cc_worker(void* arg)
{
	struct cc_work* w = arg;
	cc_encode_slice(w->c, w->bgrx, w->stride, w->rects, w->lo, w->hi);
	return NULL;
}

/* Grow the per-rect pool to `n` slots and ensure rb[i] fits rect i's worst case. */
static int cc_pool_prepare(wayrdp_clearcodec* c, const wayrdp_rect* rects, int n)
{
	if (n > c->rb_n)
	{
		uint8_t** rb = realloc(c->rb, (size_t)n * sizeof(*rb));
		size_t*   cap = realloc(c->rb_cap, (size_t)n * sizeof(*cap));
		size_t*   len = realloc(c->rb_len, (size_t)n * sizeof(*len));
		if (!rb || !cap || !len)
		{
			free(rb);
			free(cap);
			free(len);
			return -1;
		}
		for (int i = c->rb_n; i < n; i++)
		{
			rb[i] = NULL;
			cap[i] = 0;
		}
		c->rb = rb;
		c->rb_cap = cap;
		c->rb_len = len;
		c->rb_n = n;
	}
	for (int i = 0; i < n; i++)
	{
		const size_t need =
		    CLEAR_HEADER_BYTES + (size_t)rects[i].w * (size_t)rects[i].h * 4;
		if (need > c->rb_cap[i])
		{
			uint8_t* p = realloc(c->rb[i], need);
			if (!p)
				return -1;
			c->rb[i] = p;
			c->rb_cap[i] = need;
		}
	}
	return 0;
}

int wayrdp_clearcodec_encode_rects(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                                   const wayrdp_rect* rects, int n, wayrdp_cc_out* out)
{
	if (n <= 0)
		return -1;
	for (int i = 0; i < n; i++)
		if (rects[i].w <= 0 || rects[i].h <= 0 || rects[i].x < 0 || rects[i].y < 0 ||
		    rects[i].x + rects[i].w > c->width || rects[i].y + rects[i].h > c->height)
			return -1;

	if (cc_pool_prepare(c, rects, n) != 0)
		return -1;

	/* Encode all rects. Small frames stay single-threaded; larger ones split the
	 * rect list across workers (buffers are pre-grown, so this needs no locking). */
	const int nthreads = (n >= CC_PARALLEL_FLOOR && c->workers > 1)
	                         ? (n < c->workers ? n : c->workers)
	                         : 1;
	if (nthreads <= 1)
	{
		cc_encode_slice(c, bgrx, stride, rects, 0, n);
	}
	else
	{
		pthread_t      tids[CC_MAX_WORKERS];
		struct cc_work work[CC_MAX_WORKERS];
		for (int t = 0; t < nthreads; t++)
			work[t] = (struct cc_work){ .c = c,
				                        .bgrx = bgrx,
				                        .stride = stride,
				                        .rects = rects,
				                        .lo = (int)((long)t * n / nthreads),
				                        .hi = (int)((long)(t + 1) * n / nthreads) };

		/* Spawn workers for slices 1..nthreads-1; the main thread runs slice 0. If
		 * a spawn fails, run that slice and the rest inline. */
		int spawned = 0;
		for (int t = 1; t < nthreads; t++)
		{
			if (pthread_create(&tids[spawned], NULL, cc_worker, &work[t]) != 0)
			{
				for (int u = t; u < nthreads; u++)
					cc_encode_slice(c, bgrx, stride, rects, work[u].lo, work[u].hi);
				break;
			}
			spawned++;
		}
		cc_encode_slice(c, bgrx, stride, rects, work[0].lo, work[0].hi);
		for (int t = 0; t < spawned; t++)
			pthread_join(tids[t], NULL);
	}

	/* Publish the outputs. seqNumber bytes are left 0; the caller stamps them in
	 * send order via wayrdp_clearcodec_seq_stamp (the scheduler stamps only the
	 * rects it actually sends as ClearCodec). */
	for (int i = 0; i < n; i++)
	{
		out[i].data = c->rb[i];
		out[i].length = c->rb_len[i];
	}
	return 0;
}

void wayrdp_clearcodec_seq_stamp(wayrdp_clearcodec* c, int idx)
{
	if (idx >= 0 && idx < c->rb_n && c->rb[idx])
	{
		c->rb[idx][1] = c->seq;
		c->seq = (uint8_t)((c->seq + 1) & 0xFF);
	}
}

int wayrdp_clearcodec_frame_rects(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                                  const wayrdp_rect* rects, int n, wayrdp_cc_out* out)
{
	const int rc = wayrdp_clearcodec_encode_rects(c, bgrx, stride, rects, n, out);
	if (rc != 0)
		return rc;
	for (int i = 0; i < n; i++)
		wayrdp_clearcodec_seq_stamp(c, i);
	return 0;
}

void wayrdp_clearcodec_close(wayrdp_clearcodec* c)
{
	if (!c)
		return;
	for (int i = 0; i < c->rb_n; i++)
		free(c->rb[i]);
	free(c->rb);
	free(c->rb_cap);
	free(c->rb_len);
	free(c->out);
	free(c);
}
