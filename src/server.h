#ifndef WAYRDP_SERVER_H
#define WAYRDP_SERVER_H

#include <signal.h>

#include "encode/encoder.h"

typedef struct
{
	const char* bind;       /* listen address, NULL = all interfaces */
	int         port;       /* listen port */
	const char* token_path; /* portal restore-token cache path */

	/* Access control (see auth.h). */
	const char* const* allow_users;   /* NULL-terminated allowlist (NULL = allow any) */
	const char*        pam_service;   /* PAM service name (default "wayrdp") */
	int                reconnect_window_s;
	int                lock_on_release;   /* loginctl lock-session on release (default 1) */
	int                logout_on_release; /* loginctl terminate-user on release */
	const char*        ntlm_sam;          /* NLA NTLM SAM file (NULL = TLS-only + PAM) */
	int                 h264_bitrate_kbps; /* AVC420 bitrate; <=0 = auto */
	wayrdp_h264_encoder h264_encoder;      /* AVC420 backend (auto/nvenc/vaapi/x264) */

	const volatile sig_atomic_t* stop; /* set by signal handler → graceful stop */
} wayrdp_server_config;

/* Run the RDP listener until *cfg->stop becomes nonzero. Returns 0 on clean
 * shutdown, <0 on fatal error. */
int wayrdp_server_run(const wayrdp_server_config* cfg);

#endif /* WAYRDP_SERVER_H */
