#include <stdlib.h>
#include <string.h>

#include <freerdp/codec/audio.h>
#include <freerdp/server/rdpsnd.h>

#include "../log.h"
#include "audio.h"
#include "pwaudio.h"

struct wayrdp_audio
{
	RdpsndServerContext* snd;
	wayrdp_pwaudio*      pw;
	AUDIO_FORMAT         fmt;            /* our SOURCE PCM format (what PipeWire feeds us) */
	AUDIO_FORMAT         server_fmts[3]; /* advertised formats */
	UINT16               fmt_index;      /* client format index we send as (exact match to fmt) */
	volatile int         active;      /* a compatible client format was selected → safe to send */
	UINT64               play_frames; /* total frames handed to the channel → monotonic play-clock */
	/* Coalesce PipeWire's small (~5 ms) buffers into ~50 ms WAVE2 PDUs. One PDU per tiny
	 * buffer (~200/s) backlogs the client; ~20/s matches what the stock path emitted. */
	size_t               pdu_bytes;   /* ~50 ms at the active rate */
	uint8_t              accum[16384]; /* >= pdu_bytes + one input buffer */
	size_t               accum_len;
};

/* Capture/send sample rate. RDP audio clients (mstsc, MS Android) reliably render rdpsnd only
 * at 44100 — they advertise 48000/22050 as nominal formats but mishandle them (48000 plays
 * slow/pitched-down, 22050 garbled or silent). 44100 is the one rate clean on every client. */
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

/* RDPSND thread: the client sent its formats — pick a PCM-compatible one and arm sending. */
static void on_activated(RdpsndServerContext* ctx)
{
	wayrdp_audio* a = ctx->data;

	/* Select the client format that EXACTLY matches our source so we can send raw via
	 * SendSamples2 (encoded=TRUE → no freerdp_dsp_encode). The DSP encode path is buggy with
	 * libavcodec 62 (it sign-flips S16→U16), so we bypass it entirely. */
	for (UINT16 i = 0; i < ctx->num_client_formats; i++)
	{
		if (audio_format_compatible(&a->fmt, &ctx->client_formats[i]))
		{
			a->fmt_index = i;
			ctx->SelectFormat(ctx, i); /* internal bookkeeping; SendSamples2 carries formatNo */
			a->active = 1;
			wlog_info("audio: RDPSND active — raw PCM via WAVE2 (client format %u: %uHz %uch %ubit)",
			          i, ctx->client_formats[i].nSamplesPerSec, ctx->client_formats[i].nChannels,
			          ctx->client_formats[i].wBitsPerSample);
			return;
		}
	}
	wlog_warn("audio: client offered no 48k/16/stereo PCM format — no audio");
}

/* PipeWire thread: forward captured PCM to the client once a format is negotiated. */
static void on_samples(void* user, const void* pcm, size_t bytes)
{
	wayrdp_audio* a = user;
	if (!a->active)
		return;
	if (bytes == 0 || bytes > sizeof(a->accum) - a->pdu_bytes)
		return; /* drop a pathologically large buffer rather than overflow */

	memcpy(a->accum + a->accum_len, pcm, bytes);
	a->accum_len += bytes;

	/* Flush in fixed ~50 ms PDUs. SendSamples2 sends raw bytes (encoded=TRUE), bypassing the
	 * freerdp_dsp_encode path that is buggy with libavcodec 62 (it sign-flips S16→U16). The
	 * wTimeStamp / WAVE2 dwAudioTimeStamp is a smooth monotonic play-clock (advances by the
	 * audio duration sent), not wall-clock — jitter there makes the client reschedule. */
	while (a->accum_len >= a->pdu_bytes)
	{
		a->play_frames += a->pdu_bytes / a->fmt.nBlockAlign;
		UINT16 ts = (UINT16)((a->play_frames * 1000ULL / a->fmt.nSamplesPerSec) & 0xFFFF);
		a->snd->SendSamples2(a->snd, a->fmt_index, a->accum, a->pdu_bytes, ts, ts);
		a->accum_len -= a->pdu_bytes;
		memmove(a->accum, a->accum + a->pdu_bytes, a->accum_len);
	}
}

wayrdp_audio* wayrdp_audio_open(HANDLE vcm, rdpContext* rdpcontext)
{
	wayrdp_audio* a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	a->fmt = pcm_fmt(WAYRDP_AUDIO_RATE); /* PipeWire delivers this; server sends it passthrough */
	a->server_fmts[0] = pcm_fmt(WAYRDP_AUDIO_RATE);
	a->pdu_bytes = (a->fmt.nSamplesPerSec / 20) * a->fmt.nBlockAlign; /* ~50 ms */

	a->snd = rdpsnd_server_context_new(vcm);
	if (!a->snd)
	{
		wlog_error("audio: rdpsnd_server_context_new failed");
		free(a);
		return NULL;
	}
	a->snd->data = a;
	a->snd->rdpcontext = rdpcontext;
	a->snd->server_formats = a->server_fmts;
	a->snd->num_server_formats = 1;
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
	/* Stop capture first (joins the PipeWire thread → no more SendSamples), then the
	 * channel — so the rdpsnd context is never touched after it's freed. */
	if (a->pw)
		wayrdp_pwaudio_close(a->pw);
	if (a->snd)
	{
		a->snd->Stop(a->snd);
		rdpsnd_server_context_free(a->snd);
	}
	free(a);
}
