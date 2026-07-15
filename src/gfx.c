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

/* Build the GFX surface after caps are confirmed: ResetGraphics + CreateSurface +
 * MapSurfaceToOutput, sized to the client desktop. MONITOR_DEF coordinates are
 * inclusive (right = width - 1), matching FreeRDP. */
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
	UINT32       count = build_monitor_layout(w, h, mons, WAYRDP_DISPLAY_MAX);
	if (count > 1)
	{
		defs = mons;
		for (UINT32 i = 0; i < count; i++)
			wlog_info("gfx: monitor %u: (%d,%d)-(%d,%d)%s", i, mons[i].left, mons[i].top,
			          mons[i].right, mons[i].bottom,
			          (mons[i].flags & MONITOR_PRIMARY) ? " [primary]" : "");
	}
	else
		count = 1;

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

	/* One surface per monitor when we're streaming the whole desktop: each is mapped to
	 * its monitor's origin, so the session can skip encoding a monitor that didn't
	 * change. A single-output grab keeps exactly one surface covering the capture. */
	ctx->n_surfaces = 0;
	for (UINT32 i = 0; i < count; i++)
	{
		const UINT16 sid = (UINT16)(ctx->surface_id + i);
		const INT32  mx = defs[i].left, my = defs[i].top;
		const UINT16 mw = (UINT16)(defs[i].right - defs[i].left + 1); /* rects are inclusive */
		const UINT16 mh = (UINT16)(defs[i].bottom - defs[i].top + 1);

		RDPGFX_CREATE_SURFACE_PDU create = {
			.surfaceId = sid,
			.width = mw,
			.height = mh,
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
			.outputOriginX = (UINT32)mx,
			.outputOriginY = (UINT32)my,
		};
		if (gfx->MapSurfaceToOutput(gfx, &map) != CHANNEL_RC_OK)
		{
			wlog_error("gfx: MapSurfaceToOutput %u failed", sid);
			return FALSE;
		}
		ctx->surfaces[ctx->n_surfaces++] = (wayrdp_surface_region){
			.surface_id = sid, .x = mx, .y = my, .w = mw, .h = mh,
		};
	}

	wlog_info("gfx: %" PRIu32 " surface%s created for %" PRIu32 "x%" PRIu32 " (%" PRIu32
	          " monitor%s), mapped to output",
	          count, count == 1 ? "" : "s", w, h, count, count == 1 ? "" : "s");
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
