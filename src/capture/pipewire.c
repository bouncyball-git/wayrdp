#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

#include "../log.h"
#include "pipewire.h"

struct wayrdp_pw
{
	struct pw_thread_loop* loop;
	struct pw_context*     context;
	struct pw_core*        core;
	struct pw_stream*      stream;
	struct spa_hook        stream_listener;

	int width, height, stride;
	int have_format;
	int have_frame;
	int errored;

	uint8_t* frame; /* latest frame, owned copy (written by pw thread) */
	size_t   frame_cap;
	uint64_t seq;          /* bumped on every new frame */
	uint64_t last_grab_seq; /* seq of the last frame returned by grab() */

	uint8_t* out; /* stable buffer returned by grab() */
	size_t   out_cap;

	pthread_mutex_t mu;
};

/* --- stream callbacks (run on the pw thread loop) --- */

static void on_state_changed(void* data, enum pw_stream_state old, enum pw_stream_state state,
                             const char* error)
{
	struct wayrdp_pw* c = data;
	(void)old;
	(void)error;
	if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED)
	{
		pthread_mutex_lock(&c->mu);
		c->errored = 1;
		pthread_mutex_unlock(&c->mu);
		pw_thread_loop_signal(c->loop, false);
	}
}

static void on_param_changed(void* data, uint32_t id, const struct spa_pod* param)
{
	struct wayrdp_pw* c = data;
	if (param == NULL || id != SPA_PARAM_Format)
		return;

	uint32_t mtype, msubtype;
	if (spa_format_parse(param, &mtype, &msubtype) < 0)
		return;
	if (mtype != SPA_MEDIA_TYPE_video || msubtype != SPA_MEDIA_SUBTYPE_raw)
		return;

	struct spa_video_info_raw info;
	spa_zero(info);
	if (spa_format_video_raw_parse(param, &info) < 0)
		return;

	pthread_mutex_lock(&c->mu);
	c->width = info.size.width;
	c->height = info.size.height;
	c->have_format = 1;
	pthread_mutex_unlock(&c->mu);
	pw_thread_loop_signal(c->loop, false);
}

static void on_process(void* data)
{
	struct wayrdp_pw* c = data;
	struct pw_buffer* b = pw_stream_dequeue_buffer(c->stream);
	if (b == NULL)
		return;
	struct spa_buffer* buf = b->buffer;
	struct spa_data*   d = &buf->datas[0];
	if (d->data != NULL && d->chunk != NULL && d->chunk->size > 0)
	{
		uint32_t stride = d->chunk->stride;
		uint32_t size = d->chunk->size;
		pthread_mutex_lock(&c->mu);
		if (c->frame_cap < size)
		{
			free(c->frame);
			c->frame = malloc(size);
			c->frame_cap = c->frame ? size : 0;
		}
		if (c->frame)
		{
			memcpy(c->frame, d->data, size);
			c->stride = stride;
			c->have_frame = 1;
			c->seq++;
		}
		pthread_mutex_unlock(&c->mu);
		pw_thread_loop_signal(c->loop, false);
	}
	pw_stream_queue_buffer(c->stream, b);
}

static const struct pw_stream_events stream_events = {
	.version = PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state_changed,
	.param_changed = on_param_changed,
	.process = on_process,
};

/* EnumFormat param: 32-bit packed BGRx/BGRA, any size, any rate. */
static struct spa_pod* build_format(struct spa_pod_builder* b)
{
	return spa_pod_builder_add_object(
	    b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
	    SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
	    SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
	    SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
	                           SPA_VIDEO_FORMAT_BGRA),
	    SPA_FORMAT_VIDEO_size,
	    SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1920, 1080), &SPA_RECTANGLE(1, 1),
	                                   &SPA_RECTANGLE(8192, 8192)),
	    SPA_FORMAT_VIDEO_framerate,
	    SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(60, 1), &SPA_FRACTION(0, 1),
	                                  &SPA_FRACTION(240, 1)));
}

static pthread_once_t g_pw_once = PTHREAD_ONCE_INIT;

static void pw_init_once(void)
{
	pw_init(NULL, NULL);
}

/* Block (up to timeout_ms) until the first frame is copied.
 * Returns 1 on success, 0 on timeout, -1 on stream error. */
static int pw_wait_ready(struct wayrdp_pw* c, int timeout_ms)
{
	int ret = 0;
	pw_thread_loop_lock(c->loop);
	for (int waited = 0; waited < timeout_ms; waited += 50)
	{
		if (c->errored)
		{
			ret = -1;
			break;
		}
		if (c->have_frame)
		{
			ret = 1;
			break;
		}
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 50 * 1000000L;
		if (ts.tv_nsec >= 1000000000L)
		{
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		pw_thread_loop_timed_wait_full(c->loop, &ts);
	}
	pw_thread_loop_unlock(c->loop);
	return ret;
}

wayrdp_pw* wayrdp_pw_open(int fd, uint32_t node_id)
{
	pthread_once(&g_pw_once, pw_init_once);

	struct wayrdp_pw* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	pthread_mutex_init(&c->mu, NULL);

	c->loop = pw_thread_loop_new("wayrdp-pwcap", NULL);
	if (!c->loop)
	{
		free(c);
		return NULL;
	}

	pw_thread_loop_lock(c->loop);

	c->context = pw_context_new(pw_thread_loop_get_loop(c->loop), NULL, 0);
	if (!c->context)
		goto fail;

	c->core = pw_context_connect_fd(c->context, fd, NULL, 0);
	if (!c->core)
		goto fail;

	struct pw_properties* props =
	    pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
	                      PW_KEY_MEDIA_ROLE, "Screen", NULL);
	c->stream = pw_stream_new(c->core, "wayrdp-capture", props);
	if (!c->stream)
		goto fail;

	pw_stream_add_listener(c->stream, &c->stream_listener, &stream_events, c);

	uint8_t                 buffer[1024];
	struct spa_pod_builder  pb = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod*   params[1];
	params[0] = build_format(&pb);

	if (pw_stream_connect(c->stream, SPA_DIRECTION_INPUT, node_id,
	                      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, 1) < 0)
		goto fail;

	pw_thread_loop_unlock(c->loop);

	if (pw_thread_loop_start(c->loop) < 0)
	{
		pw_thread_loop_lock(c->loop);
		goto fail;
	}

	switch (pw_wait_ready(c, 5000))
	{
		case 1:
			break;
		case 0:
			wlog_error("pipewire: timed out waiting for first frame (node %u)", node_id);
			wayrdp_pw_close(c);
			return NULL;
		default:
			wlog_error("pipewire: stream errored (node %u)", node_id);
			wayrdp_pw_close(c);
			return NULL;
	}
	return c;

fail:
	pw_thread_loop_unlock(c->loop);
	if (c->stream)
		pw_stream_destroy(c->stream);
	if (c->context)
		pw_context_destroy(c->context);
	if (c->loop)
		pw_thread_loop_destroy(c->loop);
	pthread_mutex_destroy(&c->mu);
	free(c);
	return NULL;
}

void wayrdp_pw_dims(struct wayrdp_pw* c, int* w, int* h, int* stride)
{
	pthread_mutex_lock(&c->mu);
	*w = c->width;
	*h = c->height;
	*stride = c->stride;
	pthread_mutex_unlock(&c->mu);
}

int wayrdp_pw_grab(struct wayrdp_pw* c, const uint8_t** bgrx, int* stride)
{
	int rc;
	pthread_mutex_lock(&c->mu);
	if (c->errored)
	{
		rc = -1;
	}
	else if (!c->have_frame || c->seq == c->last_grab_seq)
	{
		rc = 1; /* no frame, or no new frame since the last grab */
	}
	else
	{
		c->last_grab_seq = c->seq;
		size_t need = (size_t)c->stride * c->height;
		if (c->out_cap < need)
		{
			uint8_t* nb = realloc(c->out, need);
			if (!nb)
			{
				pthread_mutex_unlock(&c->mu);
				return -1;
			}
			c->out = nb;
			c->out_cap = need;
		}
		memcpy(c->out, c->frame, need);
		*bgrx = c->out;
		*stride = c->stride;
		rc = 0;
	}
	pthread_mutex_unlock(&c->mu);
	return rc;
}

void wayrdp_pw_close(struct wayrdp_pw* c)
{
	if (!c)
		return;
	if (c->loop)
		pw_thread_loop_stop(c->loop);
	if (c->stream)
		pw_stream_destroy(c->stream);
	if (c->context)
		pw_context_destroy(c->context);
	if (c->loop)
		pw_thread_loop_destroy(c->loop);
	free(c->frame);
	free(c->out);
	pthread_mutex_destroy(&c->mu);
	free(c);
}
