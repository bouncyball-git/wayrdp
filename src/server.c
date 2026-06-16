#include <stdlib.h>
#include <unistd.h>

#include <freerdp/channels/channels.h> /* FreeRDP_InitWtsApi */
#include <freerdp/listener.h>

#include <winpr/path.h>
#include <winpr/ssl.h>
#include <winpr/synch.h>
#include <winpr/tools/makecert.h>
#include <winpr/wtsapi.h>

#include "auth.h"
#include "capture/capture.h"
#include "encode/h264.h"
#include "log.h"
#include "peer.h"
#include "server.h"

/* Accept-loop poll cadence so a stop request is noticed promptly. */
#define WAYRDP_ACCEPT_POLL_MS 500

/* Process-lifetime parameters shared with every peer thread. Static so it
 * outlives detached peer threads after wayrdp_server_run() returns. */
static wayrdp_peer_params g_params;

/* Generate a self-signed dev certificate (wayrdp.crt/.key) under `dir` if not
 * already present. Mirrors FreeRDP shadow's makecert usage. The returned paths
 * are heap-allocated and kept for the process lifetime. */
static BOOL ensure_certificate(const char* dir, char** cert_out, char** key_out)
{
	char* cert = GetCombinedPath(dir, "wayrdp.crt");
	char* key = GetCombinedPath(dir, "wayrdp.key");
	if (!cert || !key)
		goto fail;

	if (winpr_PathFileExists(cert) && winpr_PathFileExists(key))
	{
		*cert_out = cert;
		*key_out = key;
		return TRUE;
	}

	wlog_info("generating self-signed certificate in %s", dir);

	char*             argv[] = { "makecert", "-rdp", "-live", "-silent", "-y", "5" };
	MAKECERT_CONTEXT* mc = makecert_context_new();
	BOOL              ok = FALSE;
	if (!mc)
		goto fail;
	if (makecert_context_process(mc, (int)ARRAYSIZE(argv), argv) < 0)
		goto mc_done;
	if (makecert_context_set_output_file_name(mc, "wayrdp") != 1)
		goto mc_done;
	if (makecert_context_output_certificate_file(mc, dir) != 1)
		goto mc_done;
	if (makecert_context_output_private_key_file(mc, dir) != 1)
		goto mc_done;
	ok = TRUE;
mc_done:
	makecert_context_free(mc);
	if (ok)
	{
		*cert_out = cert;
		*key_out = key;
		return TRUE;
	}
fail:
	free(cert);
	free(key);
	return FALSE;
}

int wayrdp_server_run(const wayrdp_server_config* cfg)
{
	int               rc = -1;
	char*             cfg_dir = NULL;
	char*             cert = NULL;
	char*             key = NULL;
	freerdp_listener* listener = NULL;

	if (!winpr_InitializeSSL(WINPR_SSL_INIT_DEFAULT))
	{
		wlog_error("winpr_InitializeSSL failed");
		return -1;
	}
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
	{
		wlog_error("WTSRegisterWtsApiFunctionTable failed");
		return -1;
	}

	cfg_dir = GetKnownSubPath(KNOWN_PATH_XDG_CONFIG_HOME, "wayrdp");
	if (!cfg_dir)
	{
		wlog_error("could not resolve config path");
		goto cleanup;
	}
	if (!winpr_PathFileExists(cfg_dir) && !PathMakePathA(cfg_dir, NULL))
	{
		wlog_error("could not create config dir %s", cfg_dir);
		goto cleanup;
	}
	if (!ensure_certificate(cfg_dir, &cert, &key))
	{
		wlog_error("certificate setup failed");
		goto cleanup;
	}

	g_params.cert_file = cert;
	g_params.key_file = key;
	g_params.ntlm_sam = cfg->ntlm_sam;
	g_params.h264_bitrate_kbps = cfg->h264_bitrate_kbps;
	g_params.h264_encoder = cfg->h264_encoder;
	g_params.codec_pref = cfg->codec_pref;
	g_params.clipboard = cfg->clipboard;
	g_params.audio = cfg->audio;
	g_params.stop = cfg->stop;

	const wayrdp_auth_config auth_cfg = {
		.allow_users = cfg->allow_users,
		.pam_service = cfg->pam_service,
		.reconnect_window_s = cfg->reconnect_window_s,
		.lock_on_release = cfg->lock_on_release != 0,
		.logout_on_release = cfg->logout_on_release != 0,
	};
	wayrdp_auth_init(&auth_cfg);
	const bool nla = cfg->ntlm_sam && access(cfg->ntlm_sam, R_OK) == 0;
	if (cfg->ntlm_sam)
		wlog_info("auth: NLA SAM '%s' — %s", cfg->ntlm_sam,
		          nla ? "found, NLA enabled" : "NOT found/readable, falling back to TLS+PAM");
	wlog_info("auth: PAM service '%s', %s, reconnect window %ds, on-release: %s",
	          cfg->pam_service ? cfg->pam_service : "wayrdp",
	          nla ? "NLA (NTLM SAM) + TLS" : "TLS-only + PAM", cfg->reconnect_window_s,
	          cfg->logout_on_release ? "terminate-user"
	                                 : (cfg->lock_on_release ? "lock-session" : "keep"));

	/* Open the live capture up front so we know the desktop dimensions before any
	 * client connects (and force every client to that size). Non-fatal: without
	 * it the server still runs, clients just see a black screen. */
	wlog_info("opening Wayland capture...");
	g_params.capture = wayrdp_capture_open(cfg->token_path);
	if (!g_params.capture)
		wlog_warn("capture unavailable — clients will see a black screen");
	else
	{
		wayrdp_capture_info ci;
		wayrdp_capture_info_get(g_params.capture, &ci);
		if (cfg->codec_pref == WAYRDP_CODEC_PREF_CLEAR)
			wlog_info("encode: ClearCodec (lossless) forced at %dx%d", ci.width, ci.height);
		else if (cfg->codec_pref == WAYRDP_CODEC_PREF_NO_AVC)
			wlog_info("encode: RemoteFX Progressive forced (AVC/H.264 excluded) at %dx%d", ci.width,
			          ci.height);
		else
		{
			bool avc = wayrdp_h264_available(ci.width, ci.height, cfg->h264_encoder);
			wlog_info("encode: AVC420/H.264 %s at %dx%d; RemoteFX Progressive available",
			          avc ? "available" : "unavailable (Progressive only)", ci.width, ci.height);
			/* Pay the HW encoder's lazy first-encode init now (off the connect path). */
			if (avc)
				wayrdp_h264_prewarm(ci.width, ci.height, cfg->h264_encoder);
		}
	}

	listener = freerdp_listener_new();
	if (!listener)
	{
		wlog_error("freerdp_listener_new failed");
		goto cleanup;
	}
	listener->info = &g_params;
	listener->PeerAccepted = wayrdp_peer_accepted;

	if (!listener->Open(listener, cfg->bind, (UINT16)cfg->port))
	{
		wlog_error("failed to bind %s:%d", cfg->bind ? cfg->bind : "0.0.0.0", cfg->port);
		goto cleanup;
	}

	wlog_info("listening on %s:%d (TLS-only)", cfg->bind ? cfg->bind : "0.0.0.0", cfg->port);

	while (!*cfg->stop)
	{
		HANDLE handles[32];
		DWORD  count = listener->GetEventHandles(listener, handles, ARRAYSIZE(handles));
		if (count == 0)
		{
			wlog_error("listener GetEventHandles failed");
			break;
		}

		DWORD status = WaitForMultipleObjects(count, handles, FALSE, WAYRDP_ACCEPT_POLL_MS);
		if (status == WAIT_FAILED)
		{
			wlog_error("listener WaitForMultipleObjects failed");
			break;
		}
		if (status == WAIT_TIMEOUT)
			continue; /* re-check stop flag */

		if (!listener->CheckFileDescriptor(listener))
		{
			wlog_error("listener CheckFileDescriptor failed");
			break;
		}
	}

	wlog_info("shutting down listener");
	listener->Close(listener);
	rc = 0;

cleanup:
	/* g_params.capture is intentionally NOT closed here: detached peer threads may
	 * still be streaming from it during shutdown, and the process is exiting
	 * anyway. It stays reachable via the static g_params (so LSan stays quiet). */
	if (listener)
		freerdp_listener_free(listener);
	/* cert/key are referenced by g_params and any live peer threads; intentionally
	 * not freed (process-lifetime). cfg_dir is no longer needed. */
	free(cfg_dir);
	return rc;
}
