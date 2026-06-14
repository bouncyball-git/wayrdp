#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "log.h"

/* Process-lifetime storage for string values (so cfg can point at them without
 * leaking onto the stack — keeps LSan quiet). */
static char s_bind[256];
static char s_token[1024];
static char s_pam[128];
static char s_ntlm[1024];
static char s_allow[32][256];
static int  s_allow_used;

static char* trim(char* s)
{
	while (*s == ' ' || *s == '\t')
		s++;
	char* end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r'))
		*--end = '\0';
	return s;
}

static bool parse_bool(const char* v)
{
	/* A bare key (empty value) means "enabled". */
	return v[0] == '\0' || strcmp(v, "true") == 0 || strcmp(v, "1") == 0 ||
	       strcmp(v, "yes") == 0 || strcmp(v, "on") == 0;
}

static char* stash(char* dst, size_t cap, const char* v)
{
	snprintf(dst, cap, "%s", v);
	return dst;
}

static void apply(const char* key, const char* val, wayrdp_server_config* cfg, const char** allow,
                  size_t allow_cap, size_t* allow_n)
{
	if (strcmp(key, "bind") == 0)
		cfg->bind = stash(s_bind, sizeof(s_bind), val);
	else if (strcmp(key, "port") == 0)
		cfg->port = (int)strtol(val, NULL, 10);
	else if (strcmp(key, "token") == 0)
		cfg->token_path = stash(s_token, sizeof(s_token), val);
	else if (strcmp(key, "pam-service") == 0)
		cfg->pam_service = stash(s_pam, sizeof(s_pam), val);
	else if (strcmp(key, "reconnect-window") == 0)
		cfg->reconnect_window_s = (int)strtol(val, NULL, 10);
	else if (strcmp(key, "no-lock") == 0)
		cfg->lock_on_release = parse_bool(val) ? 0 : 1;
	else if (strcmp(key, "logout-on-release") == 0)
		cfg->logout_on_release = parse_bool(val);
	else if (strcmp(key, "ntlm-sam") == 0)
		cfg->ntlm_sam = stash(s_ntlm, sizeof(s_ntlm), val);
	else if (strcmp(key, "allow-user") == 0)
	{
		if (*allow_n < allow_cap - 1 && s_allow_used < (int)(sizeof(s_allow) / sizeof(s_allow[0])))
			allow[(*allow_n)++] = stash(s_allow[s_allow_used++], sizeof(s_allow[0]), val);
	}
	else
		wlog_warn("config: unknown key '%s' (ignored)", key);
}

int wayrdp_config_load(const char* path, wayrdp_server_config* cfg, const char** allow,
                       size_t allow_cap, size_t* allow_n)
{
	FILE* f = fopen(path, "re");
	if (!f)
		return 0; /* optional */

	wlog_info("config: loading %s", path);
	char line[2048];
	while (fgets(line, sizeof(line), f))
	{
		char* p = line;
		char* hash = strchr(p, '#');
		if (hash)
			*hash = '\0';
		p = trim(p);
		if (*p == '\0')
			continue;

		/* split on the first '=' or whitespace */
		char* sep = p;
		while (*sep && *sep != '=' && *sep != ' ' && *sep != '\t')
			sep++;
		char* val = "";
		if (*sep)
		{
			const char was = *sep;
			*sep = '\0';
			char* v = trim(sep + 1);
			/* "key = value": the separator was whitespace, so strip a leading '='. */
			if (was != '=' && *v == '=')
				v = trim(v + 1);
			val = v;
		}
		char* key = trim(p);
		if (*key)
			apply(key, val, cfg, allow, allow_cap, allow_n);
	}
	fclose(f);
	return 0;
}
