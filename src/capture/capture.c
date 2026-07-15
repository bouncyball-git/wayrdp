#include <stdlib.h>
#include <string.h>

#include "../display.h"
#include "../log.h"
#include "../tokenstore.h"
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

/* The user can grant the portal a whole-desktop grab rather than a single output.
 * That has no display uuid, so it is stored under this synthetic key. */
#define WAYRDP_TOKEN_KEY_DESKTOP "full-desktop"

/* Pick which saved token to restore, in priority order: the configured prefer_uuid,
 * then the primary output, then any enabled+connected one, and finally a saved
 * whole-desktop grab. Returns a malloc'd token (caller frees) and sets *chosen to the
 * matched display (NULL for the whole-desktop token, or when nothing is found → the
 * interactive picker). */
static char* pick_restore_token(const char* token_path, const char* prefer_uuid,
                                const wayrdp_display* disp, int nd, const wayrdp_display** chosen)
{
	*chosen = NULL;
	if (!token_path)
		return NULL;
	for (int pass = 0; pass < 3; pass++)
	{
		for (int i = 0; i < nd; i++)
		{
			const wayrdp_display* d = &disp[i];
			if (!d->enabled || !d->connected)
				continue;
			int match = (pass == 0) ? (prefer_uuid && *prefer_uuid && strcmp(d->uuid, prefer_uuid) == 0)
			            : (pass == 1) ? d->primary
			                          : 1;
			if (!match)
				continue;
			char* tok = wayrdp_token_get(token_path, d->uuid);
			if (tok)
			{
				*chosen = d;
				return tok;
			}
		}
	}
	/* No per-display token — fall back to a previously saved whole-desktop grab. */
	return wayrdp_token_get(token_path, WAYRDP_TOKEN_KEY_DESKTOP);
}

/* Bounding box of the enabled outputs (the whole logical desktop). */
static void desktop_bbox(const wayrdp_display* disp, int nd, int* w, int* h)
{
	*w = 0;
	*h = 0;
	for (int i = 0; i < nd; i++)
	{
		if (!disp[i].enabled)
			continue;
		if (disp[i].x + disp[i].w > *w)
			*w = disp[i].x + disp[i].w;
		if (disp[i].y + disp[i].h > *h)
			*h = disp[i].y + disp[i].h;
	}
}

wayrdp_capture* wayrdp_capture_open(const char* token_path, const char* prefer_uuid)
{
	struct wayrdp_capture* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	/* Enumerate displays and choose which one's token to restore (silent), so we
	 * capture the right output and can persist the refreshed token under its uuid. */
	wayrdp_display        disp[WAYRDP_DISPLAY_MAX];
	int                   nd = wayrdp_display_list(disp, WAYRDP_DISPLAY_MAX);
	const wayrdp_display* chosen = NULL;
	char*                 restore_tok =
	    pick_restore_token(token_path, prefer_uuid, disp, nd < 0 ? 0 : nd, &chosen);
	if (chosen)
	{
		char lbl[160];
		wayrdp_display_label(chosen, lbl, sizeof(lbl));
		wlog_info("capture: restoring saved display [%s]", lbl);
	}
	else if (restore_tok)
		wlog_info("capture: restoring saved whole-desktop grab");
	else
		wlog_info("capture: no saved token — interactive selection needed");

	wayrdp_portal_stream st = { 0 };
	/* METADATA cursor mode: cursor stays out of the captured frame (no damage on
	 * mouse move) and arrives as SPA_META_Cursor, which we forward as RDP pointer
	 * updates so touch clients see it. Compositors lacking it fall back gracefully. */
	c->portal = wayrdp_portal_open(restore_tok, WAYRDP_CURSOR_METADATA, &st);
	free(restore_tok);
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

	/* Persist the refreshed restore token. Map the grab to a single display by logical
	 * position (unique per output). If it doesn't match one output but covers the whole
	 * multi-output desktop, it's a whole-desktop grab — record it as such under the
	 * synthetic desktop key rather than mislabelling it as one monitor. */
	if (token_path && st.restore_token[0])
	{
		const wayrdp_display* d = NULL;
		if (st.have_geom)
			for (int i = 0; i < nd; i++)
				if (disp[i].x == st.x && disp[i].y == st.y)
				{
					d = &disp[i];
					break;
				}

		int bw = 0, bh = 0;
		desktop_bbox(disp, nd < 0 ? 0 : nd, &bw, &bh);
		const int spans_desktop = (nd > 1 && bw > 0 && c->info.width == bw && c->info.height == bh);

		char lbl[160];
		if (!d && spans_desktop)
		{
			snprintf(lbl, sizeof(lbl), "Full desktop %dx%d", bw, bh);
			if (wayrdp_token_put(token_path, WAYRDP_TOKEN_KEY_DESKTOP, st.restore_token, lbl) == 0)
				wlog_info("capture: saved restore token for [%s]", lbl);
		}
		else
		{
			if (!d)
				d = chosen; /* portal gave no geometry — assume the output we restored */
			if (d)
			{
				wayrdp_display_label(d, lbl, sizeof(lbl));
				if (wayrdp_token_put(token_path, d->uuid, st.restore_token, lbl) == 0)
					wlog_info("capture: saved restore token for [%s]", lbl);
			}
			else
				wlog_warn("capture: captured output not matched to a display — token not saved");
		}
	}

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
