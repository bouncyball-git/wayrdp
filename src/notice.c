#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/codec/color.h>

#include "log.h"
#include "notice.h"

/* A tiny built-in 8x8 uppercase font (custom, blocky but legible) so we can paint a
 * status message without pulling in a font library. Glyphs are 8 rows; bit 7 is the
 * leftmost column. Only the characters we render are defined; everything else (and
 * lowercase, after upcasing) falls back to blank. */
static const uint8_t FONT_AZ[26][8] = {
	{ 0x38, 0x44, 0x44, 0x7C, 0x44, 0x44, 0x44, 0x00 }, /* A */
	{ 0x78, 0x44, 0x44, 0x78, 0x44, 0x44, 0x78, 0x00 }, /* B */
	{ 0x38, 0x44, 0x40, 0x40, 0x40, 0x44, 0x38, 0x00 }, /* C */
	{ 0x70, 0x48, 0x44, 0x44, 0x44, 0x48, 0x70, 0x00 }, /* D */
	{ 0x7C, 0x40, 0x40, 0x78, 0x40, 0x40, 0x7C, 0x00 }, /* E */
	{ 0x7C, 0x40, 0x40, 0x78, 0x40, 0x40, 0x40, 0x00 }, /* F */
	{ 0x38, 0x44, 0x40, 0x5C, 0x44, 0x44, 0x38, 0x00 }, /* G */
	{ 0x44, 0x44, 0x44, 0x7C, 0x44, 0x44, 0x44, 0x00 }, /* H */
	{ 0x7C, 0x10, 0x10, 0x10, 0x10, 0x10, 0x7C, 0x00 }, /* I */
	{ 0x1C, 0x08, 0x08, 0x08, 0x48, 0x48, 0x30, 0x00 }, /* J */
	{ 0x48, 0x50, 0x60, 0x60, 0x50, 0x48, 0x44, 0x00 }, /* K */
	{ 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x7C, 0x00 }, /* L */
	{ 0x44, 0x6C, 0x54, 0x54, 0x44, 0x44, 0x44, 0x00 }, /* M */
	{ 0x44, 0x64, 0x54, 0x54, 0x4C, 0x44, 0x44, 0x00 }, /* N */
	{ 0x38, 0x44, 0x44, 0x44, 0x44, 0x44, 0x38, 0x00 }, /* O */
	{ 0x78, 0x44, 0x44, 0x78, 0x40, 0x40, 0x40, 0x00 }, /* P */
	{ 0x38, 0x44, 0x44, 0x44, 0x54, 0x48, 0x34, 0x00 }, /* Q */
	{ 0x78, 0x44, 0x44, 0x78, 0x50, 0x48, 0x44, 0x00 }, /* R */
	{ 0x38, 0x44, 0x40, 0x38, 0x04, 0x44, 0x38, 0x00 }, /* S */
	{ 0x7C, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x00 }, /* T */
	{ 0x44, 0x44, 0x44, 0x44, 0x44, 0x44, 0x38, 0x00 }, /* U */
	{ 0x44, 0x44, 0x44, 0x44, 0x44, 0x28, 0x10, 0x00 }, /* V */
	{ 0x44, 0x44, 0x44, 0x54, 0x54, 0x6C, 0x44, 0x00 }, /* W */
	{ 0x44, 0x28, 0x10, 0x10, 0x10, 0x28, 0x44, 0x00 }, /* X */
	{ 0x44, 0x28, 0x10, 0x10, 0x10, 0x10, 0x10, 0x00 }, /* Y */
	{ 0x7C, 0x08, 0x10, 0x10, 0x20, 0x20, 0x7C, 0x00 }, /* Z */
};

static const uint8_t GLYPH_QMARK[8] = { 0x38, 0x44, 0x08, 0x10, 0x10, 0x00, 0x10, 0x00 };
static const uint8_t GLYPH_DASH[8]  = { 0x00, 0x00, 0x00, 0x7C, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t GLYPH_DOT[8]   = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00 };
static const uint8_t GLYPH_BLANK[8] = { 0 };

static const uint8_t* glyph_for(char c)
{
	if (c >= 'a' && c <= 'z')
		c = (char)(c - 'a' + 'A');
	if (c >= 'A' && c <= 'Z')
		return FONT_AZ[c - 'A'];
	switch (c)
	{
		case '?': return GLYPH_QMARK;
		case '-': return GLYPH_DASH;
		case '.': return GLYPH_DOT;
		default: return GLYPH_BLANK; /* space and anything unknown */
	}
}

static uint32_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void fill_bg(uint8_t* buf, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
	for (int i = 0; i < w * h; i++)
	{
		buf[i * 4 + 0] = b;
		buf[i * 4 + 1] = g;
		buf[i * 4 + 2] = r;
		buf[i * 4 + 3] = 0;
	}
}

/* Draw one string at (x0,y0), each glyph scaled by `scale`, in colour (r,g,b). */
static void draw_text(uint8_t* buf, int w, int h, const char* s, int x0, int y0, int scale,
                      uint8_t r, uint8_t g, uint8_t b)
{
	for (int ci = 0; s[ci]; ci++)
	{
		const uint8_t* gl = glyph_for(s[ci]);
		const int      cx = x0 + ci * 8 * scale;
		for (int row = 0; row < 8; row++)
		{
			for (int col = 0; col < 8; col++)
			{
				if (!(gl[row] & (0x80 >> col)))
					continue;
				for (int dy = 0; dy < scale; dy++)
					for (int dx = 0; dx < scale; dx++)
					{
						int px = cx + col * scale + dx;
						int py = y0 + row * scale + dy;
						if (px < 0 || px >= w || py < 0 || py >= h)
							continue;
						uint8_t* p = buf + ((size_t)py * w + px) * 4;
						p[0] = b;
						p[1] = g;
						p[2] = r;
						p[3] = 0;
					}
			}
		}
	}
}

static int text_px(const char* s, int scale)
{
	return (int)strlen(s) * 8 * scale;
}

int wayrdp_notice_show(RdpgfxServerContext* gfx, uint16_t surface_id, int w, int h,
                       wayrdp_codec codec, wayrdp_h264_encoder h264_enc, int bitrate_kbps,
                       const char* line1, const char* line2)
{
	if (!gfx || w <= 0 || h <= 0 || !line1)
		return -1;

	const int stride = w * 4;
	uint8_t*  buf = calloc((size_t)stride * h, 1);
	if (!buf)
		return -1;

	/* Dark slate background so it reads as "connected, but no screen" rather than the
	 * black of a dead/no-signal link; light-grey text. */
	fill_bg(buf, w, h, 24, 28, 40);

	/* Scale the text to ~70% of the width based on the longer line, clamped. */
	size_t len1 = strlen(line1);
	size_t len2 = line2 ? strlen(line2) : 0;
	int    maxlen = (int)(len1 > len2 ? len1 : len2);
	if (maxlen < 1)
		maxlen = 1;
	int scale = (w * 7 / 10) / (maxlen * 8);
	if (scale < 2)
		scale = 2;
	if (scale > 16)
		scale = 16;

	const int line_h = 8 * scale;
	const int gap = line_h / 2;
	const int block_h = line2 ? (line_h * 2 + gap) : line_h;
	int       y = (h - block_h) / 2;
	if (y < 0)
		y = 0;

	draw_text(buf, w, h, line1, (w - text_px(line1, scale)) / 2, y, scale, 210, 214, 224);
	if (line2)
		draw_text(buf, w, h, line2, (w - text_px(line2, scale)) / 2, y + line_h + gap, scale, 150,
		          156, 170);

	/* Encode one full surface and ship it. A pipelined HW encoder (NVENC/VAAPI) may
	 * buffer the first inputs before emitting, so feed the same frame until it does. */
	wayrdp_encoder* enc = wayrdp_encoder_open(codec, w, h, bitrate_kbps, h264_enc);
	if (!enc)
	{
		wlog_error("notice: encoder open failed");
		free(buf);
		return -1;
	}

	wayrdp_encoded_frame frame;
	int                  rc = 1;
	for (int i = 0; i < 16 && rc > 0; i++)
		rc = wayrdp_encoder_frame(enc, buf, stride, NULL, 0, 1 /* full */, &frame);
	if (rc != 0)
	{
		wlog_error("notice: encode produced no frame");
		wayrdp_encoder_close(enc);
		free(buf);
		return -1;
	}

	static uint32_t s_fid;
	const uint32_t  fid = ++s_fid;
	RDPGFX_SURFACE_COMMAND cmd = {
		.surfaceId = surface_id,
		.codecId = frame.codec_id,
		.format = PIXEL_FORMAT_BGRX32,
		.left = 0,
		.top = 0,
		.right = (UINT32)w,
		.bottom = (UINT32)h,
		.width = (UINT32)w,
		.height = (UINT32)h,
		.length = (UINT32)frame.length,
		.data = (BYTE*)frame.data,
		.extra = frame.extra,
	};
	RDPGFX_START_FRAME_PDU start = { .frameId = fid, .timestamp = now_ms() };
	RDPGFX_END_FRAME_PDU   end = { .frameId = fid };

	UINT err = gfx->SurfaceFrameCommand(gfx, &cmd, &start, &end);
	wayrdp_encoder_close(enc);
	free(buf);
	if (err != CHANNEL_RC_OK)
	{
		wlog_error("notice: SurfaceFrameCommand failed (0x%08X)", err);
		return -1;
	}
	wlog_info("notice: sent '%s' to surface %u (%dx%d)", line1, surface_id, w, h);
	return 0;
}
