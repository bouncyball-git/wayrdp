#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/settings.h>

#include <winpr/wtsapi.h>

#include "display.h"
#include "encode/h264.h"
#include "gfx.h"
#include "log.h"

/* When the surface covers the whole multi-output desktop, describe the real monitor
 * layout so a multimon-aware client can map each server screen onto one of its own
 * (per-monitor fullscreen, correct boundaries) instead of seeing one giant screen.
 *
 * The primary keeps its TRUE position: server→client layouts are in surface space
 * (0..w-1), so a centre primary at a non-zero offset is normal — Windows emits
 * exactly this for a centre-primary setup. Only the client→server layout requires the
 * primary at the origin.
 *
 * Returns the monitor count (>1 on success), or 0 to keep the single-monitor layout. */
static UINT32 build_monitor_layout(UINT32 w, UINT32 h, MONITOR_DEF* out, int max)
{
	wayrdp_display disp[WAYRDP_DISPLAY_MAX];
	int            nd = wayrdp_display_list(disp, WAYRDP_DISPLAY_MAX);
	if (nd <= 1)
		return 0;

	/* Only describe a layout when the surface really is the whole desktop bbox. */
	int bw = 0, bh = 0;
	for (int i = 0; i < nd; i++)
	{
		if (!disp[i].enabled)
			continue;
		if (disp[i].x + disp[i].w > bw)
			bw = disp[i].x + disp[i].w;
		if (disp[i].y + disp[i].h > bh)
			bh = disp[i].y + disp[i].h;
	}
	if (bw != (int)w || bh != (int)h)
		return 0; /* single-output grab (or a mismatch) — not a desktop layout */

	UINT32 n = 0;
	for (int i = 0; i < nd && n < (UINT32)max; i++)
	{
		if (!disp[i].enabled)
			continue;
		out[n].left = disp[i].x;
		out[n].top = disp[i].y;
		out[n].right = disp[i].x + disp[i].w - 1; /* inclusive */
		out[n].bottom = disp[i].y + disp[i].h - 1;
		out[n].flags = disp[i].primary ? MONITOR_PRIMARY : 0;
		n++;
	}
	if (n <= 1)
		return 0;

	/* kscreen lists outputs by id, so order the array by position (top, then left) —
	 * deterministic, and matches the physical arrangement. */
	for (UINT32 i = 1; i < n; i++)
	{
		MONITOR_DEF key = out[i];
		UINT32      j = i;
		while (j > 0 && (out[j - 1].top > key.top ||
		                 (out[j - 1].top == key.top && out[j - 1].left > key.left)))
		{
			out[j] = out[j - 1];
			j--;
		}
		out[j] = key;
	}

	/* RDP requires exactly one primary: drop duplicates, and if the compositor
	 * reported none, fall back to the first output. */
	int seen_primary = 0;
	for (UINT32 i = 0; i < n; i++)
	{
		if (!(out[i].flags & MONITOR_PRIMARY))
			continue;
		if (seen_primary)
			out[i].flags &= (UINT32)~MONITOR_PRIMARY;
		else
			seen_primary = 1;
	}
	if (!seen_primary)
		out[0].flags |= MONITOR_PRIMARY;
	return n;
}

/* Fit a srcw x srch view into the size the client asked for via Display Control,
 * PRESERVING ASPECT: we scale down to the largest size that fits, and make that the
 * client desktop. The client then letterboxes a smaller-than-screen desktop itself,
 * so nothing is distorted and nothing needs scrolling. Never upscales. */
static void fit_to_client(const wayrdp_peer_context* ctx, int srcw, int srch, int* tw, int* th)
{
	*tw = srcw;
	*th = srch;
	if (!ctx->respect_client_res || ctx->fit_w <= 0 || ctx->fit_h <= 0)
		return; /* disabled, or the client never asked — stream 1:1 */
	if (srcw <= ctx->fit_w && srch <= ctx->fit_h)
		return; /* already fits */
	/* pick the tighter of the two ratios, in integer math */
	long long byw = (long long)srcw * ctx->fit_h;
	long long byh = (long long)srch * ctx->fit_w;
	if (byh <= byw) /* width-limited */
	{
		*tw = ctx->fit_w;
		*th = (int)((long long)srch * ctx->fit_w / srcw);
	}
	else /* height-limited */
	{
		*th = ctx->fit_h;
		*tw = (int)((long long)srcw * ctx->fit_h / srch);
	}
	if (*tw < 16)
		*tw = 16;
	if (*th < 16)
		*th = 16;
	*tw &= ~1; /* keep it even — H.264 chroma subsampling */
	*th &= ~1;
}

void wayrdp_gfx_set_view(wayrdp_peer_context* ctx, int capw, int caph)
{
	MONITOR_DEF  mons[WAYRDP_DISPLAY_MAX];
	const UINT32 n = build_monitor_layout((UINT32)capw, (UINT32)caph, mons, WAYRDP_DISPLAY_MAX);

	ctx->capture_w = capw; /* host-resize detection compares against this, not the view */
	ctx->capture_h = caph;
	ctx->n_monitors = (n > 1) ? (int)n : 1; /* what Ctrl+Alt+<n> may select */

	/* Crop to a single monitor. */
	if (ctx->view_mode > 0 && n > 1 && ctx->view_mode <= (int)n)
	{
		const MONITOR_DEF* m = &mons[ctx->view_mode - 1];
		const int          mw = m->right - m->left + 1;
		const int          mh = m->bottom - m->top + 1;
		int                tw = mw, th = mh;
		fit_to_client(ctx, mw, mh, &tw, &th);
		ctx->view_x = m->left;
		ctx->view_y = m->top;
		ctx->view_src_w = mw; /* pointer coords map into the monitor, not the scaled size */
		ctx->view_src_h = mh;
		ctx->cap_w = tw; /* the client desktop is what we ENCODE, not the monitor */
		ctx->cap_h = th;
		ctx->surfaces[0] = (wayrdp_surface_region){
			.surface_id = ctx->surface_id, .x = m->left, .y = m->top,
			.w = mw, .h = mh, .tw = tw, .th = th,
		};
		ctx->n_surfaces = 1;
		if (tw != mw || th != mh)
			wlog_info("gfx: view = monitor %d (%d,%d) %dx%d scaled to %dx%d for the client",
			          ctx->view_mode, m->left, m->top, mw, mh, tw, th);
		else
			wlog_info("gfx: view = monitor %d (%d,%d) %dx%d", ctx->view_mode, m->left, m->top, mw,
			          mh);
		return;
	}

	/* Whole desktop: one surface per monitor (idle ones cost no encode), or a single
	 * surface for a single-output grab. */
	ctx->view_mode = 0;
	ctx->view_x = 0;
	ctx->view_y = 0;
	ctx->view_src_w = capw;
	ctx->view_src_h = caph;
	ctx->cap_w = capw;
	ctx->cap_h = caph;
	if (n > 1)
	{
		for (UINT32 i = 0; i < n; i++)
			ctx->surfaces[i] = (wayrdp_surface_region){
				.surface_id = (UINT16)(ctx->surface_id + i),
				.x = mons[i].left,
				.y = mons[i].top,
				.w = mons[i].right - mons[i].left + 1,
				.h = mons[i].bottom - mons[i].top + 1,
				.tw = mons[i].right - mons[i].left + 1, /* 1:1 — see fit_to_client() */
				.th = mons[i].bottom - mons[i].top + 1,
			};
		ctx->n_surfaces = (int)n;
	}
	else
	{
		int tw = capw, th = caph;
		fit_to_client(ctx, capw, caph, &tw, &th);
		ctx->cap_w = tw;
		ctx->cap_h = th;
		ctx->surfaces[0] = (wayrdp_surface_region){
			.surface_id = ctx->surface_id, .x = 0, .y = 0,
			.w = capw, .h = caph, .tw = tw, .th = th,
		};
		ctx->n_surfaces = 1;
	}
	wlog_info("gfx: view = whole desktop %dx%d (%d surface%s)", capw, caph, ctx->n_surfaces,
	          ctx->n_surfaces == 1 ? "" : "s");
}

/* Build the GFX surface(s) after caps are confirmed: ResetGraphics + CreateSurface +
 * MapSurfaceToOutput for the current view. MONITOR_DEF coordinates are inclusive
 * (right = width - 1), matching FreeRDP. */
static BOOL gfx_setup_surface(wayrdp_peer_context* ctx)
{
	RdpgfxServerContext* gfx = ctx->gfx;
	const rdpSettings*   settings = gfx->rdpcontext->settings;
	/* Size the surface to the capture (what we actually encode); fall back to the
	 * client desktop when there is no capture. */
	const UINT32 w = ctx->cap_w > 0 ? (UINT32)ctx->cap_w
	                                : freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	const UINT32 h = ctx->cap_h > 0 ? (UINT32)ctx->cap_h
	                                : freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

	MONITOR_DEF single = {
		.left = 0,
		.top = 0,
		.right = (INT32)w - 1,
		.bottom = (INT32)h - 1,
		.flags = MONITOR_PRIMARY,
	};
	MONITOR_DEF  mons[WAYRDP_DISPLAY_MAX];
	MONITOR_DEF* defs = &single;
	UINT32       count = 1;
	/* Only the whole-desktop view describes several monitors; a cropped view is a
	 * plain single-monitor desktop from the client's point of view. */
	if (ctx->view_mode == 0)
	{
		UINT32 n = build_monitor_layout(w, h, mons, WAYRDP_DISPLAY_MAX);
		if (n > 1)
		{
			defs = mons;
			count = n;
			for (UINT32 i = 0; i < count; i++)
				wlog_info("gfx: monitor %u: (%d,%d)-(%d,%d)%s", i, mons[i].left, mons[i].top,
				          mons[i].right, mons[i].bottom,
				          (mons[i].flags & MONITOR_PRIMARY) ? " [primary]" : "");
		}
	}

	RDPGFX_RESET_GRAPHICS_PDU reset = {
		.width = w,
		.height = h,
		.monitorCount = count,
		.monitorDefArray = defs,
	};
	if (gfx->ResetGraphics(gfx, &reset) != CHANNEL_RC_OK)
	{
		wlog_error("gfx: ResetGraphics failed");
		return FALSE;
	}

	/* Before the capture is open set_view() has not run, so there is no region list
	 * yet — fall back to a single surface covering the client desktop, otherwise we
	 * would advertise a monitor and create no surface at all to paint it on (the
	 * "connecting" notice then targets a surface that does not exist). */
	if (ctx->n_surfaces <= 0)
	{
		ctx->surfaces[0] = (wayrdp_surface_region){
			.surface_id = ctx->surface_id, .x = 0, .y = 0,
			.w = (int)w, .h = (int)h, .tw = (int)w, .th = (int)h,
		};
		ctx->n_surfaces = 1;
		if (ctx->view_src_w <= 0)
		{
			ctx->view_src_w = (int)w;
			ctx->view_src_h = (int)h;
		}
	}

	/* Create the surfaces wayrdp_gfx_set_view() decided on: one per monitor for the
	 * whole-desktop view (so an idle monitor costs no encode), or exactly one for a
	 * cropped view. Output origins are relative to the view. */
	for (int i = 0; i < ctx->n_surfaces; i++)
	{
		const wayrdp_surface_region* s = &ctx->surfaces[i];
		const UINT16                 sid = s->surface_id;

		RDPGFX_CREATE_SURFACE_PDU create = {
			.surfaceId = sid,
			.width = (UINT16)s->tw,
			.height = (UINT16)s->th,
			.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888,
		};
		if (gfx->CreateSurface(gfx, &create) != CHANNEL_RC_OK)
		{
			wlog_error("gfx: CreateSurface %u failed", sid);
			return FALSE;
		}

		RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map = {
			.surfaceId = sid,
			.reserved = 0,
			.outputOriginX = (UINT32)(s->x - ctx->view_x),
			.outputOriginY = (UINT32)(s->y - ctx->view_y),
		};
		if (gfx->MapSurfaceToOutput(gfx, &map) != CHANNEL_RC_OK)
		{
			wlog_error("gfx: MapSurfaceToOutput %u failed", sid);
			return FALSE;
		}
	}

	wlog_info("gfx: %d surface%s created for %" PRIu32 "x%" PRIu32 " (%" PRIu32 " monitor%s)",
	          ctx->n_surfaces, ctx->n_surfaces == 1 ? "" : "s", w, h, count,
	          count == 1 ? "" : "s");
	return TRUE;
}

static const char* codec_name(wayrdp_codec codec)
{
	switch (codec)
	{
		case WAYRDP_CODEC_AVC420: return "AVC420";
		case WAYRDP_CODEC_CLEARCODEC: return "ClearCodec";
		default: return "Progressive";
	}
}

/* Finish caps negotiation: stash flags into settings, send CapsConfirm, set up
 * the surface. `caps` is the (mutable) capset we will confirm; `codec` is the
 * wire codec we will stream over it. */
static UINT gfx_confirm(RdpgfxServerContext* context, wayrdp_peer_context* ctx, RDPGFX_CAPSET* caps,
                        wayrdp_codec codec)
{
	rdpSettings* settings = context->rdpcontext->settings;
	const BOOL   h264 = (codec == WAYRDP_CODEC_AVC420);

	if (!freerdp_settings_set_bool(settings, FreeRDP_GfxH264, h264) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxThinClient,
	                               (caps->flags & RDPGFX_CAPS_FLAG_THINCLIENT) != 0) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxSmallCache,
	                               (caps->flags & RDPGFX_CAPS_FLAG_SMALL_CACHE) != 0))
		return ERROR_INTERNAL_ERROR;

	RDPGFX_CAPS_CONFIRM_PDU confirm = { .capsSet = caps };
	UINT                    rc = context->CapsConfirm(context, &confirm);
	if (rc != CHANNEL_RC_OK)
	{
		wlog_error("gfx: CapsConfirm failed (0x%08X)", rc);
		return rc;
	}
	wlog_info("gfx: confirmed caps v0x%08" PRIX32 " (%s, flags 0x%08" PRIX32 ")", caps->version,
	          codec_name(codec), caps->flags);

	ctx->codec = codec;
	ctx->caps_ready = TRUE;
	return gfx_setup_surface(ctx) ? CHANNEL_RC_OK : ERROR_INTERNAL_ERROR;
}

/* Confirm a non-AVC capset clamped to v8.1/v8.0 (avoids the 0xD06 abort) and
 * stream `codec` (Progressive or ClearCodec — both ride a v8.x capset). */
static UINT gfx_confirm_v8(RdpgfxServerContext* context, wayrdp_peer_context* ctx,
                           const RDPGFX_CAPS_ADVERTISE_PDU* adv, wayrdp_codec codec)
{
	static const UINT32 prefer[] = { RDPGFX_CAPVERSION_81, RDPGFX_CAPVERSION_8 };
	for (size_t p = 0; p < ARRAYSIZE(prefer); p++)
	{
		for (UINT16 i = 0; i < adv->capsSetCount; i++)
		{
			if (adv->capsSets[i].version != prefer[p])
				continue;
			RDPGFX_CAPSET caps = adv->capsSets[i];
			caps.flags &= ~RDPGFX_CAPS_FLAG_AVC420_ENABLED;
			return gfx_confirm(context, ctx, &caps, codec);
		}
	}
	wlog_error("gfx: client advertised no usable v8.x capset");
	return CHANNEL_RC_UNSUPPORTED_VERSION;
}

/* Codec negotiation, including the 0xD06 fix. Desktop clients advertise a 10.x
 * capset without RDPGFX_CAPS_FLAG_AVC_DISABLED → we confirm that 10.x version and
 * stream AVC420 (if a local H.264 backend exists). Mobile clients set
 * AVC_DISABLED and advertise up to 10.x; confirming 10.x makes them expect an AVC
 * pipeline they opted out of and abort with 0xD06 — so we clamp them to v8.1 (or
 * v8.0) and stream Progressive. */
static UINT gfx_caps_advertise(RdpgfxServerContext*             context,
                               const RDPGFX_CAPS_ADVERTISE_PDU* adv)
{
	wayrdp_peer_context* ctx = (wayrdp_peer_context*)context->custom;

	/* Operator forced ClearCodec (lossless, pixel-perfect text). ClearCodec is a
	 * mandatory EGFX codec, so any GFX-capable client decodes it; clamp to a v8.x
	 * capset (avoids 0xD06) and stream it regardless of AVC support. */
	if (ctx->codec_pref == WAYRDP_CODEC_PREF_CLEAR)
		return gfx_confirm_v8(context, ctx, adv, WAYRDP_CODEC_CLEARCODEC);

	/* Operator excluded AVC/H.264 — use the best non-AVC codec (RemoteFX Progressive)
	 * for every client, even AVC-capable ones. Same v8.x-clamped path the AUTO
	 * heuristic falls back to for mobile clients. */
	if (ctx->codec_pref == WAYRDP_CODEC_PREF_NO_AVC)
		return gfx_confirm_v8(context, ctx, adv, WAYRDP_CODEC_PROGRESSIVE);

	/* Prefer AVC: the highest advertised 10.x capset that hasn't disabled AVC.
	 * Probe the encoder at the real surface size so a confirmed AVC420 cap is
	 * always one the session can actually stream (no codec divergence). */
	if (ctx->cap_w > 0 && ctx->cap_h > 0 &&
	    wayrdp_h264_available(ctx->cap_w, ctx->cap_h, ctx->h264_encoder))
	{
		const RDPGFX_CAPSET* best = NULL;
		for (UINT16 i = 0; i < adv->capsSetCount; i++)
		{
			const RDPGFX_CAPSET* c = &adv->capsSets[i];
			if (c->version < RDPGFX_CAPVERSION_10)
				continue;
			if (c->flags & RDPGFX_CAPS_FLAG_AVC_DISABLED)
				continue;
			if (!best || c->version > best->version)
				best = c;
		}
		if (best)
		{
			RDPGFX_CAPSET caps = *best;
			caps.flags |= RDPGFX_CAPS_FLAG_AVC420_ENABLED;
			return gfx_confirm(context, ctx, &caps, WAYRDP_CODEC_AVC420);
		}
	}

	/* Otherwise clamp to v8.x and stream Progressive (the mobile fallback). */
	return gfx_confirm_v8(context, ctx, adv, WAYRDP_CODEC_PROGRESSIVE);
}

static UINT gfx_frame_acknowledge(RdpgfxServerContext*                context,
                                  const RDPGFX_FRAME_ACKNOWLEDGE_PDU* ack)
{
	wayrdp_peer_context* ctx = (wayrdp_peer_context*)context->custom;
	if (ctx->session)
	{
		if (ack->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT)
			wayrdp_session_suspend_acks(ctx->session);
		else
			wayrdp_session_ack(ctx->session, ack->frameId);
	}
	return CHANNEL_RC_OK;
}

BOOL wayrdp_gfx_init(wayrdp_peer_context* ctx)
{
	if (!freerdp_settings_get_bool(ctx->_p.settings, FreeRDP_SupportGraphicsPipeline))
	{
		wlog_warn("gfx: client did not negotiate the graphics pipeline");
		return TRUE; /* not fatal — just no GFX */
	}

	ctx->gfx = rdpgfx_server_context_new(ctx->vcm);
	if (!ctx->gfx)
	{
		wlog_error("gfx: rdpgfx_server_context_new failed");
		return FALSE;
	}

	ctx->gfx->rdpcontext = &ctx->_p;
	ctx->gfx->custom = ctx;
	ctx->gfx->CapsAdvertise = gfx_caps_advertise;
	ctx->gfx->FrameAcknowledge = gfx_frame_acknowledge;
	ctx->surface_id = 1;

	/* externalThread = TRUE: we drive the channel from the peer event loop via
	 * rdpgfx_server_get_event_handle() + rdpgfx_server_handle_messages().
	 * Initialize returns BOOL (TRUE on success), not a CHANNEL_RC code. */
	if (!ctx->gfx->Initialize(ctx->gfx, TRUE))
	{
		wlog_error("gfx: Initialize failed");
		return FALSE;
	}
	return TRUE;
}

BOOL wayrdp_gfx_open(wayrdp_peer_context* ctx)
{
	if (!ctx->gfx || ctx->gfx_opened)
		return TRUE;
	if (WTSVirtualChannelManagerGetDrdynvcState(ctx->vcm) != DRDYNVC_STATE_READY)
		return TRUE; /* not ready yet; called again next loop iteration */

	if (!ctx->gfx->Open(ctx->gfx))
	{
		wlog_error("gfx: Open failed");
		return FALSE;
	}
	ctx->gfx_opened = TRUE;
	wlog_info("gfx: dynamic channel opened");
	return TRUE;
}

BOOL wayrdp_gfx_resize(wayrdp_peer_context* ctx)
{
	if (!ctx->gfx || !ctx->gfx_opened)
		return TRUE; /* channel not up yet — nothing to rebuild */

	/* Drop the old surface, then ResetGraphics + CreateSurface + Map at the new
	 * capture size (gfx_setup_surface reads ctx->cap_w/cap_h). ResetGraphics re-bases
	 * the graphics output; DeleteSurface is best-effort cleanup of the id we reuse. */
	RDPGFX_DELETE_SURFACE_PDU del = { .surfaceId = ctx->surface_id };
	(void)ctx->gfx->DeleteSurface(ctx->gfx, &del);
	return gfx_setup_surface(ctx);
}

void wayrdp_gfx_uninit(wayrdp_peer_context* ctx)
{
	if (!ctx->gfx)
		return;
	if (ctx->gfx_opened)
		ctx->gfx->Close(ctx->gfx);
	rdpgfx_server_context_free(ctx->gfx);
	ctx->gfx = NULL;
	ctx->gfx_opened = FALSE;
}
