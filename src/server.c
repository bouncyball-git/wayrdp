#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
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

/* Capture lifecycle (registered as auth claim/release hooks).
 *
 * The portal open is slow (~1s, and slow-to-FAIL — up to tens of seconds — when no
 * display is available), so it must NEVER run on the connect path: blocking the RDP
 * handshake there means the client drops before the GFX surface comes up. Instead the
 * claim hook kicks off the open in a BACKGROUND thread and returns immediately; the
 * GFX pipeline reaches caps_ready fast, and the peer loop then shows either the stream
 * (capture succeeds) or a "no display" notice (capture fails) — see peer.c.
 *
 * A reconnect within capture-idle-timeout finds the capture still open (paused) and
 * just RESUMEs it (instant). On disconnect we PAUSE (frees frames/encode/GPU); after
 * the timeout idle the accept loop CLOSES the portal session, which is the only thing
 * that clears KDE's "sharing active" indicator. All shared state is under g_cap_mu. */
static pthread_mutex_t g_cap_mu = PTHREAD_MUTEX_INITIALIZER;
static long            g_cap_paused_at_ms; /* monotonic ms when capture went idle; 0 = in use */
enum
{
	CAP_IDLE,    /* nothing open */
	CAP_OPENING, /* background open in flight */
	CAP_OPEN,    /* g_params.capture valid */
	CAP_FAILED,  /* last open attempt failed (no display) */
};
static int g_cap_state = CAP_IDLE;
static int g_cap_wanted; /* a client is connected and wants the capture */

static long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Fast pre-check: is any display connected? Scans the kernel's DRM connector status
 * (/sys/class/drm/<card>-<connector>/status). When every monitor is powered off the
 * connectors read "disconnected", so the portal open would only fail slowly — we skip
 * it and show the notice at once. A forced/virtual connector or a dummy plug reads
 * "connected", so those still proceed. Returns 1 if at least one connector is
 * connected (or if we can't tell — never block capture on a probe failure). */
static int any_display_connected(void)
{
	DIR* d = opendir("/sys/class/drm");
	if (!d)
		return 1; /* can't probe → assume a display and let the portal decide */

	int            found = 0, connected = 0;
	struct dirent* e;
	while ((e = readdir(d)) != NULL)
	{
		char path[300];
		snprintf(path, sizeof(path), "/sys/class/drm/%s/status", e->d_name);
		FILE* f = fopen(path, "r"); /* only real connectors have a status file */
		if (!f)
			continue;
		char buf[32] = { 0 };
		if (fgets(buf, sizeof(buf), f))
		{
			found = 1;
			if (strncmp(buf, "connected", 9) == 0) /* not "disconnected" */
				connected = 1;
		}
		fclose(f);
		if (connected)
			break;
	}
	closedir(d);
	return found ? connected : 1;
}

/* Background: open the (slow) portal capture, then publish the result. */
static void* capture_open_thread(void* arg)
{
	wayrdp_peer_params* p = (wayrdp_peer_params*)arg;

	/* Skip the slow portal open when no display is connected — show the notice now. */
	wayrdp_capture* cap = NULL;
	if (any_display_connected())
		cap = wayrdp_capture_open(p->token_path, p->capture_display);
	else
		wlog_warn("no display connected (all monitors off?) — skipping portal open");

	pthread_mutex_lock(&g_cap_mu);
	if (!cap)
	{
		g_cap_state = CAP_FAILED;
		p->capture_failed = 1; /* peer loop paints the "no display" notice */
		pthread_mutex_unlock(&g_cap_mu);
		wlog_warn("capture unavailable (no display?) — client will get a notice, not black");
		return NULL;
	}
	p->capture = cap;
	g_cap_state = CAP_OPEN;
	p->capture_failed = 0;
	/* If the client gave up while we were opening, park the just-opened capture so it
	 * isn't left actively recording with nobody connected (idle teardown then closes). */
	if (!g_cap_wanted)
	{
		wayrdp_capture_set_active(cap, 0);
		g_cap_paused_at_ms = mono_ms();
	}
	pthread_mutex_unlock(&g_cap_mu);

	wayrdp_capture_info ci;
	wayrdp_capture_info_get(cap, &ci);
	wlog_info("capture opened: %dx%d at (%d,%d) logical %dx%d", ci.width, ci.height, ci.origin_x,
	          ci.origin_y, ci.log_w, ci.log_h);
	return NULL;
}

static void on_session_claim(void* ud)
{
	wayrdp_peer_params* p = (wayrdp_peer_params*)ud;
	pthread_t           th;
	int                 spawn = 0;

	pthread_mutex_lock(&g_cap_mu);
	g_cap_wanted = 1;
	g_cap_paused_at_ms = 0; /* cancel any pending idle teardown */
	p->capture_failed = 0;  /* re-arm: a fresh attempt may succeed */
	if (p->capture)
	{
		wayrdp_capture_set_active(p->capture, 1); /* resume — instant, no portal cost */
		g_cap_state = CAP_OPEN;
		pthread_mutex_unlock(&g_cap_mu);
		wlog_info("capture resumed for connecting client");
		return;
	}
	if (g_cap_state != CAP_OPENING)
	{
		g_cap_state = CAP_OPENING;
		spawn = 1;
	}
	pthread_mutex_unlock(&g_cap_mu);

	if (!spawn)
		return;

	if (pthread_create(&th, NULL, capture_open_thread, p) == 0)
	{
		pthread_detach(th);
		wlog_info("opening Wayland capture in background (connect not blocked)...");
	}
	else
	{
		pthread_mutex_lock(&g_cap_mu);
		g_cap_state = CAP_FAILED;
		p->capture_failed = 1;
		pthread_mutex_unlock(&g_cap_mu);
		wlog_error("capture: could not start background open thread");
	}
}

static void on_session_release(void* ud)
{
	wayrdp_peer_params* p = (wayrdp_peer_params*)ud;
	pthread_mutex_lock(&g_cap_mu);
	g_cap_wanted = 0;
	if (p->capture)
	{
		wayrdp_capture_set_active(p->capture, 0); /* pause — frees frames/encode/GPU at once */
		g_cap_paused_at_ms = mono_ms();           /* start the idle-teardown countdown */
	}
	pthread_mutex_unlock(&g_cap_mu);
	wlog_info("capture paused — no client connected, idle resources freed");
}

/* Called from the accept loop. Once the capture has been idle (paused) longer than
 * capture-idle-timeout, fully close the portal session so KDE stops reporting active
 * screen sharing. Reconnect after this pays a ~1s cold re-open (see on_session_claim). */
static void maybe_tear_down_idle_capture(int idle_timeout_s)
{
	pthread_mutex_lock(&g_cap_mu);
	if (g_params.capture && g_cap_paused_at_ms != 0 &&
	    mono_ms() - g_cap_paused_at_ms >= (long)idle_timeout_s * 1000)
	{
		wayrdp_capture_close(g_params.capture);
		g_params.capture = NULL;
		g_cap_state = CAP_IDLE;
		g_cap_paused_at_ms = 0;
		wlog_info("capture released — idle %ds, screencast torn down (KDE indicator clears)",
		          idle_timeout_s);
	}
	pthread_mutex_unlock(&g_cap_mu);
}

/* Single-instance guard. Held for the process lifetime so a second wayrdp can't
 * start — and, because it is taken BEFORE the capture is opened, a duplicate exits
 * without ever activating a second portal screencast or fighting over port 3389.
 * flock auto-releases when the process dies, so there is no stale-lock problem.
 * Returns the held fd (kept open for the lifetime; never closed), or -1 if another
 * instance already holds it or on error. */
static int g_lock_fd = -1;

static int acquire_single_instance_lock(void)
{
	char        path[256];
	const char* rt = getenv("XDG_RUNTIME_DIR");
	if (rt && *rt)
		snprintf(path, sizeof(path), "%s/wayrdp.lock", rt);
	else
		snprintf(path, sizeof(path), "/tmp/wayrdp-%u.lock", (unsigned)getuid());

	int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
	{
		wlog_error("single-instance: cannot open lock %s (%s)", path, strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) < 0)
	{
		if (errno == EWOULDBLOCK)
			wlog_error("another wayrdp instance is already running (lock held: %s) — exiting", path);
		else
			wlog_error("single-instance: flock %s failed (%s)", path, strerror(errno));
		close(fd);
		return -1;
	}
	/* Record our PID for anyone inspecting the lock file (best-effort). */
	if (ftruncate(fd, 0) == 0)
	{
		char    buf[32];
		int     n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
		ssize_t wr = n > 0 ? write(fd, buf, (size_t)n) : 0;
		(void)wr; /* PID record is diagnostic only */
	}
	wlog_info("single-instance lock acquired: %s", path);
	return fd;
}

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

	/* Refuse to start a second instance — before opening any capture/screencast. */
	g_lock_fd = acquire_single_instance_lock();
	if (g_lock_fd < 0)
		return -1;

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
	g_params.token_path = cfg->token_path;
	g_params.capture_display = cfg->capture_display;
	g_params.respect_client_res = cfg->respect_client_res;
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
	wayrdp_auth_set_session_hooks(on_session_claim, on_session_release, &g_params);
	const bool nla = cfg->ntlm_sam && access(cfg->ntlm_sam, R_OK) == 0;
	if (cfg->ntlm_sam)
		wlog_info("auth: NLA SAM '%s' — %s", cfg->ntlm_sam,
		          nla ? "found, NLA enabled" : "NOT found/readable, falling back to TLS+PAM");
	wlog_info("auth: PAM service '%s', %s, reconnect window %ds, on-release: %s",
	          cfg->pam_service ? cfg->pam_service : "wayrdp",
	          nla ? "NLA (NTLM SAM) + TLS" : "TLS-only + PAM", cfg->reconnect_window_s,
	          cfg->logout_on_release ? "terminate-user"
	                                 : (cfg->lock_on_release ? "lock-session" : "keep"));

	/* The capture (screencast) is opened lazily on the first client connect, paused on
	 * disconnect, and fully torn down after capture-idle-timeout seconds idle (see the
	 * on_session_* hooks + maybe_tear_down_idle_capture). So an idle server holds no
	 * screencast and KDE shows no "sharing active" indicator. The capture size is
	 * learned at connect time, in peer_post_connect. */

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
		/* Release the screencast once it has been idle past the timeout (clears KDE's
		 * "sharing active" indicator). Cheap no-op while connected or already torn down. */
		maybe_tear_down_idle_capture(cfg->capture_idle_timeout_s);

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
	/* g_params.capture is normally already NULL here (closed on the last client's
	 * release, on_session_release). It is non-NULL only if a peer is still streaming
	 * at shutdown — and that detached thread may still touch it — so it is
	 * intentionally NOT closed here; the process is exiting anyway. */
	if (listener)
		freerdp_listener_free(listener);
	/* cert/key are referenced by g_params and any live peer threads; intentionally
	 * not freed (process-lifetime). cfg_dir is no longer needed. */
	free(cfg_dir);
	return rc;
}
