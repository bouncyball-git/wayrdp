#define _GNU_SOURCE /* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wayland-client.h>

#include "../log.h"
#include "ext-data-control-v1-client-protocol.h"
#include "wlclip.h"

#define WLCLIP_MAX_MIME 32
#define WLCLIP_READ_CAP (16 * 1024 * 1024) /* refuse pathological clipboard payloads */

/* Per data-offer scratch: the MIME types the compositor advertises for it, in
 * arrival order, owned via the offer's wl user-data. */
typedef struct
{
	char* mimes[WLCLIP_MAX_MIME];
	int   n;
} offer_data;

struct wayrdp_wlclip
{
	struct wl_display*                    dpy;
	struct wl_registry*                   reg;
	struct ext_data_control_manager_v1*   mgr;
	struct wl_seat*                       seat;
	struct ext_data_control_device_v1*    dev;
	struct ext_data_control_offer_v1*     sel;  /* current foreign selection offer (for read) */
	struct ext_data_control_source_v1*    src;  /* our offered selection (for client→local) */
	wayrdp_wlclip_callbacks               cb;
	void*                                 user;
};

/* ---- offer ---- */

static void offer_handle_offer(void* data, struct ext_data_control_offer_v1* offer,
                               const char* mime_type)
{
	(void)offer;
	offer_data* od = data;
	if (od && od->n < WLCLIP_MAX_MIME && mime_type)
		od->mimes[od->n++] = strdup(mime_type);
}

static const struct ext_data_control_offer_v1_listener offer_listener = {
	.offer = offer_handle_offer,
};

static void offer_destroy(struct ext_data_control_offer_v1* offer)
{
	if (!offer)
		return;
	offer_data* od = ext_data_control_offer_v1_get_user_data(offer);
	if (od)
	{
		for (int i = 0; i < od->n; i++)
			free(od->mimes[i]);
		free(od);
	}
	ext_data_control_offer_v1_destroy(offer);
}

/* ---- device ---- */

static void device_handle_data_offer(void* data, struct ext_data_control_device_v1* dev,
                                     struct ext_data_control_offer_v1* offer)
{
	(void)data;
	(void)dev;
	offer_data* od = calloc(1, sizeof(*od));
	ext_data_control_offer_v1_set_user_data(offer, od);
	ext_data_control_offer_v1_add_listener(offer, &offer_listener, od);
}

static void device_handle_selection(void* data, struct ext_data_control_device_v1* dev,
                                     struct ext_data_control_offer_v1* offer)
{
	(void)dev;
	wayrdp_wlclip* w = data;
	if (w->sel && w->sel != offer)
		offer_destroy(w->sel);
	w->sel = offer;

	if (!offer)
	{
		if (w->cb.on_selection)
			w->cb.on_selection(w->user, NULL, 0);
		return;
	}
	offer_data* od = ext_data_control_offer_v1_get_user_data(offer);
	if (w->cb.on_selection && od)
		w->cb.on_selection(w->user, (const char* const*)od->mimes, od->n);
}

static void device_handle_finished(void* data, struct ext_data_control_device_v1* dev)
{
	(void)dev;
	wayrdp_wlclip* w = data;
	if (w->sel)
	{
		offer_destroy(w->sel);
		w->sel = NULL;
	}
}

static void device_handle_primary_selection(void* data, struct ext_data_control_device_v1* dev,
                                             struct ext_data_control_offer_v1* offer)
{
	(void)data;
	(void)dev;
	/* We mirror the clipboard selection only, not the X11-style primary selection. */
	if (offer)
		offer_destroy(offer);
}

static const struct ext_data_control_device_v1_listener device_listener = {
	.data_offer = device_handle_data_offer,
	.selection = device_handle_selection,
	.finished = device_handle_finished,
	.primary_selection = device_handle_primary_selection,
};

/* ---- our source (client → local paste) ---- */

static void source_handle_send(void* data, struct ext_data_control_source_v1* source,
                               const char* mime_type, int32_t fd)
{
	(void)source;
	wayrdp_wlclip* w = data;
	if (w->cb.on_send)
		w->cb.on_send(w->user, mime_type, fd); /* callee owns fd */
	else
		close(fd);
}

static void source_handle_cancelled(void* data, struct ext_data_control_source_v1* source)
{
	wayrdp_wlclip* w = data;
	if (w->src == source)
		w->src = NULL;
	ext_data_control_source_v1_destroy(source);
	if (w->cb.on_cancelled)
		w->cb.on_cancelled(w->user);
}

static const struct ext_data_control_source_v1_listener source_listener = {
	.send = source_handle_send,
	.cancelled = source_handle_cancelled,
};

/* ---- registry ---- */

static void registry_global(void* data, struct wl_registry* reg, uint32_t name,
                            const char* interface, uint32_t version)
{
	wayrdp_wlclip* w = data;
	if (strcmp(interface, ext_data_control_manager_v1_interface.name) == 0)
		w->mgr = wl_registry_bind(reg, name, &ext_data_control_manager_v1_interface, 1);
	else if (strcmp(interface, wl_seat_interface.name) == 0 && !w->seat)
		w->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 2 ? version : 2);
}

static void registry_global_remove(void* data, struct wl_registry* reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- public ---- */

wayrdp_wlclip* wayrdp_wlclip_open(const wayrdp_wlclip_callbacks* cb, void* user)
{
	wayrdp_wlclip* w = calloc(1, sizeof(*w));
	if (!w)
		return NULL;
	w->cb = *cb;
	w->user = user;

	w->dpy = wl_display_connect(NULL);
	if (!w->dpy)
	{
		wlog_warn("clipboard: no Wayland display ($WAYLAND_DISPLAY) — clipboard disabled");
		free(w);
		return NULL;
	}
	w->reg = wl_display_get_registry(w->dpy);
	wl_registry_add_listener(w->reg, &registry_listener, w);
	wl_display_roundtrip(w->dpy); /* fill mgr + seat */

	if (!w->mgr || !w->seat)
	{
		wlog_warn("clipboard: ext_data_control_manager_v1 not available — clipboard disabled");
		wayrdp_wlclip_close(w);
		return NULL;
	}
	w->dev = ext_data_control_manager_v1_get_data_device(w->mgr, w->seat);
	ext_data_control_device_v1_add_listener(w->dev, &device_listener, w);
	wl_display_roundtrip(w->dpy); /* deliver the initial selection state */
	wlog_info("clipboard: Wayland ext-data-control connected");
	return w;
}

int wayrdp_wlclip_fd(wayrdp_wlclip* w)
{
	return w ? wl_display_get_fd(w->dpy) : -1;
}

int wayrdp_wlclip_dispatch(wayrdp_wlclip* w)
{
	if (!w)
		return -1;
	/* Dispatch anything already queued, then read new events only if the fd is
	 * actually readable — wl_display_dispatch() would otherwise block, stalling the
	 * peer loop (we are pumped every tick, not just when the fd signals). */
	if (wl_display_dispatch_pending(w->dpy) < 0)
		return -1;
	struct pollfd pfd = { .fd = wl_display_get_fd(w->dpy), .events = POLLIN };
	if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
	{
		if (wl_display_dispatch(w->dpy) < 0)
			return -1;
	}
	return (wl_display_flush(w->dpy) < 0 && errno != EAGAIN) ? -1 : 0;
}

int wayrdp_wlclip_read(wayrdp_wlclip* w, const char* mime, uint8_t** out, size_t* len)
{
	if (!w || !w->sel || !mime)
		return -1;
	int fds[2];
	if (pipe2(fds, O_CLOEXEC) != 0)
		return -1;

	ext_data_control_offer_v1_receive(w->sel, mime, fds[1]);
	wl_display_flush(w->dpy);
	close(fds[1]); /* the owner holds the write end now */

	size_t   cap = 64 * 1024, n = 0;
	uint8_t* buf = malloc(cap);
	if (!buf)
	{
		close(fds[0]);
		return -1;
	}
	for (;;)
	{
		/* Bounded wait so a stuck/absent clipboard owner can't freeze the peer loop. */
		struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
		int           pr = poll(&pfd, 1, 2000);
		if (pr == 0)
		{
			wlog_warn("clipboard: read timed out waiting for '%s'", mime);
			break;
		}
		if (pr < 0 && errno == EINTR)
			continue;
		if (pr < 0)
			break;
		if (n == cap)
		{
			if (cap >= WLCLIP_READ_CAP)
			{
				wlog_warn("clipboard: read exceeded %d bytes — truncating", WLCLIP_READ_CAP);
				break;
			}
			cap *= 2;
			uint8_t* nb = realloc(buf, cap);
			if (!nb)
			{
				free(buf);
				close(fds[0]);
				return -1;
			}
			buf = nb;
		}
		ssize_t r = read(fds[0], buf + n, cap - n);
		if (r < 0)
		{
			if (errno == EINTR)
				continue;
			free(buf);
			close(fds[0]);
			return -1;
		}
		if (r == 0)
			break;
		n += (size_t)r;
	}
	close(fds[0]);
	*out = buf;
	*len = n;
	return 0;
}

int wayrdp_wlclip_offer(wayrdp_wlclip* w, const char* const* mimes, int n)
{
	if (!w || !w->mgr || !w->dev)
		return -1;
	if (w->src)
	{
		ext_data_control_source_v1_destroy(w->src);
		w->src = NULL;
	}
	w->src = ext_data_control_manager_v1_create_data_source(w->mgr);
	if (!w->src)
		return -1;
	ext_data_control_source_v1_add_listener(w->src, &source_listener, w);
	for (int i = 0; i < n; i++)
		ext_data_control_source_v1_offer(w->src, mimes[i]);
	ext_data_control_device_v1_set_selection(w->dev, w->src);
	wl_display_flush(w->dpy);
	return 0;
}

void wayrdp_wlclip_close(wayrdp_wlclip* w)
{
	if (!w)
		return;
	if (w->sel)
		offer_destroy(w->sel);
	if (w->src)
		ext_data_control_source_v1_destroy(w->src);
	if (w->dev)
		ext_data_control_device_v1_destroy(w->dev);
	if (w->mgr)
		ext_data_control_manager_v1_destroy(w->mgr);
	if (w->seat)
		wl_seat_destroy(w->seat);
	if (w->reg)
		wl_registry_destroy(w->reg);
	if (w->dpy)
		wl_display_disconnect(w->dpy);
	free(w);
}
