#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/settings.h>

#include <winpr/wtsapi.h>

#include "gfx.h"
#include "log.h"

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

	MONITOR_DEF monitor = {
		.left = 0,
		.top = 0,
		.right = (INT32)w - 1,
		.bottom = (INT32)h - 1,
		.flags = MONITOR_PRIMARY,
	};
	RDPGFX_RESET_GRAPHICS_PDU reset = {
		.width = w,
		.height = h,
		.monitorCount = 1,
		.monitorDefArray = &monitor,
	};
	if (gfx->ResetGraphics(gfx, &reset) != CHANNEL_RC_OK)
	{
		wlog_error("gfx: ResetGraphics failed");
		return FALSE;
	}

	RDPGFX_CREATE_SURFACE_PDU create = {
		.surfaceId = ctx->surface_id,
		.width = (UINT16)w,
		.height = (UINT16)h,
		.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888,
	};
	if (gfx->CreateSurface(gfx, &create) != CHANNEL_RC_OK)
	{
		wlog_error("gfx: CreateSurface failed");
		return FALSE;
	}

	RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map = {
		.surfaceId = ctx->surface_id,
		.reserved = 0,
		.outputOriginX = 0,
		.outputOriginY = 0,
	};
	if (gfx->MapSurfaceToOutput(gfx, &map) != CHANNEL_RC_OK)
	{
		wlog_error("gfx: MapSurfaceToOutput failed");
		return FALSE;
	}

	wlog_info("gfx: surface %u created %" PRIu32 "x%" PRIu32 ", mapped to output",
	          ctx->surface_id, w, h);
	return TRUE;
}

/* Confirm a capset version, baking in the 0xD06 fix: we have no AVC/H.264
 * pipeline yet (RemoteFX Progressive is non-AVC), so we MUST confirm a non-AVC
 * version. Confirming a 10.x version makes the MS iOS/Android client expect an
 * AVC graphics pipeline it disabled via RDPGFX_CAPS_FLAG_AVC_DISABLED and abort
 * with error 0xD06 right after GFX setup. So clamp to v8.1 (preferred) or v8.0,
 * and clear the AVC420 flag. (AVC clients may later keep 10.x — Phase 8.) */
static UINT gfx_caps_advertise(RdpgfxServerContext*             context,
                               const RDPGFX_CAPS_ADVERTISE_PDU* adv)
{
	wayrdp_peer_context* ctx = (wayrdp_peer_context*)context->custom;
	rdpSettings*         settings = context->rdpcontext->settings;

	static const UINT32 prefer[] = { RDPGFX_CAPVERSION_81, RDPGFX_CAPVERSION_8 };

	for (size_t p = 0; p < ARRAYSIZE(prefer); p++)
	{
		for (UINT16 i = 0; i < adv->capsSetCount; i++)
		{
			if (adv->capsSets[i].version != prefer[p])
				continue;

			RDPGFX_CAPSET caps = adv->capsSets[i];
			caps.flags &= ~RDPGFX_CAPS_FLAG_AVC420_ENABLED; /* no AVC pipeline yet */

			if (!freerdp_settings_set_bool(settings, FreeRDP_GfxH264, FALSE) ||
			    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, FALSE) ||
			    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, FALSE) ||
			    !freerdp_settings_set_bool(settings, FreeRDP_GfxThinClient,
			                               (caps.flags & RDPGFX_CAPS_FLAG_THINCLIENT) != 0) ||
			    !freerdp_settings_set_bool(settings, FreeRDP_GfxSmallCache,
			                               (caps.flags & RDPGFX_CAPS_FLAG_SMALL_CACHE) != 0))
				return ERROR_INTERNAL_ERROR;

			RDPGFX_CAPS_CONFIRM_PDU confirm = { .capsSet = &caps };
			UINT                    rc = context->CapsConfirm(context, &confirm);
			if (rc != CHANNEL_RC_OK)
			{
				wlog_error("gfx: CapsConfirm failed (0x%08X)", rc);
				return rc;
			}
			wlog_info("gfx: confirmed caps v0x%08" PRIX32 " (clamped non-AVC, flags 0x%08" PRIX32
			          ")",
			          caps.version, caps.flags);

			ctx->caps_ready = TRUE;
			return gfx_setup_surface(ctx) ? CHANNEL_RC_OK : ERROR_INTERNAL_ERROR;
		}
	}

	wlog_error("gfx: client advertised no v8.0/v8.1 capset; cannot avoid 0xD06");
	return CHANNEL_RC_UNSUPPORTED_VERSION;
}

static UINT gfx_frame_acknowledge(RdpgfxServerContext*                context,
                                  const RDPGFX_FRAME_ACKNOWLEDGE_PDU* ack)
{
	wayrdp_peer_context* ctx = (wayrdp_peer_context*)context->custom;
	if (ctx->session)
		wayrdp_session_ack(ctx->session, ack->frameId);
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
