#include <stdlib.h>
#include <string.h>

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

/* Dispatches the public encoder interface to the per-codec implementations
 * (progressive.c / h264.c). */
struct wayrdp_encoder
{
	wayrdp_codec codec;
	union
	{
		wayrdp_progressive* prog;
		wayrdp_h264*        h264;
	} u;
	RDPGFX_AVC420_BITMAP_STREAM avc420; /* filled per-frame for AVC420 */
};

wayrdp_encoder* wayrdp_encoder_open(wayrdp_codec codec, int width, int height, int bitrate_kbps,
                                    wayrdp_h264_encoder h264_enc)
{
	struct wayrdp_encoder* enc = calloc(1, sizeof(*enc));
	if (!enc)
		return NULL;
	enc->codec = codec;

	if (codec == WAYRDP_CODEC_AVC420)
	{
		enc->u.h264 = wayrdp_h264_open(width, height, bitrate_kbps, h264_enc);
		if (!enc->u.h264)
		{
			free(enc);
			return NULL; /* caller falls back to progressive */
		}
	}
	else
	{
		enc->u.prog = wayrdp_progressive_open(width, height);
		if (!enc->u.prog)
		{
			free(enc);
			return NULL;
		}
	}
	return enc;
}

int wayrdp_encoder_frame(wayrdp_encoder* enc, const uint8_t* bgrx, int stride,
                         wayrdp_encoded_frame* out)
{
	if (enc->codec == WAYRDP_CODEC_AVC420)
	{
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
	int            rc = wayrdp_progressive_frame(enc->u.prog, bgrx, stride, &data, &len);
	if (rc != 0)
		return rc;
	out->codec_id = RDPGFX_CODECID_CAPROGRESSIVE;
	out->data = data;
	out->length = len;
	out->extra = NULL;
	return 0;
}

void wayrdp_encoder_close(wayrdp_encoder* enc)
{
	if (!enc)
		return;
	if (enc->codec == WAYRDP_CODEC_AVC420)
		wayrdp_h264_close(enc->u.h264);
	else
		wayrdp_progressive_close(enc->u.prog);
	free(enc);
}
