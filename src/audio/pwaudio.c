#include <stdlib.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include "../log.h"
#include "pwaudio.h"

struct wayrdp_pwaudio
{
	struct pw_thread_loop* loop;
	struct pw_stream*      stream;
	void (*on_samples)(void* user, const void* pcm, size_t bytes);
	void* user;
};

static void on_process(void* data)
{
	wayrdp_pwaudio*   a = data;
	struct pw_buffer* b = pw_stream_dequeue_buffer(a->stream);
	if (!b)
		return;
	struct spa_buffer* buf = b->buffer;
	if (buf->datas[0].data && buf->datas[0].chunk)
	{
		uint32_t off = buf->datas[0].chunk->offset;
		uint32_t size = buf->datas[0].chunk->size;
		if (size > 0)
			a->on_samples(a->user, (const uint8_t*)buf->datas[0].data + off, size);
	}
	pw_stream_queue_buffer(a->stream, b);
}

static const struct pw_stream_events stream_events = {
	.version = PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

wayrdp_pwaudio* wayrdp_pwaudio_open(void (*on_samples)(void* user, const void* pcm, size_t bytes),
                                    void* user)
{
	wayrdp_pwaudio* a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	a->on_samples = on_samples;
	a->user = user;

	pw_init(NULL, NULL); /* idempotent; the video capture may have called it already */

	a->loop = pw_thread_loop_new("wayrdp-audio", NULL);
	if (!a->loop)
		goto fail;

	/* STREAM_CAPTURE_SINK=true connects an input stream to the default sink's monitor,
	 * i.e. the mix of everything currently playing on the session. */
	struct pw_properties* props =
	    pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
	                      PW_KEY_MEDIA_ROLE, "Music", PW_KEY_STREAM_CAPTURE_SINK, "true",
	                      PW_KEY_NODE_NAME, "wayrdp", PW_KEY_APP_NAME, "wayrdp",
	                      /* Ask for a fixed ~10 ms quantum so on_process delivers small, regular
	                       * buffers — keeps RDPSND latency low and the cadence steady. */
	                      PW_KEY_NODE_LATENCY, "441/44100", NULL);

	a->stream = pw_stream_new_simple(pw_thread_loop_get_loop(a->loop), "wayrdp-audio-capture", props,
	                                 &stream_events, a);
	if (!a->stream)
		goto fail;

	uint8_t                buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16_LE,
	                                                         .rate = 44100, .channels = 2);
	const struct spa_pod* params[1] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info) };

	if (pw_stream_connect(a->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
	                      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, 1) < 0)
		goto fail;

	if (pw_thread_loop_start(a->loop) < 0)
		goto fail;

	wlog_info("audio: capturing the session output (sink monitor) at 44100/16/stereo");
	return a;

fail:
	wlog_warn("audio: PipeWire monitor capture unavailable");
	wayrdp_pwaudio_close(a);
	return NULL;
}

void wayrdp_pwaudio_close(wayrdp_pwaudio* a)
{
	if (!a)
		return;
	if (a->loop)
		pw_thread_loop_stop(a->loop);
	if (a->stream)
		pw_stream_destroy(a->stream);
	if (a->loop)
		pw_thread_loop_destroy(a->loop);
	free(a);
}
