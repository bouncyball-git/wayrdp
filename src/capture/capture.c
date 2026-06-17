#include <stdlib.h>

#include "../log.h"
#include "capture.h"
#include "pipewire.h"
#include "portal.h"

/* Orchestrates the Wayland capture subsystem: the portal control plane hands us
 * a PipeWire fd + node id + output geometry; the PipeWire data plane turns that
 * into BGRx frames. See docs/PLAN.md §5/§6. */
struct wayrdp_capture
{
	wayrdp_portal*      portal;
	wayrdp_pw*          pw;
	wayrdp_capture_info info;
};

wayrdp_capture* wayrdp_capture_open(const char* restore_token_path)
{
	struct wayrdp_capture* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	wayrdp_portal_stream st = { 0 };
	/* METADATA cursor mode: cursor stays out of the captured frame (no damage on
	 * mouse move) and arrives as SPA_META_Cursor, which we forward as RDP pointer
	 * updates so touch clients see it. Compositors lacking it fall back gracefully. */
	c->portal = wayrdp_portal_open(restore_token_path, WAYRDP_CURSOR_METADATA, &st);
	if (!c->portal)
	{
		free(c);
		return NULL;
	}

	/* fd ownership now passes to PipeWire. */
	c->pw = wayrdp_pw_open(st.fd, st.node_id);
	if (!c->pw)
	{
		wlog_error("capture: PipeWire attach failed (node %u)", st.node_id);
		wayrdp_portal_close(c->portal);
		free(c);
		return NULL;
	}

	int w = 0, h = 0, stride = 0;
	wayrdp_pw_dims(c->pw, &w, &h, &stride);
	c->info.width = w;
	c->info.height = h;
	c->info.origin_x = st.have_geom ? st.x : 0;
	c->info.origin_y = st.have_geom ? st.y : 0;
	c->info.log_w = st.w ? st.w : w;
	c->info.log_h = st.h ? st.h : h;

	wlog_info("capture: %dx%d stride=%d; output origin (%d,%d) logical %dx%d%s", w, h, stride,
	          c->info.origin_x, c->info.origin_y, c->info.log_w, c->info.log_h,
	          st.have_geom ? "" : " (no portal geometry)");
	return c;
}

void wayrdp_capture_info_get(wayrdp_capture* c, wayrdp_capture_info* info)
{
	*info = c->info;
}

int wayrdp_capture_grab(wayrdp_capture* c, const uint8_t** bgrx, int* stride)
{
	int rc = wayrdp_pw_grab(c->pw, bgrx, stride);
	if (rc == 0)
	{
		int w = 0, h = 0, s = 0;
		wayrdp_pw_dims(c->pw, &w, &h, &s);
		c->info.width = w;
		c->info.height = h;
	}
	return rc;
}

int wayrdp_capture_damage(wayrdp_capture* c, wayrdp_rect* out, int max, int* full)
{
	return wayrdp_pw_damage(c->pw, out, max, full);
}

void wayrdp_capture_request_full(wayrdp_capture* c)
{
	wayrdp_pw_request_full(c->pw);
}

void wayrdp_capture_redeliver(wayrdp_capture* c)
{
	wayrdp_pw_redeliver(c->pw);
}

void wayrdp_capture_set_active(wayrdp_capture* c, int active)
{
	if (c && c->pw)
		wayrdp_pw_set_active(c->pw, active);
}

void wayrdp_capture_cursor(wayrdp_capture* c, wayrdp_cursor_state* out)
{
	wayrdp_pw_cursor(c->pw, out);
}

int wayrdp_capture_cursor_shape(wayrdp_capture* c, uint8_t* dst, int dst_cap)
{
	return wayrdp_pw_cursor_shape(c->pw, dst, dst_cap);
}

void wayrdp_capture_close(wayrdp_capture* c)
{
	if (!c)
		return;
	if (c->pw)
		wayrdp_pw_close(c->pw);
	if (c->portal)
		wayrdp_portal_close(c->portal);
	free(c);
}
