#include <stdlib.h>
#include <string.h>

#include "clearcodec.h"
#include "encoder.h"
#include "h264.h"
#include "progressive.h"

wayrdp_h264_encoder wayrdp_h264_encoder_from_string(const char* s)
{
	if (s)
	{
		if (strcmp(s, "nvenc") == 0)
			return WAYRDP_H264_NVENC;
		if (strcmp(s, "vaapi") == 0)
			return WAYRDP_H264_VAAPI;
		if (strcmp(s, "x264") == 0)
			return WAYRDP_H264_X264;
	}
	return WAYRDP_H264_AUTO;
}

wayrdp_codec_pref wayrdp_codec_pref_from_string(const char* s)
{
	if (s && (strcmp(s, "clear") == 0 || strcmp(s, "clearcodec") == 0 ||
	          strcmp(s, "lossless") == 0))
		return WAYRDP_CODEC_PREF_CLEAR;
	if (s && (strcmp(s, "no-avc") == 0 || strcmp(s, "noavc") == 0 ||
	          strcmp(s, "progressive") == 0))
		return WAYRDP_CODEC_PREF_NO_AVC;
	return WAYRDP_CODEC_PREF_AUTO; /* incl. "auto" and "avc": full-frame AVC420 */
}

/* Dispatches the public encoder interface to the per-codec implementations
 * (progressive.c / h264.c). */
struct wayrdp_encoder
{
	wayrdp_codec codec;
	union
	{
		wayrdp_progressive* prog;
		wayrdp_h264*        h264;
		wayrdp_clearcodec*  clear;
	} u;
	RDPGFX_AVC420_BITMAP_STREAM avc420;  /* filled per-frame for AVC420 */
	wayrdp_cc_out*              ccout;   /* scratch for the ClearCodec rects path */
	int                         ccout_n; /* allocated ccout slots */
};

wayrdp_encoder* wayrdp_encoder_open(wayrdp_codec codec, int width, int height, int bitrate_kbps,
                                    wayrdp_h264_encoder h264_enc)
{
	struct wayrdp_encoder* enc = calloc(1, sizeof(*enc));
	if (!enc)
		return NULL;
	enc->codec = codec;

	BOOL ok;
	switch (codec)
	{
		case WAYRDP_CODEC_AVC420:
			enc->u.h264 = wayrdp_h264_open(width, height, bitrate_kbps, h264_enc);
			ok = enc->u.h264 != NULL; /* caller falls back to progressive */
			break;
		case WAYRDP_CODEC_CLEARCODEC:
			enc->u.clear = wayrdp_clearcodec_open(width, height);
			ok = enc->u.clear != NULL;
			break;
		default:
			enc->u.prog = wayrdp_progressive_open(width, height);
			ok = enc->u.prog != NULL;
			break;
	}
	if (!ok)
	{
		free(enc);
		return NULL;
	}
	return enc;
}

int wayrdp_encoder_frame(wayrdp_encoder* enc, const uint8_t* bgrx, int stride,
                         const wayrdp_rect* rects, int n, int full, wayrdp_encoded_frame* out)
{
	if (enc->codec == WAYRDP_CODEC_AVC420)
	{
		/* H.264 handles temporal redundancy itself; the damage region is irrelevant. */
		int rc = wayrdp_h264_frame(enc->u.h264, bgrx, stride, &enc->avc420);
		if (rc != 0)
			return rc;
		out->codec_id = RDPGFX_CODECID_AVC420;
		out->data = enc->avc420.data;
		out->length = enc->avc420.length;
		out->extra = &enc->avc420;
		return 0;
	}

	const uint8_t* data = NULL;
	size_t         len = 0;
	int            rc;
	if (enc->codec == WAYRDP_CODEC_CLEARCODEC)
	{
		rc = wayrdp_clearcodec_frame(enc->u.clear, bgrx, stride, &data, &len);
		if (rc != 0)
			return rc;
		out->codec_id = RDPGFX_CODECID_CLEARCODEC;
	}
	else
	{
		/* Progressive: compress only the damaged tiles (huge win on a near-static
		 * screen); `full`/no-damage falls back to the whole surface. */
		rc = wayrdp_progressive_frame(enc->u.prog, bgrx, stride, rects, n, full, &data, &len);
		if (rc != 0)
			return rc;
		out->codec_id = RDPGFX_CODECID_CAPROGRESSIVE;
	}
	out->data = data;
	out->length = len;
	out->extra = NULL;
	return 0;
}

int wayrdp_encoder_supports_damage(const wayrdp_encoder* enc)
{
	return enc->codec == WAYRDP_CODEC_CLEARCODEC;
}

int wayrdp_encoder_frame_rects(wayrdp_encoder* enc, const uint8_t* bgrx, int stride,
                               const wayrdp_rect* rects, int n, wayrdp_encoded_frame* out)
{
	if (enc->codec != WAYRDP_CODEC_CLEARCODEC || n <= 0)
		return -1;

	if (n > enc->ccout_n)
	{
		wayrdp_cc_out* p = realloc(enc->ccout, (size_t)n * sizeof(*p));
		if (!p)
			return -1;
		enc->ccout = p;
		enc->ccout_n = n;
	}

	if (wayrdp_clearcodec_frame_rects(enc->u.clear, bgrx, stride, rects, n, enc->ccout) != 0)
		return -1;

	for (int i = 0; i < n; i++)
	{
		out[i].codec_id = RDPGFX_CODECID_CLEARCODEC;
		out[i].data = enc->ccout[i].data;
		out[i].length = enc->ccout[i].length;
		out[i].extra = NULL;
	}
	return 0;
}

void wayrdp_encoder_close(wayrdp_encoder* enc)
{
	if (!enc)
		return;
	switch (enc->codec)
	{
		case WAYRDP_CODEC_AVC420: wayrdp_h264_close(enc->u.h264); break;
		case WAYRDP_CODEC_CLEARCODEC: wayrdp_clearcodec_close(enc->u.clear); break;
		default: wayrdp_progressive_close(enc->u.prog); break;
	}
	free(enc->ccout);
	free(enc);
}
