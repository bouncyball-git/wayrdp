#ifndef WAYRDP_AUTH_H
#define WAYRDP_AUTH_H

#include <stdbool.h>

/* Access control: PAM password auth + an admin-user allowlist + a single-owner
 * session model with a reconnect window. See docs/PLAN.md §7 Phase 6.
 *
 * NLA note: RDP NLA verifies an NTLM response, which needs the password hash —
 * PAM only verifies cleartext. So PAM auth runs in the Logon callback on the
 * TLS-only path (cleartext-over-TLS). NLA, when enabled, validates against an
 * NTLM SAM file instead (a separate credential store; see --ntlm-sam). */

typedef struct
{
	const char* const* allow_users; /* NULL-terminated allowlist (NULL/empty = allow all) */
	const char*        pam_service; /* PAM service name (e.g. "wayrdp") */
	int                reconnect_window_s; /* grace period to hold the session for the owner */
	/* Action when the owner disconnects (active connections reach 0):
	 *  - default (both false): leave the session as-is — the local desktop keeps
	 *    running unlocked; reconnect within the grace window resumes without re-auth.
	 *  - lock_on_release: loginctl lock-session — opt-in hardening that protects the
	 *    physical screen and forces re-auth on reconnect, while keeping session state.
	 *  - logout_on_release: loginctl terminate-user — destructive, for multi-user
	 *    setups only; takes precedence over locking when set. */
	bool lock_on_release;
	bool logout_on_release;
} wayrdp_auth_config;

/* Store config and initialise the ownership state. Call once at startup. */
void wayrdp_auth_init(const wayrdp_auth_config* cfg);

/* Session lifecycle hooks, fired in lock-step with single-owner ownership and from
 * inside its critical section: on_claim when a session is claimed (active 0→1),
 * on_release when the owner's last connection drops (active 1→0). This lets the
 * server open/close the shared capture exactly while a client is connected — so the
 * compositor screencast is never held on an idle server. Both run under the
 * ownership lock (so open and close can't interleave with another claim); keep them
 * short. Pass NULL to disable. Call once at startup, after wayrdp_auth_init. */
typedef void (*wayrdp_session_hook)(void* userdata);
void wayrdp_auth_set_session_hooks(wayrdp_session_hook on_claim, wayrdp_session_hook on_release,
                                   void* userdata);

/* Authenticate (PAM) + authorize (allowlist) + claim the single-owner session.
 * Returns true only if all three pass. (TLS-only path with a cleartext password.) */
bool wayrdp_auth_login(const char* user, const char* password);

/* Authorize (allowlist) + claim the single-owner session, WITHOUT a PAM check —
 * for the NLA path, where the library already verified the NTLM credentials. */
bool wayrdp_auth_authorize(const char* user);

/* Release the session owned by `user` (call on disconnect). Starts the reconnect
 * window; the slot is freed for others once it elapses. */
void wayrdp_auth_logout(const char* user);

#endif /* WAYRDP_AUTH_H */
