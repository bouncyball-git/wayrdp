#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <security/pam_appl.h>

#include "auth.h"
#include "log.h"

/* ----- PAM ----- */

/* Conversation callback: hand PAM the password (stashed in appdata_ptr). */
static int pam_conv_cb(int num_msg, const struct pam_message** msg, struct pam_response** resp,
                       void* appdata_ptr)
{
	const char* password = (const char*)appdata_ptr;
	if (num_msg <= 0)
		return PAM_CONV_ERR;

	struct pam_response* reply = calloc((size_t)num_msg, sizeof(*reply));
	if (!reply)
		return PAM_CONV_ERR;

	for (int i = 0; i < num_msg; i++)
	{
		switch (msg[i]->msg_style)
		{
			case PAM_PROMPT_ECHO_OFF: /* password */
			case PAM_PROMPT_ECHO_ON:  /* username (rare) */
				reply[i].resp = strdup(password ? password : "");
				if (!reply[i].resp)
				{
					for (int j = 0; j < i; j++)
						free(reply[j].resp);
					free(reply);
					return PAM_CONV_ERR;
				}
				break;
			default:
				break;
		}
	}
	*resp = reply;
	return PAM_SUCCESS;
}

static bool pam_check(const char* service, const char* user, const char* password)
{
	struct pam_conv conv = { .conv = pam_conv_cb, .appdata_ptr = (void*)password };
	pam_handle_t*   pamh = NULL;

	int rc = pam_start(service, user, &conv, &pamh);
	if (rc != PAM_SUCCESS)
	{
		wlog_error("auth: pam_start failed (%s) — is /etc/pam.d/%s installed?",
		           pam_strerror(NULL, rc), service);
		return false;
	}

	rc = pam_authenticate(pamh, 0);
	if (rc == PAM_SUCCESS)
		rc = pam_acct_mgmt(pamh, 0);

	pam_end(pamh, rc);
	return rc == PAM_SUCCESS;
}

/* ----- allowlist + single-owner ownership ----- */

static const char* const* g_allow;
static const char*        g_pam_service = "wayrdp";
static int                g_reconnect_window_s = 30;
static bool               g_lock_on_release = false;
static bool               g_logout_on_release;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_owner[256];   /* current/last owner ("" = none) */
static int             g_active;       /* active connections for the owner */
static struct timespec g_released_at;  /* when g_active last hit 0 */

static wayrdp_session_hook g_on_claim;   /* fired under g_mu on active 0→1 */
static wayrdp_session_hook g_on_release; /* fired under g_mu on active 1→0 */
static void*               g_hook_ud;

void wayrdp_auth_init(const wayrdp_auth_config* cfg)
{
	g_allow = cfg->allow_users;
	if (cfg->pam_service && *cfg->pam_service)
		g_pam_service = cfg->pam_service;
	g_reconnect_window_s = cfg->reconnect_window_s;
	g_lock_on_release = cfg->lock_on_release;
	g_logout_on_release = cfg->logout_on_release;
}

void wayrdp_auth_set_session_hooks(wayrdp_session_hook on_claim, wayrdp_session_hook on_release,
                                   void* userdata)
{
	g_on_claim = on_claim;
	g_on_release = on_release;
	g_hook_ud = userdata;
}

static bool allowed_user(const char* user)
{
	if (!g_allow || !g_allow[0])
		return true; /* empty allowlist = allow any PAM-authenticated user */
	for (size_t i = 0; g_allow[i]; i++)
		if (strcmp(g_allow[i], user) == 0)
			return true;
	return false;
}

static long elapsed_s(const struct timespec* since)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long)(now.tv_sec - since->tv_sec);
}

/* Claim the single-owner session. Caller holds nothing; this locks internally. */
static bool claim_owner(const char* user)
{
	bool ok = false;
	pthread_mutex_lock(&g_mu);

	const bool unowned = g_owner[0] == '\0';
	const bool same = strcmp(g_owner, user) == 0;
	const bool expired = !unowned && elapsed_s(&g_released_at) >= g_reconnect_window_s;

	/* Exactly ONE active session at a time. A second concurrent connection — even
	 * from the same user — is rejected: two sessions would stream from the one
	 * shared capture and corrupt each other's frames. While no session is active,
	 * the owner (or anyone, once the reconnect window lapses) may claim it. */
	if (g_active > 0)
	{
		wlog_warn("auth: '%s' rejected — a session is already active (owner '%s')", user, g_owner);
	}
	else if (unowned || same || expired)
	{
		snprintf(g_owner, sizeof(g_owner), "%s", user);
		g_active = 1;
		ok = true;
		wlog_info("auth: session claimed by '%s'", user);
		/* Open the capture in lock-step with the claim, still under g_mu so no other
		 * connection can interleave between the release-close and this open. */
		if (g_on_claim)
			g_on_claim(g_hook_ud);
	}
	else
	{
		wlog_warn("auth: '%s' rejected — session held by '%s' (reconnect window)", user, g_owner);
	}

	pthread_mutex_unlock(&g_mu);
	return ok;
}

bool wayrdp_auth_authorize(const char* user)
{
	if (!user || !*user)
	{
		wlog_warn("auth: empty username rejected");
		return false;
	}
	if (!allowed_user(user))
	{
		wlog_warn("auth: '%s' not in allowlist", user);
		return false;
	}
	return claim_owner(user);
}

bool wayrdp_auth_login(const char* user, const char* password)
{
	if (!user || !*user)
	{
		wlog_warn("auth: empty username rejected");
		return false;
	}
	if (!allowed_user(user))
	{
		wlog_warn("auth: '%s' not in allowlist", user);
		return false;
	}
	if (!pam_check(g_pam_service, user, password ? password : ""))
	{
		wlog_warn("auth: PAM rejected '%s'", user);
		return false;
	}
	return claim_owner(user);
}

/* Run `loginctl <verb> [arg]` without a shell (argv exec), so a client-supplied
 * arg can't be interpreted as a command. Returns the exit code, or -1. */
static int run_loginctl(const char* verb, const char* arg)
{
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0)
	{
		if (arg)
			execlp("loginctl", "loginctl", verb, arg, (char*)NULL);
		else
			execlp("loginctl", "loginctl", verb, (char*)NULL);
		_exit(127); /* exec failed */
	}
	int status = 0;
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void wayrdp_auth_logout(const char* user)
{
	if (!user || !*user)
		return;

	bool released = false;
	pthread_mutex_lock(&g_mu);
	if (strcmp(g_owner, user) == 0)
	{
		if (g_active > 0)
			g_active--;
		if (g_active == 0)
		{
			clock_gettime(CLOCK_MONOTONIC, &g_released_at);
			wlog_info("auth: '%s' disconnected — holding session %ds for reconnect", user,
			          g_reconnect_window_s);
			released = true;
			/* Tear the capture down now (option A): the screencast is stateless, so a
			 * reconnect within the window simply re-opens it via the restore token. The
			 * ownership grace window is unaffected. Under g_mu, so it can't race a claim. */
			if (g_on_release)
				g_on_release(g_hook_ud);
		}
	}
	pthread_mutex_unlock(&g_mu);

	if (!released)
		return;

	/* Secure the session on disconnect (see auth.h). Both are best-effort. */
	if (g_logout_on_release)
	{
		/* `user` is client-supplied — run loginctl via execlp with an argv (no
		 * shell), so it can never be interpreted as a command. */
		int rc = run_loginctl("terminate-user", user);
		wlog_info("auth: terminate-user %s (rc=%d)", user, rc);
	}
	else if (g_lock_on_release)
	{
		/* Lock the desktop so the physical screen is protected and reconnect
		 * requires re-auth, without destroying session state. */
		int rc = run_loginctl("lock-session", NULL);
		if (rc != 0)
			rc = run_loginctl("lock-sessions", NULL);
		wlog_info("auth: locked session on disconnect (rc=%d)", rc);
	}
}
