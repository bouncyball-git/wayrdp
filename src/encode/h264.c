#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include <freerdp/channels/rdpgfx.h>

#include "../log.h"
#include "h264.h"

/* AVC420 / H.264 via libavcodec directly, so we can use NVENC (FreeRDP's own
 * h264_context only reaches VAAPI, which doesn't do encode on NVIDIA). Produces
 * an Annex-B bitstream + a single full-frame RDPGFX metablock; the RDPGFX server
 * serializes the wire format. BGRx is converted to NV12/YUV420P with swscale. */

struct wayrdp_h264
{
	AVCodecContext*    enc;
	struct SwsContext* sws;
	AVFrame*           sw;  /* NV12/YUV420P software frame (swscale target) */
	AVFrame*           hw;  /* VAAPI surface, when hardware-uploading */
	AVBufferRef*       hw_device;
	AVBufferRef*       hw_frames;
	AVPacket*          pkt; /* current encoded packet (valid until next frame) */
	int                width, height;
	int64_t            pts;
	bool               have_pkt;

	/* Stable single-region metablock (no per-frame alloc; never free_h264_metablock'd). */
	RECTANGLE_16              region;
	RDPGFX_H264_QUANT_QUALITY qq;

	/* Multi-region metablock for the scheduler's partial AVC updates: the H.264
	 * frame is always full-surface, but only these rects are advertised for blit. */
	RECTANGLE_16*              regions;
	RDPGFX_H264_QUANT_QUALITY* qqs;
	int                        regions_cap;
};

/* Backend candidates in preference order. Each is (ffmpeg encoder name, is_vaapi). */
struct backend
{
	const char* name;
	bool        vaapi;
};

static const struct backend* backend_list(wayrdp_h264_encoder enc, size_t* n)
{
	static const struct backend nvenc = { "h264_nvenc", false };
	static const struct backend vaapi = { "h264_vaapi", true };
	static const struct backend x264 = { "libx264", false };
	static const struct backend autolist[] = {
		{ "h264_nvenc", false }, { "h264_vaapi", true }, { "libx264", false }
	};
	switch (enc)
	{
		case WAYRDP_H264_NVENC: *n = 1; return &nvenc;
		case WAYRDP_H264_VAAPI: *n = 1; return &vaapi;
		case WAYRDP_H264_X264: *n = 1; return &x264;
		case WAYRDP_H264_AUTO:
		default: *n = sizeof(autolist) / sizeof(autolist[0]); return autolist;
	}
}

static UINT32 auto_bitrate(int w, int h)
{
	/* ~0.15 bits/pixel/frame at 30fps — high enough for sharp screen-content text. */
	return (UINT32)((uint64_t)w * (uint64_t)h * 30 * 3 / 20);
}

/* Set up VAAPI hw device + frames context; returns 0 on success. */
static int setup_vaapi(struct wayrdp_h264* h, AVCodecContext* ctx)
{
	if (av_hwdevice_ctx_create(&h->hw_device, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0) < 0)
		return -1;

	h->hw_frames = av_hwframe_ctx_alloc(h->hw_device);
	if (!h->hw_frames)
		return -1;
	AVHWFramesContext* fc = (AVHWFramesContext*)h->hw_frames->data;
	fc->format = AV_PIX_FMT_VAAPI;
	fc->sw_format = AV_PIX_FMT_NV12;
	fc->width = h->width;
	fc->height = h->height;
	fc->initial_pool_size = 4;
	if (av_hwframe_ctx_init(h->hw_frames) < 0)
		return -1;

	ctx->pix_fmt = AV_PIX_FMT_VAAPI;
	ctx->hw_frames_ctx = av_buffer_ref(h->hw_frames);

	h->hw = av_frame_alloc();
	if (!h->hw || av_hwframe_get_buffer(h->hw_frames, h->hw, 0) < 0)
		return -1;
	return 0;
}

/* Try to open one backend; on success fills h->enc (+ hw contexts) and returns 0. */
static int try_backend(struct wayrdp_h264* h, const struct backend* b, int bitrate_kbps)
{
	const AVCodec* codec = avcodec_find_encoder_by_name(b->name);
	if (!codec)
		return -1;

	AVCodecContext* ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return -1;

	ctx->width = h->width;
	ctx->height = h->height;
	ctx->time_base = (AVRational){ 1, 30 };
	ctx->framerate = (AVRational){ 30, 1 };
	ctx->bit_rate = (bitrate_kbps > 0) ? (int64_t)bitrate_kbps * 1000
	                                   : (int64_t)auto_bitrate(h->width, h->height);
	ctx->gop_size = 60;
	ctx->max_b_frames = 0; /* low latency, no reordering */
	ctx->pix_fmt = b->vaapi ? AV_PIX_FMT_VAAPI
	                        : (strcmp(b->name, "libx264") == 0 ? AV_PIX_FMT_YUV420P
	                                                           : AV_PIX_FMT_NV12);

	/* Low-latency, screen-content tuning per backend (best-effort options). */
	if (strcmp(b->name, "libx264") == 0)
	{
		av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
		av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
	}
	else if (strcmp(b->name, "h264_nvenc") == 0)
	{
		av_opt_set(ctx->priv_data, "preset", "p4", 0);
		av_opt_set(ctx->priv_data, "tune", "ull", 0); /* ultra-low latency */
		av_opt_set(ctx->priv_data, "rc", "vbr", 0);
	}

	if (b->vaapi && setup_vaapi(h, ctx) < 0)
	{
		avcodec_free_context(&ctx);
		return -1;
	}

	if (avcodec_open2(ctx, codec, NULL) < 0)
	{
		avcodec_free_context(&ctx);
		/* hw contexts (if any) are torn down by wayrdp_h264_close on the outer fail */
		return -1;
	}

	h->enc = ctx;
	return 0;
}

static struct wayrdp_h264* h264_try_open(int width, int height, int bitrate_kbps,
                                         wayrdp_h264_encoder enc)
{
	struct wayrdp_h264* h = calloc(1, sizeof(*h));
	if (!h)
		return NULL;
	h->width = width;
	h->height = height;

	size_t               n = 0;
	const struct backend* list = backend_list(enc, &n);
	const struct backend* chosen = NULL;
	for (size_t i = 0; i < n; i++)
	{
		if (try_backend(h, &list[i], bitrate_kbps) == 0)
		{
			chosen = &list[i];
			break;
		}
		/* reset any partial hw state before trying the next backend */
		av_buffer_unref(&h->hw_frames);
		av_buffer_unref(&h->hw_device);
		av_frame_free(&h->hw);
	}
	if (!chosen)
	{
		wayrdp_h264_close(h);
		return NULL;
	}

	/* BGRx → the encoder's software input format (NV12 for hw, YUV420P for x264). */
	const enum AVPixelFormat sw_fmt = chosen->vaapi ? AV_PIX_FMT_NV12 : h->enc->pix_fmt;
	h->sws = sws_getContext(width, height, AV_PIX_FMT_BGR0, width, height, sw_fmt, SWS_BILINEAR,
	                        NULL, NULL, NULL);
	h->sw = av_frame_alloc();
	h->pkt = av_packet_alloc();
	if (!h->sws || !h->sw || !h->pkt)
	{
		wayrdp_h264_close(h);
		return NULL;
	}
	h->sw->format = sw_fmt;
	h->sw->width = width;
	h->sw->height = height;
	if (av_frame_get_buffer(h->sw, 0) < 0)
	{
		wayrdp_h264_close(h);
		return NULL;
	}

	wlog_info("h264: %dx%d via %s, %s %lld kbps @ 30fps", width, height, chosen->name,
	          chosen->vaapi ? "HW(VAAPI)" : (strcmp(chosen->name, "h264_nvenc") == 0 ? "HW(NVENC)"
	                                                                                 : "SW(x264)"),
	          (long long)(h->enc->bit_rate / 1000));
	return h;
}

bool wayrdp_h264_available(int width, int height, wayrdp_h264_encoder enc)
{
	if (width <= 0 || height <= 0)
		return false;
	struct wayrdp_h264* h = h264_try_open(width, height, 0, enc);
	if (!h)
		return false;
	wayrdp_h264_close(h);
	return true;
}

wayrdp_h264* wayrdp_h264_open(int width, int height, int bitrate_kbps, wayrdp_h264_encoder enc)
{
	if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX)
		return NULL;
	return h264_try_open(width, height, bitrate_kbps, enc);
}

/* Encode one full-surface BGRx frame to an H.264 packet (h->pkt). `force_key`
 * requests an IDR keyframe (used when AVC resumes after a gap, so a P-frame never
 * references a frame the client may not have). Returns 0 with h->have_pkt set, 1 if
 * the encoder needs more input first, <0 on error. */
static int h264_encode(wayrdp_h264* h, const uint8_t* bgrx, int stride, int force_key)
{
	if (h->have_pkt)
	{
		av_packet_unref(h->pkt);
		h->have_pkt = false;
	}

	/* BGRx → NV12/YUV420P. */
	const uint8_t* src[4] = { bgrx, NULL, NULL, NULL };
	const int      srcstride[4] = { stride, 0, 0, 0 };
	if (av_frame_make_writable(h->sw) < 0)
		return -1;
	sws_scale(h->sws, src, srcstride, 0, h->height, h->sw->data, h->sw->linesize);

	AVFrame* frame = h->sw;
	if (h->hw)
	{
		if (av_hwframe_transfer_data(h->hw, h->sw, 0) < 0)
			return -1;
		frame = h->hw;
	}
	frame->pts = h->pts++;
	frame->pict_type = force_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

	if (avcodec_send_frame(h->enc, frame) < 0)
		return -1;
	int r = avcodec_receive_packet(h->enc, h->pkt);
	if (r == AVERROR(EAGAIN))
		return 1; /* encoder needs more input before output */
	if (r < 0)
		return -1;
	h->have_pkt = true;
	return 0;
}

int wayrdp_h264_frame(wayrdp_h264* h, const uint8_t* bgrx, int stride,
                      RDPGFX_AVC420_BITMAP_STREAM* out)
{
	int rc = h264_encode(h, bgrx, stride, 0);
	if (rc != 0)
		return rc;

	/* Single full-frame region; qp is informational for the client. */
	h->region = (RECTANGLE_16){ .left = 0, .top = 0, .right = (UINT16)h->width,
		                        .bottom = (UINT16)h->height };
	h->qq = (RDPGFX_H264_QUANT_QUALITY){ .qp = 22, .r = 0, .p = 0, .qualityVal = 0 };

	memset(out, 0, sizeof(*out));
	out->data = h->pkt->data;
	out->length = (UINT32)h->pkt->size;
	out->meta.numRegionRects = 1;
	out->meta.regionRects = &h->region;
	out->meta.quantQualityVals = &h->qq;
	return 0;
}

int wayrdp_h264_frame_regions(wayrdp_h264* h, const uint8_t* bgrx, int stride,
                              const wayrdp_rect* rects, int n, int force_key,
                              RDPGFX_AVC420_BITMAP_STREAM* out)
{
	if (n <= 0)
		return -1;
	if (n > h->regions_cap)
	{
		RECTANGLE_16*              rr = realloc(h->regions, (size_t)n * sizeof(*rr));
		RDPGFX_H264_QUANT_QUALITY* qq = realloc(h->qqs, (size_t)n * sizeof(*qq));
		if (!rr || !qq)
		{
			free(rr);
			free(qq);
			return -1;
		}
		h->regions = rr;
		h->qqs = qq;
		h->regions_cap = n;
	}

	int rc = h264_encode(h, bgrx, stride, force_key);
	if (rc != 0)
		return rc;

	/* The H.264 image is the full surface; advertise only the AVC rects for blit. */
	for (int i = 0; i < n; i++)
	{
		h->regions[i] = (RECTANGLE_16){ .left = (UINT16)rects[i].x,
			                            .top = (UINT16)rects[i].y,
			                            .right = (UINT16)(rects[i].x + rects[i].w),
			                            .bottom = (UINT16)(rects[i].y + rects[i].h) };
		h->qqs[i] = (RDPGFX_H264_QUANT_QUALITY){ .qp = 22, .r = 0, .p = 0, .qualityVal = 0 };
	}

	memset(out, 0, sizeof(*out));
	out->data = h->pkt->data;
	out->length = (UINT32)h->pkt->size;
	out->meta.numRegionRects = (UINT32)n;
	out->meta.regionRects = h->regions;
	out->meta.quantQualityVals = h->qqs;
	return 0;
}

void wayrdp_h264_close(wayrdp_h264* h)
{
	if (!h)
		return;
	if (h->pkt)
		av_packet_free(&h->pkt);
	if (h->sws)
		sws_freeContext(h->sws);
	av_frame_free(&h->sw);
	av_frame_free(&h->hw);
	if (h->enc)
		avcodec_free_context(&h->enc);
	av_buffer_unref(&h->hw_frames);
	av_buffer_unref(&h->hw_device);
	free(h->regions);
	free(h->qqs);
	free(h);
}
