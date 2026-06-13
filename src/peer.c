#include <freerdp/channels/wtsvc.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/settings.h>

#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/wtsapi.h>

#include "log.h"
#include "peer.h"

/* Poll cadence for the peer event loop so a stop request is noticed promptly. */
#define WAYRDP_PEER_POLL_MS 200

/* Minimal per-peer context. Grows with the GFX surface / capture state in later
 * phases; for now it just owns the virtual channel manager (needed for RDPGFX in
 * Phase 2). */
typedef struct
{
	rdpContext _p;
	HANDLE     vcm;
} wayrdp_peer_context;

static BOOL peer_context_new(freerdp_peer* client, rdpContext* ctx)
{
	wayrdp_peer_context* c = (wayrdp_peer_context*)ctx;

	c->vcm = WTSOpenServerA((LPSTR)client->context);
	if (!c->vcm || c->vcm == INVALID_HANDLE_VALUE)
	{
		wlog_error("peer: WTSOpenServer failed");
		return FALSE;
	}
	return TRUE;
}

static void peer_context_free(freerdp_peer* client, rdpContext* ctx)
{
	wayrdp_peer_context* c = (wayrdp_peer_context*)ctx;

	(void)client;
	if (!c)
		return;
	if (c->vcm && c->vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(c->vcm);
	c->vcm = NULL;
}

static BOOL peer_capabilities(freerdp_peer* client)
{
	(void)client;
	return TRUE;
}

static BOOL peer_post_connect(freerdp_peer* client)
{
	rdpSettings* settings = client->context->settings;

	wlog_info("peer: %s connected, desktop %" PRIu32 "x%" PRIu32 "x%" PRIu32, client->hostname,
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight),
	          freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth));
	return TRUE;
}

static BOOL peer_activate(freerdp_peer* client)
{
	(void)client;
	wlog_info("peer: activated (holding connection — no graphics yet, PLAN.md Phase 2/4)");
	return TRUE;
}

/* Configure TLS-only security and load the dev certificate. Mirrors FreeRDP's
 * Sample server (server/Sample/sfreerdp.c). */
static BOOL peer_configure(freerdp_peer* client, const wayrdp_peer_params* params)
{
	rdpSettings* settings = client->context->settings;

	rdpPrivateKey* key = freerdp_key_new_from_file_enc(params->key_file, NULL);
	if (!key || !freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, key, 1))
	{
		wlog_error("peer: failed to load private key %s", params->key_file);
		return FALSE;
	}

	rdpCertificate* cert = freerdp_certificate_new_from_file(params->cert_file);
	if (!cert || !freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, cert, 1))
	{
		wlog_error("peer: failed to load certificate %s", params->cert_file);
		return FALSE;
	}

	/* TLS-only to start; NLA is enabled later (PLAN.md Phase 6). */
	if (!freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, FALSE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_EncryptionLevel,
	                                 ENCRYPTION_LEVEL_CLIENT_COMPATIBLE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32))
	{
		wlog_error("peer: failed to apply security settings");
		return FALSE;
	}
	return TRUE;
}

static DWORD WINAPI peer_mainloop(LPVOID arg)
{
	freerdp_peer*       client = (freerdp_peer*)arg;
	wayrdp_peer_params* params = (wayrdp_peer_params*)client->ContextExtra;
	BOOL                have_ctx = FALSE;

	client->ContextSize = sizeof(wayrdp_peer_context);
	client->ContextNew = peer_context_new;
	client->ContextFree = peer_context_free;

	if (!freerdp_peer_context_new(client))
	{
		wlog_error("peer: context_new failed");
		goto cleanup;
	}
	have_ctx = TRUE;

	if (!peer_configure(client, params))
		goto cleanup;

	client->Capabilities = peer_capabilities;
	client->PostConnect = peer_post_connect;
	client->Activate = peer_activate;

	if (!client->Initialize(client))
	{
		wlog_error("peer: Initialize failed");
		goto cleanup;
	}

	wayrdp_peer_context* ctx = (wayrdp_peer_context*)client->context;

	while (!*params->stop)
	{
		HANDLE handles[32];
		DWORD  count = client->GetEventHandles(client, handles, ARRAYSIZE(handles) - 1);
		if (count == 0)
		{
			wlog_error("peer: GetEventHandles failed");
			break;
		}
		handles[count++] = WTSVirtualChannelManagerGetEventHandle(ctx->vcm);

		DWORD status = WaitForMultipleObjects(count, handles, FALSE, WAYRDP_PEER_POLL_MS);
		if (status == WAIT_FAILED)
		{
			wlog_error("peer: WaitForMultipleObjects failed");
			break;
		}
		if (status == WAIT_TIMEOUT)
			continue; /* re-check stop flag */

		if (!client->CheckFileDescriptor(client))
			break;
		if (!WTSVirtualChannelManagerCheckFileDescriptor(ctx->vcm))
			break;
	}

	wlog_info("peer: disconnecting");
	client->Disconnect(client);

cleanup:
	if (have_ctx)
		freerdp_peer_context_free(client);
	freerdp_peer_free(client);
	return 0;
}

BOOL wayrdp_peer_accepted(freerdp_listener* listener, freerdp_peer* client)
{
	client->ContextExtra = listener->info; /* wayrdp_peer_params* */

	HANDLE thread = CreateThread(NULL, 0, peer_mainloop, client, 0, NULL);
	if (!thread)
	{
		wlog_error("peer: CreateThread failed");
		return FALSE;
	}
	CloseHandle(thread); /* detached */
	return TRUE;
}
