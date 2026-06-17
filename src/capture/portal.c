#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <systemd/sd-bus.h>

#include "../log.h"
#include "portal.h"

#define PORTAL_DEST  "org.freedesktop.portal.Desktop"
#define PORTAL_PATH  "/org/freedesktop/portal/desktop"
#define IFACE_SC     "org.freedesktop.portal.ScreenCast"
#define IFACE_REQ    "org.freedesktop.portal.Request"

#define SOURCE_MONITOR  1u /* ScreenCast source type: monitor */
#define PERSIST_PERMANENT 2u /* persist mode: persistent (restore token) */

/* Portal Response wait budgets. CreateSession/SelectSources are quick, no-UI calls.
 * Start is where the backend may show the "select what to share" picker: with a saved
 * token we expect a SILENT restore (sub-second), so a short budget — if it elapses the
 * token was rejected (e.g. the saved monitor is gone) and a picker is up that nobody
 * can answer on a headless box, so fail fast instead of hanging. With no token it's a
 * genuine first-consent prompt, so wait for the human. */
#define PORTAL_OP_TIMEOUT_MS      15000u
#define PORTAL_RESTORE_TIMEOUT_MS 10000u
#define PORTAL_CONSENT_TIMEOUT_MS 120000u

struct wayrdp_portal
{
	sd_bus* bus;
	char    sender[256]; /* unique name, ':' stripped, '.'→'_' */
	int     seq;
	char    session[512]; /* session_handle path */
};

/* ----- restore-token persistence ----- */

static char* read_token(const char* path)
{
	if (!path)
		return NULL;
	FILE* f = fopen(path, "re");
	if (!f)
		return NULL;
	char* line = NULL;
	size_t n = 0;
	ssize_t len = getline(&line, &n, f);
	fclose(f);
	if (len <= 0)
	{
		free(line);
		return NULL;
	}
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		line[--len] = '\0';
	if (line[0] == '\0')
	{
		free(line);
		return NULL;
	}
	return line;
}

static void write_token(const char* path, const char* tok)
{
	if (!path || !tok)
		return;
	FILE* f = fopen(path, "we");
	if (!f)
		return;
	fputs(tok, f);
	fclose(f);
}

/* ----- Request/Response plumbing ----- */

struct response
{
	char         expected[512];
	int          done;
	uint32_t     code;
	sd_bus_message* results; /* a{sv}, ref'd for the caller to parse */
};

static int on_response(sd_bus_message* m, void* userdata, sd_bus_error* err)
{
	struct response* r = userdata;
	(void)err;
	const char* path = sd_bus_message_get_path(m);
	if (!path || strcmp(path, r->expected) != 0)
		return 0; /* not our request */

	if (sd_bus_message_read(m, "u", &r->code) < 0)
		return 0;
	/* The remaining a{sv} results are parsed by the caller. */
	r->results = sd_bus_message_ref(m);
	r->done = 1;
	return 0;
}

/* Open a method-call message and append the leading object-path args, returning
 * it positioned to receive the trailing a{sv} options. */
static int new_call(struct wayrdp_portal* p, const char* method, sd_bus_message** out)
{
	return sd_bus_message_new_method_call(p->bus, out, PORTAL_DEST, PORTAL_PATH, IFACE_SC, method);
}

/* Append one {sv} entry with a uint32 value (message must be inside an a{sv}). */
static int append_u(sd_bus_message* m, const char* key, uint32_t val)
{
	return sd_bus_message_append(m, "{sv}", key, "u", val);
}
static int append_s(sd_bus_message* m, const char* key, const char* val)
{
	return sd_bus_message_append(m, "{sv}", key, "s", val);
}
static int append_b(sd_bus_message* m, const char* key, int val)
{
	return sd_bus_message_append(m, "{sv}", key, "b", val);
}

/* Send `call` (which returns the Request handle path), then pump the bus until
 * the matching Response signal arrives. On success *results holds the a{sv}
 * (caller unrefs). Returns 0 on portal response code 0, <0 otherwise. */
/* Returns 0 on success, -2 if no Response arrived within timeout_ms, -1 on any other
 * error (bus failure, or the request ended with a non-zero/cancelled code). */
static int await_request(struct wayrdp_portal* p, const char* token, sd_bus_message* call,
                         sd_bus_message** results, unsigned timeout_ms)
{
	int           rc = -1;
	sd_bus_slot*  slot = NULL;
	sd_bus_error  err = SD_BUS_ERROR_NULL;
	sd_bus_message* reply = NULL;
	struct response resp = { 0 };

	snprintf(resp.expected, sizeof(resp.expected),
	         "/org/freedesktop/portal/desktop/request/%s/%s", p->sender, token);

	int r = sd_bus_match_signal(p->bus, &slot, PORTAL_DEST, resp.expected, IFACE_REQ, "Response",
	                            on_response, &resp);
	if (r < 0)
	{
		wlog_error("portal: match_signal: %s", strerror(-r));
		goto out;
	}

	r = sd_bus_call(p->bus, call, 0, &err, &reply);
	if (r < 0)
	{
		wlog_error("portal: call failed: %s", err.message ? err.message : strerror(-r));
		goto out;
	}

	/* Pump until the Response signal fires (a first-consent run waits on a human). */
	for (unsigned waited_ms = 0; !resp.done && waited_ms < timeout_ms;)
	{
		r = sd_bus_process(p->bus, NULL);
		if (r < 0)
		{
			wlog_error("portal: bus process: %s", strerror(-r));
			goto out;
		}
		if (r > 0)
			continue; /* progress made; check again */
		r = sd_bus_wait(p->bus, 200000 /* us */);
		if (r < 0)
		{
			wlog_error("portal: bus wait: %s", strerror(-r));
			goto out;
		}
		waited_ms += 200;
	}

	if (!resp.done)
	{
		wlog_error("portal: timed out waiting for Response (%ums)", timeout_ms);
		rc = -2;
		goto out;
	}
	if (resp.code != 0)
	{
		wlog_error("portal: request ended with code %u (1=cancelled by user)", resp.code);
		goto out;
	}

	*results = resp.results; /* ownership to caller */
	resp.results = NULL;
	rc = 0;

out:
	if (resp.results)
		sd_bus_message_unref(resp.results);
	sd_bus_error_free(&err);
	if (reply)
		sd_bus_message_unref(reply);
	if (slot)
		sd_bus_slot_unref(slot);
	return rc;
}

/* ----- result parsing ----- */

/* Read an (ii)/(uu) variant pair (e.g. "position", "size"). Always consumes the
 * variant. Returns 1 if a pair was read, 0 if skipped. */
static int read_pair_variant(sd_bus_message* m, int* a, int* b)
{
	char        type;
	const char* sig = NULL;
	if (sd_bus_message_peek_type(m, &type, &sig) <= 0 || type != 'v' || !sig)
		return 0;

	if (strcmp(sig, "(ii)") != 0 && strcmp(sig, "(uu)") != 0)
	{
		sd_bus_message_skip(m, "v");
		return 0;
	}

	int got = 0;
	sd_bus_message_enter_container(m, 'v', sig);
	sd_bus_message_enter_container(m, 'r', sig[1] == 'i' ? "ii" : "uu");
	if (sig[1] == 'i')
	{
		int32_t x = 0, y = 0;
		if (sd_bus_message_read(m, "ii", &x, &y) >= 0)
		{
			*a = x;
			*b = y;
			got = 1;
		}
	}
	else
	{
		uint32_t x = 0, y = 0;
		if (sd_bus_message_read(m, "uu", &x, &y) >= 0)
		{
			*a = (int)x;
			*b = (int)y;
			got = 1;
		}
	}
	sd_bus_message_exit_container(m); /* r */
	sd_bus_message_exit_container(m); /* v */
	return got;
}

/* Parse the streams a(ua{sv}); fill the first stream's node id + geometry. */
static int parse_streams(sd_bus_message* m, wayrdp_portal_stream* out)
{
	int found = 0;
	if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") < 0)
		return -1;

	while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0)
	{
		uint32_t node = 0;
		sd_bus_message_read(m, "u", &node);

		if (!found)
		{
			out->node_id = node;
			out->have_geom = false;
		}

		if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0)
		{
			while (sd_bus_message_enter_container(m, 'e', "sv") > 0)
			{
				const char* key = NULL;
				sd_bus_message_read(m, "s", &key);
				if (!found && key && strcmp(key, "position") == 0)
				{
					if (read_pair_variant(m, &out->x, &out->y))
						out->have_geom = true;
				}
				else if (!found && key && strcmp(key, "size") == 0)
				{
					read_pair_variant(m, &out->w, &out->h);
				}
				else
				{
					sd_bus_message_skip(m, "v");
				}
				sd_bus_message_exit_container(m); /* e */
			}
			sd_bus_message_exit_container(m); /* a{sv} */
		}
		sd_bus_message_exit_container(m); /* r */
		found = 1;
	}
	sd_bus_message_exit_container(m); /* a */
	return found ? 0 : -1;
}

/* Find a top-level a{sv} string entry by key; returns a strdup'd value or NULL.
 * Consumes the whole dict. */
static char* find_string(sd_bus_message* m, const char* want)
{
	char* result = NULL;
	if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
		return NULL;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0)
	{
		const char* key = NULL;
		sd_bus_message_read(m, "s", &key);
		if (key && strcmp(key, want) == 0)
		{
			const char* val = NULL;
			if (sd_bus_message_read(m, "v", "s", &val) >= 0 && val)
				result = strdup(val);
		}
		else
		{
			sd_bus_message_skip(m, "v");
		}
		sd_bus_message_exit_container(m); /* e */
	}
	sd_bus_message_exit_container(m); /* a */
	return result;
}

/* ----- the negotiation steps ----- */

static void next_token(struct wayrdp_portal* p, char* buf, size_t n)
{
	snprintf(buf, n, "wayrdp%d", ++p->seq);
}

static int do_create_session(struct wayrdp_portal* p)
{
	char token[32];
	char stoken[48];
	next_token(p, token, sizeof(token));
	snprintf(stoken, sizeof(stoken), "wayrdpsess%d", p->seq);

	sd_bus_message* call = NULL;
	if (new_call(p, "CreateSession", &call) < 0)
		return -1;
	sd_bus_message_open_container(call, 'a', "{sv}");
	append_s(call, "session_handle_token", stoken);
	append_s(call, "handle_token", token);
	sd_bus_message_close_container(call);

	sd_bus_message* res = NULL;
	int             rc = await_request(p, token, call, &res, PORTAL_OP_TIMEOUT_MS);
	sd_bus_message_unref(call);
	if (rc < 0)
		return -1;

	char* sh = find_string(res, "session_handle");
	sd_bus_message_unref(res);
	if (!sh)
	{
		wlog_error("portal: CreateSession returned no session_handle");
		return -1;
	}
	snprintf(p->session, sizeof(p->session), "%s", sh);
	free(sh);
	return 0;
}

static int do_select_sources(struct wayrdp_portal* p, unsigned cursor_mode, const char* restore_tok)
{
	char token[32];
	next_token(p, token, sizeof(token));

	sd_bus_message* call = NULL;
	if (new_call(p, "SelectSources", &call) < 0)
		return -1;
	sd_bus_message_append(call, "o", p->session);
	sd_bus_message_open_container(call, 'a', "{sv}");
	append_u(call, "types", SOURCE_MONITOR);
	append_b(call, "multiple", 0);
	append_u(call, "cursor_mode", cursor_mode);
	append_u(call, "persist_mode", PERSIST_PERMANENT);
	if (restore_tok)
		append_s(call, "restore_token", restore_tok);
	append_s(call, "handle_token", token);
	sd_bus_message_close_container(call);

	sd_bus_message* res = NULL;
	int             rc = await_request(p, token, call, &res, PORTAL_OP_TIMEOUT_MS);
	sd_bus_message_unref(call);
	if (rc < 0)
		return -1;
	sd_bus_message_unref(res);
	return 0;
}

static int do_start(struct wayrdp_portal* p, const char* token_path, int have_token,
                    wayrdp_portal_stream* out)
{
	char token[32];
	next_token(p, token, sizeof(token));

	sd_bus_message* call = NULL;
	if (new_call(p, "Start", &call) < 0)
		return -1;
	sd_bus_message_append(call, "o", p->session);
	sd_bus_message_append(call, "s", ""); /* parent_window */
	sd_bus_message_open_container(call, 'a', "{sv}");
	append_s(call, "handle_token", token);
	sd_bus_message_close_container(call);

	/* With a saved token expect a silent restore (short budget); without one this is a
	 * genuine first-consent prompt, so allow the human time to pick a monitor. */
	sd_bus_message* res = NULL;
	int             rc = await_request(p, token, call, &res,
	                                   have_token ? PORTAL_RESTORE_TIMEOUT_MS : PORTAL_CONSENT_TIMEOUT_MS);
	sd_bus_message_unref(call);
	if (rc == -2 && have_token)
	{
		/* The saved token wasn't honoured (the captured monitor is gone — e.g. all
		 * displays powered off), so the portal raised the interactive picker, which
		 * nobody can answer headlessly. Fail fast with an actionable message instead
		 * of blocking. */
		wlog_error("portal: saved screen-share could not be restored and the interactive monitor "
		           "picker can't be answered (headless / displays off). Capture aborted — provide "
		           "an always-present output (a dummy/EDID plug or forced connector) and re-pick it "
		           "with 'wayrdp --reset-consent'.");
		return -1;
	}
	if (rc < 0)
		return -1;

	/* Refresh the restore token, then parse the streams. find_string and
	 * parse_streams each rewind the dict via enter/exit, but a sd_bus_message is
	 * read once forward — so re-read into a fresh cursor by ref-reading twice is
	 * not possible. Parse both in a single pass instead. */
	int parsed = -1;
	if (sd_bus_message_enter_container(res, 'a', "{sv}") >= 0)
	{
		while (sd_bus_message_enter_container(res, 'e', "sv") > 0)
		{
			const char* key = NULL;
			sd_bus_message_read(res, "s", &key);
			if (key && strcmp(key, "restore_token") == 0)
			{
				const char* tok = NULL;
				if (sd_bus_message_read(res, "v", "s", &tok) >= 0 && tok && *tok)
					write_token(token_path, tok);
			}
			else if (key && strcmp(key, "streams") == 0)
			{
				if (sd_bus_message_enter_container(res, 'v', "a(ua{sv})") >= 0)
				{
					parsed = parse_streams(res, out);
					sd_bus_message_exit_container(res); /* v */
				}
			}
			else
			{
				sd_bus_message_skip(res, "v");
			}
			sd_bus_message_exit_container(res); /* e */
		}
		sd_bus_message_exit_container(res); /* a */
	}
	sd_bus_message_unref(res);

	if (parsed < 0)
	{
		wlog_error("portal: Start returned no usable streams");
		return -1;
	}
	return 0;
}

static int do_open_pw_remote(struct wayrdp_portal* p, int* out_fd)
{
	sd_bus_error    err = SD_BUS_ERROR_NULL;
	sd_bus_message* reply = NULL;
	sd_bus_message* call = NULL;

	if (new_call(p, "OpenPipeWireRemote", &call) < 0)
		return -1;
	sd_bus_message_append(call, "o", p->session);
	sd_bus_message_open_container(call, 'a', "{sv}");
	sd_bus_message_close_container(call);

	int r = sd_bus_call(p->bus, call, 0, &err, &reply);
	sd_bus_message_unref(call);
	if (r < 0)
	{
		wlog_error("portal: OpenPipeWireRemote: %s", err.message ? err.message : strerror(-r));
		sd_bus_error_free(&err);
		return -1;
	}

	int fd = -1;
	r = sd_bus_message_read(reply, "h", &fd);
	/* The fd is owned by the reply message; dup it so it survives unref. */
	int dup_fd = (r >= 0 && fd >= 0) ? dup(fd) : -1;
	sd_bus_message_unref(reply);
	sd_bus_error_free(&err);

	if (dup_fd < 0)
	{
		wlog_error("portal: OpenPipeWireRemote gave no fd");
		return -1;
	}
	*out_fd = dup_fd;
	return 0;
}

wayrdp_portal* wayrdp_portal_open(const char* token_path, unsigned cursor_mode,
                                  wayrdp_portal_stream* out)
{
	struct wayrdp_portal* p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;

	int r = sd_bus_open_user(&p->bus);
	if (r < 0)
	{
		wlog_error("portal: cannot connect to session bus: %s", strerror(-r));
		free(p);
		return NULL;
	}

	const char* unique = NULL;
	if (sd_bus_get_unique_name(p->bus, &unique) < 0 || !unique)
	{
		wlog_error("portal: no unique bus name");
		goto fail;
	}
	/* sender = unique name without leading ':' and with '.'→'_' */
	{
		const char* src = (unique[0] == ':') ? unique + 1 : unique;
		size_t      j = 0;
		for (size_t i = 0; src[i] && j < sizeof(p->sender) - 1; i++)
			p->sender[j++] = (src[i] == '.') ? '_' : src[i];
		p->sender[j] = '\0';
	}

	char* restore_tok = read_token(token_path);

	if (do_create_session(p) < 0)
		goto fail_tok;
	if (do_select_sources(p, cursor_mode, restore_tok) < 0)
		goto fail_tok;
	if (do_start(p, token_path, restore_tok != NULL, out) < 0)
		goto fail_tok;
	if (do_open_pw_remote(p, &out->fd) < 0)
		goto fail_tok;

	free(restore_tok);
	return p;

fail_tok:
	free(restore_tok);
fail:
	sd_bus_flush_close_unref(p->bus);
	free(p);
	return NULL;
}

void wayrdp_portal_close(wayrdp_portal* p)
{
	if (!p)
		return;
	if (p->bus)
		sd_bus_flush_close_unref(p->bus);
	free(p);
}
