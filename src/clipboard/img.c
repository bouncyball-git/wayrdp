#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>

#include "img.h"

/* Decode a whole-image packet (PNG or BMP) into a fresh AVFrame, or NULL. */
static AVFrame* decode_image(enum AVCodecID id, const uint8_t* data, size_t len)
{
	const AVCodec* dec = avcodec_find_decoder(id);
	if (!dec)
		return NULL;
	AVCodecContext* ctx = avcodec_alloc_context3(dec);
	AVPacket*       pkt = av_packet_alloc();
	AVFrame*        frame = av_frame_alloc();
	AVFrame*        out = NULL;
	if (!ctx || !pkt || !frame)
		goto done;
	if (avcodec_open2(ctx, dec, NULL) < 0)
		goto done;

	if (av_new_packet(pkt, (int)len) < 0)
		goto done;
	memcpy(pkt->data, data, len);
	if (avcodec_send_packet(ctx, pkt) < 0)
		goto done;
	if (avcodec_receive_frame(ctx, frame) < 0)
		goto done;
	out = frame;
	frame = NULL; /* hand ownership out */

done:
	av_frame_free(&frame);
	av_packet_free(&pkt);
	avcodec_free_context(&ctx);
	return out;
}

/* Convert `src` to `dst_fmt` into a fresh AVFrame (or NULL). */
static AVFrame* convert(const AVFrame* src, enum AVPixelFormat dst_fmt)
{
	AVFrame* dst = av_frame_alloc();
	if (!dst)
		return NULL;
	dst->format = dst_fmt;
	dst->width = src->width;
	dst->height = src->height;
	if (av_frame_get_buffer(dst, 0) < 0)
	{
		av_frame_free(&dst);
		return NULL;
	}
	struct SwsContext* sws = sws_getContext(src->width, src->height, src->format, dst->width,
	                                        dst->height, dst_fmt, SWS_BILINEAR, NULL, NULL, NULL);
	if (!sws)
	{
		av_frame_free(&dst);
		return NULL;
	}
	sws_scale(sws, (const uint8_t* const*)src->data, src->linesize, 0, src->height, dst->data,
	          dst->linesize);
	sws_freeContext(sws);
	return dst;
}

/* Encode `frame` as PNG or BMP into a malloc'd *out. */
static int encode_image(enum AVCodecID id, AVFrame* frame, uint8_t** out, size_t* out_len)
{
	const AVCodec* enc = avcodec_find_encoder(id);
	if (!enc)
		return -1;
	AVCodecContext* ctx = avcodec_alloc_context3(enc);
	AVPacket*       pkt = av_packet_alloc();
	int             rc = -1;
	if (!ctx || !pkt)
		goto done;
	ctx->width = frame->width;
	ctx->height = frame->height;
	ctx->pix_fmt = frame->format;
	ctx->time_base = (AVRational){ 1, 1 };
	if (avcodec_open2(ctx, enc, NULL) < 0)
		goto done;
	if (avcodec_send_frame(ctx, frame) < 0 || avcodec_receive_packet(ctx, pkt) < 0)
		goto done;

	*out = malloc((size_t)pkt->size);
	if (!*out)
		goto done;
	memcpy(*out, pkt->data, (size_t)pkt->size);
	*out_len = (size_t)pkt->size;
	rc = 0;

done:
	av_packet_free(&pkt);
	avcodec_free_context(&ctx);
	return rc;
}

int wayrdp_img_dib_to_png(const uint8_t* dib, size_t dib_len, uint8_t** out, size_t* out_len)
{
	if (dib_len < 4)
		return -1;
	/* CF_DIB has no 14-byte BITMAPFILEHEADER; synthesize one so the BMP decoder
	 * accepts it. biSize is the first DWORD of the BITMAPINFOHEADER. */
	uint32_t biSize = (uint32_t)dib[0] | (uint32_t)dib[1] << 8 | (uint32_t)dib[2] << 16 |
	                  (uint32_t)dib[3] << 24;
	uint32_t off = 14 + biSize; /* assume no palette (we deal in true-colour) */
	uint32_t total = 14 + (uint32_t)dib_len;
	uint8_t* bmp = malloc(total);
	if (!bmp)
		return -1;
	bmp[0] = 'B';
	bmp[1] = 'M';
	bmp[2] = total & 0xff;
	bmp[3] = total >> 8 & 0xff;
	bmp[4] = total >> 16 & 0xff;
	bmp[5] = total >> 24 & 0xff;
	bmp[6] = bmp[7] = bmp[8] = bmp[9] = 0;
	bmp[10] = off & 0xff;
	bmp[11] = off >> 8 & 0xff;
	bmp[12] = off >> 16 & 0xff;
	bmp[13] = off >> 24 & 0xff;
	memcpy(bmp + 14, dib, dib_len);

	AVFrame* frame = decode_image(AV_CODEC_ID_BMP, bmp, total);
	free(bmp);
	if (!frame)
		return -1;
	AVFrame* rgba = convert(frame, AV_PIX_FMT_RGBA);
	av_frame_free(&frame);
	if (!rgba)
		return -1;
	int rc = encode_image(AV_CODEC_ID_PNG, rgba, out, out_len);
	av_frame_free(&rgba);
	return rc;
}

int wayrdp_img_png_to_dib(const uint8_t* png, size_t png_len, uint8_t** out, size_t* out_len)
{
	AVFrame* frame = decode_image(AV_CODEC_ID_PNG, png, png_len);
	if (!frame)
		return -1;
	AVFrame* bgra = convert(frame, AV_PIX_FMT_BGRA); /* 32bpp BI_RGB DIB */
	av_frame_free(&frame);
	if (!bgra)
		return -1;

	uint8_t* bmp = NULL;
	size_t   bmp_len = 0;
	int      rc = encode_image(AV_CODEC_ID_BMP, bgra, &bmp, &bmp_len);
	av_frame_free(&bgra);
	if (rc != 0)
		return -1;
	if (bmp_len <= 14) /* strip the BITMAPFILEHEADER → CF_DIB */
	{
		free(bmp);
		return -1;
	}
	*out_len = bmp_len - 14;
	*out = malloc(*out_len);
	if (!*out)
	{
		free(bmp);
		return -1;
	}
	memcpy(*out, bmp + 14, *out_len);
	free(bmp);
	return 0;
}
