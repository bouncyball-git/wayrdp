#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/sysinfo.h>

#include <freerdp/constants.h>
#include <freerdp/codec/audio.h>
#include <freerdp/codec/dsp.h>
#include <freerdp/server/rdpsnd.h>
#include <freerdp/settings.h>

#include "../log.h"
#include "audio.h"
#include "pwaudio.h"

/* AAC: mstsc/MS-Android negotiate it but FreeRDP's rdpsnd AAC (raw frames, in-band PCE) plays
 * silent on them. We instead encode AAC-LC ourselves (libavcodec, already linked) and frame it
 * as ADTS — self-describing per frame — sent raw via SendSamples2. Flip to 0 for PCM only. */
#define WAYRDP_AUDIO_AAC 1

#if WAYRDP_AUDIO_AAC
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#endif

struct wayrdp_audio
{
	RdpsndServerContext* snd;
	wayrdp_pwaudio*      pw;
	AUDIO_FORMAT         fmt;       /* our SOURCE PCM format (what PipeWire feeds us) */
	UINT16               fmt_index; /* selected client format index */
	int                  use_aac; /* selected AAC → encode to ADTS ourselves */
	volatile int         active;  /* a format was selected → safe to send */
	/* Coalesce PipeWire's small (~5 ms) buffers into short PCM WAVE2 PDUs (raw-PCM path).
	 * One PDU per tiny buffer (~200/s) backlogs the client; a few tens/s is fine. */
	size_t               pdu_bytes; /* ~20 ms at the active rate */
	uint8_t              accum[16384]; /* PCM: PDU coalescing; AAC: ADTS frame scratch */
	size_t               accum_len;
#if WAYRDP_AUDIO_AAC
	AVCodecContext*      aac_ctx;
	AVFrame*             aac_frame;
	AVPacket*            aac_pkt;
	int                  aac_fs;        /* encoder frame size (samples/ch, 1024 for AAC-LC) */
	int16_t              aac_in[8192];  /* interleaved S16 awaiting a full AAC frame */
	size_t               aac_in_n;      /* int16 samples buffered */
#endif
};

/* Capture/send sample rate. RDP audio clients (mstsc, MS Android) reliably render rdpsnd PCM
 * only at 44100 — they advertise 48000/22050 but mishandle them (48000 slow/pitched-down,
 * 22050 garbled or silent). 44100 is the one rate clean on every client. */
#define WAYRDP_AUDIO_RATE 44100

static AUDIO_FORMAT pcm_fmt(UINT32 rate)
{
	return (AUDIO_FORMAT){ .wFormatTag = WAVE_FORMAT_PCM,
		                   .nChannels = 2,
		                   .nSamplesPerSec = rate,
		                   .nAvgBytesPerSec = rate * 4,
		                   .nBlockAlign = 4,
		                   .wBitsPerSample = 16,
		                   .cbSize = 0 };
}

#if WAYRDP_AUDIO_AAC
/* Advertised AAC format. ADTS is self-describing (no out-of-band AudioSpecificConfig), so
 * cbSize = 0. nAvgBytesPerSec = 12000 (96 kbps) is the value MS-RDPEA says the client keys on. */
static AUDIO_FORMAT aac_fmt(void)
{
	return (AUDIO_FORMAT){ .wFormatTag = WAVE_FORMAT_AAC_MS,
		                   .nChannels = 2,
		                   .nSamplesPerSec = WAYRDP_AUDIO_RATE,
		                   .nAvgBytesPerSec = 12000,
		                   .nBlockAlign = 4,
		                   .wBitsPerSample = 16,
		                   .cbSize = 0 };
}

/* 7-byte ADTS header (no CRC) for one AAC-LC / 44100 / stereo frame of aac_len payload bytes. */
static void adts_header(uint8_t* h, int aac_len)
{
	const int fl = aac_len + 7, freq = 4 /*44100*/, ch = 2, prof = 1 /*AAC-LC (AOT 2 - 1)*/;
	h[0] = 0xFF;
	h[1] = 0xF1; /* syncword + MPEG-4 + layer 00 + protection_absent = 1 */
	h[2] = (uint8_t)((prof << 6) | (freq << 2) | ((ch >> 2) & 1));
	h[3] = (uint8_t)(((ch & 3) << 6) | ((fl >> 11) & 3));
	h[4] = (uint8_t)((fl >> 3) & 0xFF);
	h[5] = (uint8_t)(((fl & 7) << 5) | 0x1F);
	h[6] = 0xFC; /* buffer fullness 0x7FF (low bits) + num_raw_data_blocks - 1 = 0 */
}

/* Open our own AAC-LC encoder (44100/stereo/96 kbps, FLTP). Returns 0 on success. */
static int aac_open(wayrdp_audio* a)
{
	const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_AAC);
	if (!c)
		return -1;
	a->aac_ctx = avcodec_alloc_context3(c);
	if (!a->aac_ctx)
		return -1;
	a->aac_ctx->profile = AV_PROFILE_AAC_LOW;
	av_channel_layout_default(&a->aac_ctx->ch_layout, 2);
	a->aac_ctx->sample_rate = WAYRDP_AUDIO_RATE;
	a->aac_ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
	a->aac_ctx->bit_rate = 96000;
	if (avcodec_open2(a->aac_ctx, c, NULL) < 0)
		return -1;
	a->aac_fs = a->aac_ctx->frame_size;
	if (a->aac_fs <= 0 || a->aac_fs * 2 > (int)(sizeof(a->aac_in) / sizeof(a->aac_in[0])) / 2)
		return -1;
	a->aac_frame = av_frame_alloc();
	if (!a->aac_frame)
		return -1;
	a->aac_frame->format = AV_SAMPLE_FMT_FLTP;
	a->aac_frame->nb_samples = a->aac_fs;
	av_channel_layout_default(&a->aac_frame->ch_layout, 2);
	if (av_frame_get_buffer(a->aac_frame, 0) < 0)
		return -1;
	a->aac_pkt = av_packet_alloc();
	if (!a->aac_pkt)
		return -1;
	return 0;
}

static void aac_close(wayrdp_audio* a)
{
	if (a->aac_frame)
		av_frame_free(&a->aac_frame);
	if (a->aac_pkt)
		av_packet_free(&a->aac_pkt);
	if (a->aac_ctx)
		avcodec_free_context(&a->aac_ctx);
}

/* Encode buffered PCM into AAC-LC frames, ADTS-frame each, and send raw via SendSamples2. */
static void aac_feed(wayrdp_audio* a, const void* pcm, size_t bytes)
{
	const size_t ns = bytes / sizeof(int16_t); /* incoming int16 samples (L+R interleaved) */
	if (ns == 0 || a->aac_in_n + ns > sizeof(a->aac_in) / sizeof(a->aac_in[0]))
		return; /* drop rather than overflow */
	memcpy(a->aac_in + a->aac_in_n, pcm, bytes);
	a->aac_in_n += ns;

	const int fs2 = a->aac_fs * 2; /* int16 samples per stereo AAC frame */
	while ((int)a->aac_in_n >= fs2)
	{
		if (av_frame_make_writable(a->aac_frame) < 0)
			break;
		float* l = (float*)a->aac_frame->data[0];
		float* r = (float*)a->aac_frame->data[1];
		for (int i = 0; i < a->aac_fs; i++)
		{
			l[i] = a->aac_in[2 * i] / 32768.0f;
			r[i] = a->aac_in[2 * i + 1] / 32768.0f;
		}
		if (avcodec_send_frame(a->aac_ctx, a->aac_frame) >= 0)
		{
			while (avcodec_receive_packet(a->aac_ctx, a->aac_pkt) == 0)
			{
				const int sz = a->aac_pkt->size;
				if (sz > 0 && sz <= (int)sizeof(a->accum) - 7)
				{
					adts_header(a->accum, sz);
					memcpy(a->accum + 7, a->aac_pkt->data, (size_t)sz);
					/* Wall-clock timestamp (ms since boot), like a real Windows server, so the
					 * client trusts the timeline and buffers tightly (→ A/V stays in sync). */
					const UINT64 now = GetTickCount64();
					a->snd->SendSamples2(a->snd, a->fmt_index, a->accum, (size_t)(7 + sz),
					                     (UINT16)(now & 0xFFFF), (UINT32)now);
				}
				av_packet_unref(a->aac_pkt);
			}
		}

		a->aac_in_n -= (size_t)fs2;
		memmove(a->aac_in, a->aac_in + fs2, a->aac_in_n * sizeof(int16_t));
	}
}
#endif /* WAYRDP_AUDIO_AAC */

/* RDPSND thread: the client sent its formats — pick a format and arm sending. */
static void on_activated(RdpsndServerContext* ctx)
{
	wayrdp_audio* a = ctx->data;

#if WAYRDP_AUDIO_AAC
	/* Prefer AAC if the client offers it: ~4× less bandwidth and it dodges the 44100-only PCM
	 * render quirk. We encode it ourselves (ADTS); no SelectFormat needed (SendSamples2 carries
	 * the format index, and we don't use FreeRDP's DSP AAC path). */
	for (UINT16 i = 0; i < ctx->num_client_formats; i++)
	{
		if (ctx->client_formats[i].wFormatTag == WAVE_FORMAT_AAC_MS)
		{
			if (aac_open(a) == 0)
			{
				a->fmt_index = i;
				a->use_aac = 1;
				a->active = 1;
				wlog_info("audio: RDPSND active — AAC/ADTS (client format %u: %uHz %uch)", i,
				          ctx->client_formats[i].nSamplesPerSec, ctx->client_formats[i].nChannels);
				return;
			}
			wlog_warn("audio: AAC encoder open failed — falling back to PCM");
			break;
		}
	}
#endif

	/* Raw PCM (sent via SendSamples2, encoded=TRUE) — bypasses the DSP encode path that is
	 * buggy with libavcodec 62 (it sign-flips S16→U16). */
	for (UINT16 i = 0; i < ctx->num_client_formats; i++)
	{
		if (audio_format_compatible(&a->fmt, &ctx->client_formats[i]))
		{
			a->fmt_index = i;
			a->use_aac = 0;
			ctx->SelectFormat(ctx, i);
			a->active = 1;
			wlog_info("audio: RDPSND active — raw PCM (client format %u: %uHz %uch %ubit)", i,
			          ctx->client_formats[i].nSamplesPerSec, ctx->client_formats[i].nChannels,
			          ctx->client_formats[i].wBitsPerSample);
			return;
		}
	}
	wlog_warn("audio: client offered neither AAC nor %u Hz PCM — no audio", a->fmt.nSamplesPerSec);
}

/* PipeWire thread: forward captured PCM to the client once a format is negotiated. */
static void on_samples(void* user, const void* pcm, size_t bytes)
{
	wayrdp_audio* a = user;
	if (!a->active || bytes == 0)
		return;

#if WAYRDP_AUDIO_AAC
	if (a->use_aac)
	{
		aac_feed(a, pcm, bytes);
		return;
	}
#endif

	/* Raw PCM: coalesce into short PDUs and send via SendSamples2 (encoded=TRUE). The
	 * wTimeStamp / WAVE2 dwAudioTimeStamp is the wall clock (ms since boot), like a real
	 * Windows server — the client trusts that timeline and buffers tightly, keeping A/V in
	 * sync. (A play-clock from 0 made it over-buffer → ~0.5–1 s audio lag.) */
	if (bytes > sizeof(a->accum) - a->pdu_bytes)
		return; /* drop a pathologically large buffer rather than overflow */
	memcpy(a->accum + a->accum_len, pcm, bytes);
	a->accum_len += bytes;
	while (a->accum_len >= a->pdu_bytes)
	{
		const UINT64 now = GetTickCount64();
		a->snd->SendSamples2(a->snd, a->fmt_index, a->accum, a->pdu_bytes, (UINT16)(now & 0xFFFF),
		                     (UINT32)now);
		a->accum_len -= a->pdu_bytes;
		memmove(a->accum, a->accum + a->pdu_bytes, a->accum_len);
	}
}

wayrdp_audio* wayrdp_audio_open(HANDLE vcm, rdpContext* rdpcontext)
{
	wayrdp_audio* a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	a->fmt = pcm_fmt(WAYRDP_AUDIO_RATE); /* what PipeWire delivers + the DSP's PCM input */
	a->pdu_bytes = (a->fmt.nSamplesPerSec / 50) * a->fmt.nBlockAlign; /* ~20 ms */

	a->snd = rdpsnd_server_context_new(vcm);
	if (!a->snd)
	{
		wlog_error("audio: rdpsnd_server_context_new failed");
		free(a);
		return NULL;
	}

	/* Windows mstsc advertises AAC but won't render our AAC frames on the static rdpsnd channel
	 * (Android and Remmina do). Offer AAC only to known non-Windows clients so mstsc cleanly
	 * falls to PCM instead of picking AAC and going silent. Unknown OS → PCM (safe). */
	const UINT32 client_os = freerdp_settings_get_uint32(rdpcontext->settings, FreeRDP_OsMajorType);
	int          offer_aac = 0;
#if WAYRDP_AUDIO_AAC
	offer_aac = (client_os != OSMAJORTYPE_WINDOWS && client_os != OSMAJORTYPE_UNSPECIFIED);
#endif

	/* server_formats MUST be a standalone heap allocation: rdpsnd_server_context_free() calls
	 * free() on it. AAC first (preferred) when offered, then raw PCM as the always-available
	 * fallback; the client picks and on_activated honours the choice. */
	AUDIO_FORMAT* fmts = audio_formats_new(offer_aac ? 2 : 1);
	if (!fmts)
	{
		rdpsnd_server_context_free(a->snd);
		free(a);
		return NULL;
	}
	size_t nfmt = 0;
#if WAYRDP_AUDIO_AAC
	if (offer_aac)
		fmts[nfmt++] = aac_fmt();
#endif
	fmts[nfmt++] = pcm_fmt(WAYRDP_AUDIO_RATE);
	wlog_info("audio: client OsMajorType=0x%04X — advertising %s", client_os,
	          offer_aac ? "AAC + PCM" : "PCM only");

	a->snd->data = a;
	a->snd->rdpcontext = rdpcontext;
	a->snd->server_formats = fmts; /* owned by the rdpsnd context; freed in context_free */
	a->snd->num_server_formats = nfmt;
	a->snd->src_format = &a->fmt;
	a->snd->latency = 50;
	a->snd->Activated = on_activated;

	if (a->snd->Initialize(a->snd, TRUE) != CHANNEL_RC_OK)
	{
		wlog_warn("audio: RDPSND channel not available (client didn't request audio)");
		rdpsnd_server_context_free(a->snd);
		free(a);
		return NULL;
	}

	a->pw = wayrdp_pwaudio_open(on_samples, a);
	if (!a->pw)
	{
		a->snd->Stop(a->snd);
		rdpsnd_server_context_free(a->snd);
		free(a);
		return NULL;
	}
	return a;
}

void wayrdp_audio_close(wayrdp_audio* a)
{
	if (!a)
		return;
	/* Stop capture first (joins the PipeWire thread → no more on_samples), then the channel
	 * and our encoder — so neither is touched after free. */
	if (a->pw)
		wayrdp_pwaudio_close(a->pw);
	if (a->snd)
	{
		a->snd->Stop(a->snd);
		rdpsnd_server_context_free(a->snd);
	}
#if WAYRDP_AUDIO_AAC
	aac_close(a);
#endif
	free(a);
}
