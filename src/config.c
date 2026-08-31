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
static char s_capdisplay[64];
static char s_pam[128];
static char s_ntlm[1024];
static char s_log[1024];
static char s_loglevel[16];
static char s_syslogfac[16];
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
	else if (strcmp(key, "respect-client-resolution") == 0)
		cfg->respect_client_res = parse_bool(val);
	else if (strcmp(key, "capture-display") == 0)
		cfg->capture_display = stash(s_capdisplay, sizeof(s_capdisplay), val);
	else if (strcmp(key, "pam-service") == 0)
		cfg->pam_service = stash(s_pam, sizeof(s_pam), val);
	else if (strcmp(key, "reconnect-window") == 0)
		cfg->reconnect_window_s = (int)strtol(val, NULL, 10);
	else if (strcmp(key, "capture-idle-timeout") == 0)
		cfg->capture_idle_timeout_s = (int)strtol(val, NULL, 10);
	else if (strcmp(key, "lock-on-release") == 0)
		cfg->lock_on_release = parse_bool(val);
	else if (strcmp(key, "logout-on-release") == 0)
		cfg->logout_on_release = parse_bool(val);
	else if (strcmp(key, "ntlm-sam") == 0)
	{
		/* A set ntlm-sam key is the NLA master switch (NLA when the file then exists,
		 * else TLS fallback). Expand a leading ~/ since config values aren't shell-
		 * expanded. */
		const char* home = getenv("HOME");
		if (val[0] == '~' && val[1] == '/' && home)
		{
			char exp[1024];
			snprintf(exp, sizeof(exp), "%s/%s", home, val + 2);
			cfg->ntlm_sam = stash(s_ntlm, sizeof(s_ntlm), exp);
		}
		else
			cfg->ntlm_sam = stash(s_ntlm, sizeof(s_ntlm), val);
	}
	else if (strcmp(key, "h264-bitrate") == 0)
		cfg->h264_bitrate_kbps = (int)strtol(val, NULL, 10);
	else if (strcmp(key, "h264-encoder") == 0)
		cfg->h264_encoder = wayrdp_h264_encoder_from_string(val);
	else if (strcmp(key, "codec") == 0)
		cfg->codec_pref = wayrdp_codec_pref_from_string(val);
	else if (strcmp(key, "no-avc") == 0)
	{
		if (parse_bool(val))
			cfg->codec_pref = WAYRDP_CODEC_PREF_NO_AVC;
	}
	else if (strcmp(key, "clipboard") == 0)
		cfg->clipboard = parse_bool(val);
	else if (strcmp(key, "audio") == 0)
		cfg->audio = parse_bool(val);
	else if (strcmp(key, "log") == 0)
		cfg->log_path = stash(s_log, sizeof(s_log), val);
	else if (strcmp(key, "syslog") == 0)
		cfg->use_syslog = parse_bool(val);
	else if (strcmp(key, "log-level") == 0)
		cfg->log_level = stash(s_loglevel, sizeof(s_loglevel), val);
	else if (strcmp(key, "syslog-facility") == 0)
		cfg->syslog_facility = stash(s_syslogfac, sizeof(s_syslogfac), val);
	else if (strcmp(key, "allow-user") == 0)
	{
		if (*allow_n < allow_cap - 1 && s_allow_used < (int)(sizeof(s_allow) / sizeof(s_allow[0])))
			allow[(*allow_n)++] = stash(s_allow[s_allow_used++], sizeof(s_allow[0]), val);
	}
	else
		wlog_warn("config: unknown key '%s' (ignored)", key);
}

/* Parse one mutable, NUL-terminated line. */
static void parse_line(char* line, wayrdp_server_config* cfg, const char** allow, size_t allow_cap,
                       size_t* allow_n)
{
	char* p = line;
	char* hash = strchr(p, '#');
	if (hash)
		*hash = '\0';
	p = trim(p);
	if (*p == '\0')
		return;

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

void wayrdp_config_parse(const char* data, size_t len, wayrdp_server_config* cfg,
                         const char** allow, size_t allow_cap, size_t* allow_n)
{
	char* buf = malloc(len + 1);
	if (!buf)
		return;
	memcpy(buf, data, len);
	buf[len] = '\0';

	char* save = NULL;
	for (char* line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
		parse_line(line, cfg, allow, allow_cap, allow_n);

	free(buf);
}

int wayrdp_config_load(const char* path, wayrdp_server_config* cfg, const char** allow,
                       size_t allow_cap, size_t* allow_n)
{
	FILE* f = fopen(path, "re");
	if (!f)
		return 0; /* optional */

	wlog_info("config: loading %s", path);
	if (fseek(f, 0, SEEK_END) == 0)
	{
		long sz = ftell(f);
		rewind(f);
		if (sz > 0 && sz < (4 << 20))
		{
			char* buf = malloc((size_t)sz);
			if (buf)
			{
				size_t n = fread(buf, 1, (size_t)sz, f);
				wayrdp_config_parse(buf, n, cfg, allow, allow_cap, allow_n);
				free(buf);
			}
		}
	}
	fclose(f);
	return 0;
}
