#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>

#include "../encode/damage.h" /* wayrdp_rect */
#include "../log.h"
#include "pipewire.h"

/* Max accumulated damage rects between grabs before we collapse to a full repaint. */
#define WAYRDP_PW_MAX_DAMAGE 64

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

	/* Double buffer (ping-pong). The pw thread always writes the buffer the
	 * consumer is NOT holding, so grab() returns a stable pointer with no copy.
	 * Relies on a single consumer (enforced by the single-active session model). */
	uint8_t* buf[2];
	size_t   buf_cap[2];
	int      hold_idx;     /* buffer the consumer currently holds */
	int      ready_idx;    /* buffer with the latest complete frame, or -1 */
	int      ready_stride; /* stride of the ready frame */

	uint64_t seq;           /* bumped on every new frame */
	uint64_t last_grab_seq; /* seq of the last frame returned by grab() */
	int      force_full;    /* one-shot: next grab returns the current buffer as a
	                         * full-surface frame even if seq is unchanged (a new
	                         * consumer connecting onto an idle, undamaged screen). */
	int      redeliver;     /* one-shot: next grab re-returns the current buffer even if
	                         * seq is unchanged, WITHOUT forcing full damage — the consumer
	                         * supplies the region (client RefreshRect on a static screen). */

	/* Compositor damage (SPA_META_VideoDamage) accumulated across buffers since the
	 * last grab — so a consumer that skips intermediate buffers under flow control
	 * still gets every changed region. `full` means repaint the whole surface (first
	 * frame, no damage meta, or overflow). `grab_*` is the snapshot for the last
	 * grab (consumer-thread-only; no lock needed). */
	wayrdp_rect dmg[WAYRDP_PW_MAX_DAMAGE];
	int         dmg_n;
	int         dmg_full;
	wayrdp_rect grab_dmg[WAYRDP_PW_MAX_DAMAGE];
	int         grab_dmg_n;
	int         grab_dmg_full;

	/* Cursor (SPA_META_Cursor), mutex-guarded. The compositor reports position every
	 * buffer and a new shape bitmap only when it changes (keyed by spa id). We store
	 * the latest position and the converted BGRA shape; the consumer (peer) forwards
	 * them as RDP pointer updates. cur_pos_seq bumps on move, cur_shape_seq on reshape
	 * so the peer can detect each without holding the lock while it sends. */
	int      cur_present;    /* a cursor has been seen at least once */
	int      cur_x, cur_y;   /* position in capture pixels */
	int      cur_hx, cur_hy; /* hotspot within the shape */
	int      cur_w, cur_h;   /* shape dimensions */
	uint64_t cur_shape_hash; /* hash of the current shape bitmap (change detection) */
	uint64_t cur_pos_seq;    /* bumps whenever position changes */
	uint64_t cur_shape_seq;  /* bumps whenever the shape bitmap changes */
	uint8_t* cur_bgra;      /* current shape, BGRA top-down, cur_w*cur_h*4 */
	size_t   cur_bgra_cap;

	pthread_mutex_t mu;
};

/* Convert one row-major cursor bitmap of `fmt` into packed BGRA (the order RDP's
 * 32bpp color pointer wants, little-endian B,G,R,A). Returns 0 on success. */
static int cursor_to_bgra(struct wayrdp_pw* c, uint32_t fmt, int w, int h, int src_stride,
                          const uint8_t* src)
{
	const size_t need = (size_t)w * h * 4;
	if (c->cur_bgra_cap < need)
	{
		uint8_t* nb = realloc(c->cur_bgra, need);
		if (!nb)
			return -1;
		c->cur_bgra = nb;
		c->cur_bgra_cap = need;
	}
	for (int y = 0; y < h; y++)
	{
		const uint8_t* s = src + (size_t)y * src_stride;
		uint8_t*       d = c->cur_bgra + (size_t)y * w * 4;
		for (int x = 0; x < w; x++, s += 4, d += 4)
		{
			uint8_t r, g, b, a;
			switch (fmt)
			{
				case SPA_VIDEO_FORMAT_RGBA: r = s[0], g = s[1], b = s[2], a = s[3]; break;
				case SPA_VIDEO_FORMAT_ARGB: a = s[0], r = s[1], g = s[2], b = s[3]; break;
				case SPA_VIDEO_FORMAT_ABGR: a = s[0], b = s[1], g = s[2], r = s[3]; break;
				case SPA_VIDEO_FORMAT_BGRA:
				default: b = s[0], g = s[1], r = s[2], a = s[3]; break;
			}
			d[0] = b, d[1] = g, d[2] = r, d[3] = a;
		}
	}
	return 0;
}

/* Read SPA_META_Cursor from the buffer and update the stored cursor state. Called
 * under mu, on every buffer (even unchanged frames) so pointer moves stay live. */
static void cursor_update(struct wayrdp_pw* c, struct spa_buffer* buf)
{
	struct spa_meta_cursor* mc = spa_buffer_find_meta_data(buf, SPA_META_Cursor, sizeof(*mc));
	if (!mc || !spa_meta_cursor_is_valid(mc))
		return; /* id 0 == no new cursor data this buffer; keep prior state */

	c->cur_present = 1;
	if (mc->position.x != c->cur_x || mc->position.y != c->cur_y)
	{
		c->cur_x = mc->position.x;
		c->cur_y = mc->position.y;
		c->cur_pos_seq++;
	}

	if (mc->bitmap_offset < sizeof(*mc))
		return; /* no new bitmap this buffer */
	struct spa_meta_bitmap* bm = SPA_PTROFF(mc, mc->bitmap_offset, struct spa_meta_bitmap);
	if (!spa_meta_bitmap_is_valid(bm) || bm->size.width == 0 || bm->size.height == 0)
		return;

	/* Detect a real shape change by hashing the bitmap (+ dims). We must NOT gate on
	 * the spa cursor `id` — kwin keeps it constant and signals a new shape only via the
	 * bitmap, so an id check would freeze the cursor on the first shape ever seen. The
	 * hash also dedups a chatty compositor that re-attaches the same bitmap each frame. */
	const int      bw = (int)bm->size.width, bh = (int)bm->size.height;
	const uint8_t* pix = SPA_PTROFF(bm, bm->offset, const uint8_t);
	uint64_t       hash = 1469598103934665603ULL; /* FNV-1a */
	hash = (hash ^ (uint64_t)((bw << 16) ^ bh)) * 1099511628211ULL;
	for (int y = 0; y < bh; y++)
	{
		const uint8_t* row = pix + (size_t)y * bm->stride;
		for (int i = 0; i < bw * 4; i++)
			hash = (hash ^ row[i]) * 1099511628211ULL;
	}
	if (hash == c->cur_shape_hash && c->cur_shape_seq != 0)
		return; /* identical shape we already have */

	if (cursor_to_bgra(c, bm->format, bw, bh, bm->stride, pix) == 0)
	{
		c->cur_w = bw;
		c->cur_h = bh;
		c->cur_hx = mc->hotspot.x;
		c->cur_hy = mc->hotspot.y;
		c->cur_shape_hash = hash;
		c->cur_shape_seq++;
	}
}

/* Accumulate one (clamped, deduped) damage rect. Called under mu. */
static void dmg_add(struct wayrdp_pw* c, int x, int y, int w, int h)
{
	if (c->dmg_full)
		return;
	if (x < 0)
	{
		w += x;
		x = 0;
	}
	if (y < 0)
	{
		h += y;
		y = 0;
	}
	if (x + w > c->width)
		w = c->width - x;
	if (y + h > c->height)
		h = c->height - y;
	if (w <= 0 || h <= 0)
		return;
	for (int i = 0; i < c->dmg_n; i++)
		if (c->dmg[i].x == x && c->dmg[i].y == y && c->dmg[i].w == w && c->dmg[i].h == h)
			return; /* duplicate from an earlier buffer */
	if (c->dmg_n >= WAYRDP_PW_MAX_DAMAGE)
	{
		c->dmg_full = 1; /* too fragmented — repaint whole surface */
		return;
	}
	c->dmg[c->dmg_n++] = (wayrdp_rect){ .x = x, .y = y, .w = w, .h = h };
}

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

	/* Ask the compositor to tag each buffer with damage regions. A re-sent but
	 * unchanged frame then carries empty damage, which on_process skips — so a
	 * static screen produces no work and no traffic. Best-effort: compositors that
	 * don't supply it just deliver every frame (on_process handles both). */
	uint8_t                metabuf[512];
	struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(metabuf, sizeof(metabuf));
	const struct spa_pod*  metas[2];
	metas[0] = spa_pod_builder_add_object(
	    &pb, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
	    SPA_POD_Id(SPA_META_VideoDamage), SPA_PARAM_META_size,
	    SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * 16,
	                             sizeof(struct spa_meta_region) * 1,
	                             sizeof(struct spa_meta_region) * 16));
	/* Cursor metadata: header + bitmap header + room for a large (HiDPI) cursor. */
	metas[1] = spa_pod_builder_add_object(
	    &pb, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
	    SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
	    SPA_POD_Int((int)(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) +
	                      256 * 256 * 4)));
	pw_stream_update_params(c->stream, metas, 2);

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
	if (d->data == NULL || d->chunk == NULL || d->chunk->size == 0)
	{
		pw_stream_queue_buffer(c->stream, b);
		return;
	}

	struct spa_meta* meta = spa_buffer_find_meta(buf, SPA_META_VideoDamage);

	pthread_mutex_lock(&c->mu);
	cursor_update(c, buf); /* track the pointer even on otherwise-unchanged frames */
	const int first = !c->have_frame;
	int       damaged;
	if (!meta)
	{
		damaged = 1; /* no damage meta from the compositor → assume full change */
		c->dmg_full = 1;
	}
	else
	{
		damaged = 0;
		struct spa_meta_region* r;
		spa_meta_for_each(r, meta)
		{
			if (!spa_meta_region_is_valid(r))
				break; /* invalid entry marks end of the damage list */
			damaged = 1;
			dmg_add(c, r->region.position.x, r->region.position.y, (int)r->region.size.width,
			        (int)r->region.size.height);
		}
	}
	if (first)
		c->dmg_full = 1; /* first frame is a full paint */

	/* Re-sent unchanged frame (empty damage): drop it — no copy, no seq bump, so the
	 * consumer's grab returns "no new frame" and a static screen is silent. */
	if (!damaged && !first)
	{
		pthread_mutex_unlock(&c->mu);
		pw_stream_queue_buffer(c->stream, b);
		return;
	}

	const uint32_t stride = d->chunk->stride;
	const uint32_t size = d->chunk->size;
	const int      w = 1 - c->hold_idx; /* the buffer the consumer isn't holding */
	if (c->buf_cap[w] < size)
	{
		uint8_t* nb = realloc(c->buf[w], size);
		if (nb)
		{
			c->buf[w] = nb;
			c->buf_cap[w] = size;
		}
	}
	if (c->buf_cap[w] >= size && c->buf[w])
	{
		memcpy(c->buf[w], d->data, size);
		c->ready_idx = w;
		c->ready_stride = (int)stride;
		c->stride = (int)stride;
		c->have_frame = 1;
		c->seq++;
	}
	pthread_mutex_unlock(&c->mu);
	pw_thread_loop_signal(c->loop, false);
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

	/* We own `fd` until pw_context_connect_fd consumes it; close it on any path
	 * that bails out before then, so it never leaks. */
	bool fd_consumed = false;

	struct wayrdp_pw* c = calloc(1, sizeof(*c));
	if (!c)
	{
		close(fd);
		return NULL;
	}
	pthread_mutex_init(&c->mu, NULL);

	c->loop = pw_thread_loop_new("wayrdp-pwcap", NULL);
	if (!c->loop)
	{
		close(fd);
		free(c);
		return NULL;
	}

	pw_thread_loop_lock(c->loop);

	c->context = pw_context_new(pw_thread_loop_get_loop(c->loop), NULL, 0);
	if (!c->context)
		goto fail;

	fd_consumed = true; /* pw_context_connect_fd takes ownership of fd (even on error) */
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
	if (!fd_consumed)
		close(fd); /* pw never took the fd → close it here */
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
	else if (!c->have_frame ||
	         (c->seq == c->last_grab_seq && !c->force_full && !c->redeliver))
	{
		rc = 1; /* no frame, or no new frame since the last grab */
	}
	else
	{
		/* Hand the consumer the ready buffer (no copy). The pw thread will now
		 * write the OTHER buffer (1 - hold_idx), so this one stays stable until
		 * the next grab. */
		c->last_grab_seq = c->seq;
		c->hold_idx = c->ready_idx;
		*bgrx = c->buf[c->hold_idx];
		*stride = c->ready_stride;
		/* A forced grab repaints the whole surface (the seq may be unchanged, so
		 * the accumulated damage doesn't describe what the new consumer needs). */
		if (c->force_full)
		{
			c->dmg_full = 1;
			c->force_full = 0;
		}
		/* A re-deliver (client RefreshRect) hands back the current buffer without
		 * forcing full damage — the consumer adds the requested region itself. */
		c->redeliver = 0;
		/* Snapshot the damage accumulated since the last grab, then reset it. */
		c->grab_dmg_full = c->dmg_full;
		c->grab_dmg_n = c->dmg_n;
		for (int i = 0; i < c->dmg_n; i++)
			c->grab_dmg[i] = c->dmg[i];
		c->dmg_n = 0;
		c->dmg_full = 0;
		rc = 0;
	}
	pthread_mutex_unlock(&c->mu);
	return rc;
}

void wayrdp_pw_request_full(struct wayrdp_pw* c)
{
	pthread_mutex_lock(&c->mu);
	c->force_full = 1;
	pthread_mutex_unlock(&c->mu);
}

void wayrdp_pw_redeliver(struct wayrdp_pw* c)
{
	pthread_mutex_lock(&c->mu);
	c->redeliver = 1;
	pthread_mutex_unlock(&c->mu);
}

void wayrdp_pw_cursor(struct wayrdp_pw* c, wayrdp_cursor_state* out)
{
	pthread_mutex_lock(&c->mu);
	out->present = c->cur_present;
	out->x = c->cur_x;
	out->y = c->cur_y;
	out->hot_x = c->cur_hx;
	out->hot_y = c->cur_hy;
	out->width = c->cur_w;
	out->height = c->cur_h;
	out->pos_seq = c->cur_pos_seq;
	out->shape_seq = c->cur_shape_seq;
	pthread_mutex_unlock(&c->mu);
}

int wayrdp_pw_cursor_shape(struct wayrdp_pw* c, uint8_t* dst, int dst_cap)
{
	pthread_mutex_lock(&c->mu);
	const int n = c->cur_w * c->cur_h * 4;
	int       copied = 0;
	if (c->cur_bgra && n > 0 && n <= dst_cap)
	{
		memcpy(dst, c->cur_bgra, (size_t)n);
		copied = n;
	}
	pthread_mutex_unlock(&c->mu);
	return copied;
}

int wayrdp_pw_damage(struct wayrdp_pw* c, wayrdp_rect* out, int max, int* full)
{
	/* Returns the damage rects for the most recent successful grab. Consumer-thread
	 * only (grab and this run on the same thread), so no lock is needed. */
	*full = c->grab_dmg_full;
	int n = c->grab_dmg_n;
	if (n > max)
		n = max;
	for (int i = 0; i < n; i++)
		out[i] = c->grab_dmg[i];
	return n;
}

void wayrdp_pw_set_active(struct wayrdp_pw* c, int active)
{
	if (!c || !c->stream)
		return;
	/* Pause/resume frame production at the source. While inactive the compositor
	 * stops feeding the node — no frames, no encode, no GPU — and KWin drops the
	 * screencast's "recording" indicator and idle inhibit. Resume is immediate (the
	 * format stays negotiated), so a reconnect doesn't pay the portal-restore cost. */
	pw_thread_loop_lock(c->loop);
	pw_stream_set_active(c->stream, active ? true : false);
	pw_thread_loop_unlock(c->loop);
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
	free(c->buf[0]);
	free(c->buf[1]);
	free(c->cur_bgra);
	pthread_mutex_destroy(&c->mu);
	free(c);
}
