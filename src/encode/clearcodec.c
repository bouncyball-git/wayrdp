#include <stdlib.h>
#include <string.h>

#include "../log.h"
#include "clearcodec.h"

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
	uint8_t* out; /* growable output buffer, reused across frames */
	size_t   out_cap;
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

int wayrdp_clearcodec_frame(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                            const uint8_t** out, size_t* out_len)
{
	const int w = c->width;
	const int h = c->height;

	/* Worst case: header + one 4-byte segment per pixel. Pre-sized in open(),
	 * but guard in case the surface grew. */
	if (ensure_cap(c, CLEAR_HEADER_BYTES + (size_t)w * (size_t)h * 4) != 0)
		return -1;

	uint8_t* res = c->out + CLEAR_HEADER_BYTES; /* residual written after header */
	uint8_t* p = res;

	/* Run-length encode the whole frame as one row-major pixel stream. Runs span
	 * row boundaries: the decoder writes pixels linearly into a width*height
	 * buffer, so contiguous identical pixels across rows are a single run. */
	uint8_t cb = 0, cg = 0, cr = 0;
	uint32_t run = 0;
	int      have = 0;
	for (int y = 0; y < h; y++)
	{
		const uint8_t* row = bgrx + (size_t)y * (size_t)stride;
		for (int x = 0; x < w; x++)
		{
			const uint8_t* px = row + (size_t)x * 4;
			const uint8_t  b = px[0], g = px[1], r = px[2]; /* X/alpha ignored */
			if (have && b == cb && g == cg && r == cr)
			{
				run++;
			}
			else
			{
				if (have)
					p = emit_segment(p, cb, cg, cr, run);
				cb = b;
				cg = g;
				cr = r;
				run = 1;
				have = 1;
			}
		}
	}
	if (have)
		p = emit_segment(p, cb, cg, cr, run);

	const size_t residual_len = (size_t)(p - res);

	/* Backfill the fixed header in front of the residual. */
	c->out[0] = 0x00;   /* glyphFlags */
	c->out[1] = c->seq; /* seqNumber  */
	put_u32le(c->out + 2, (uint32_t)residual_len);
	put_u32le(c->out + 6, 0); /* bandsByteCount    */
	put_u32le(c->out + 10, 0); /* subcodecByteCount */

	c->seq = (uint8_t)((c->seq + 1) & 0xFF);

	*out = c->out;
	*out_len = CLEAR_HEADER_BYTES + residual_len;
	return 0;
}

void wayrdp_clearcodec_close(wayrdp_clearcodec* c)
{
	if (!c)
		return;
	free(c->out);
	free(c);
}
