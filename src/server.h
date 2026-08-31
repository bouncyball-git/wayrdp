#ifndef WAYRDP_SERVER_H
#define WAYRDP_SERVER_H

#include <signal.h>

#include "encode/encoder.h"

typedef struct
{
	const char* bind;            /* listen address, NULL = all interfaces */
	int         port;            /* listen port */
	const char* token_path;      /* portal restore-token cache path */
	const char* capture_display; /* preferred display UUID to capture (NULL = auto) */
	int         respect_client_res; /* honour the client's Display Control size (default on):
	                                 * a physical monitor is downscaled into it */
	const char* log_path;   /* if set, redirect stderr (our log + FreeRDP WLog) here */
	int         use_syslog; /* route wayrdp + FreeRDP messages to syslog(3)/journald */
	const char* log_level;  /* minimum level: "info" (default), "warn", "error" */
	const char* syslog_facility; /* syslog facility name: daemon (default), local0..7, ... */

	/* Access control (see auth.h). */
	const char* const* allow_users;   /* NULL-terminated allowlist (NULL = allow any) */
	const char*        pam_service;   /* PAM service name (default "wayrdp") */
	int                reconnect_window_s;
	int                capture_idle_timeout_s; /* tear the screencast down after this many seconds
	                                            * with no client (0 = immediately); a reconnect
	                                            * within it just resumes the paused capture */
	int                lock_on_release;   /* loginctl lock-session on release (default 0) */
	int                logout_on_release; /* loginctl terminate-user on release */
	const char*        ntlm_sam;          /* NLA NTLM SAM file (NULL = TLS-only + PAM) */
	int                 h264_bitrate_kbps; /* AVC420 bitrate; <=0 = auto */
	wayrdp_h264_encoder h264_encoder;      /* AVC420 backend (auto/nvenc/vaapi/x264) */
	wayrdp_codec_pref   codec_pref;        /* AUTO, or force lossless ClearCodec */

	int                 clipboard; /* CLIPRDR bidirectional clipboard redirection (default on) */
	int                 audio;     /* RDPSND server→client audio output (default on) */

	const volatile sig_atomic_t* stop; /* set by signal handler → graceful stop */
} wayrdp_server_config;

/* Run the RDP listener until *cfg->stop becomes nonzero. Returns 0 on clean
 * shutdown, <0 on fatal error. */
int wayrdp_server_run(const wayrdp_server_config* cfg);

#endif /* WAYRDP_SERVER_H */
