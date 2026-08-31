#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

#include "log.h"

static int g_use_syslog;                  /* 0 = stderr (default), 1 = syslog(3) */
static wlog_lvl g_min_level = WLOG_LVL_INFO; /* default floor; debug is opt-in */

void wlog_set_level(wlog_lvl min)
{
	g_min_level = min;
}

int wlog_level_from_string(const char* s)
{
	if (!s)
		return -1;
	if (strcmp(s, "debug") == 0)
		return WLOG_LVL_DEBUG;
	if (strcmp(s, "todo") == 0)
		return WLOG_LVL_TODO;
	if (strcmp(s, "info") == 0)
		return WLOG_LVL_INFO;
	if (strcmp(s, "warn") == 0 || strcmp(s, "warning") == 0)
		return WLOG_LVL_WARN;
	if (strcmp(s, "error") == 0)
		return WLOG_LVL_ERROR;
	return -1;
}

int wlog_facility_from_string(const char* s)
{
	static const struct
	{
		const char* name;
		int         value;
	} tbl[] = {
		{ "daemon", LOG_DAEMON },   { "user", LOG_USER },       { "auth", LOG_AUTH },
		{ "authpriv", LOG_AUTHPRIV }, { "syslog", LOG_SYSLOG },
		{ "local0", LOG_LOCAL0 },   { "local1", LOG_LOCAL1 },   { "local2", LOG_LOCAL2 },
		{ "local3", LOG_LOCAL3 },   { "local4", LOG_LOCAL4 },   { "local5", LOG_LOCAL5 },
		{ "local6", LOG_LOCAL6 },   { "local7", LOG_LOCAL7 },
	};
	if (!s)
		return -1;
	for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
		if (strcmp(s, tbl[i].name) == 0)
			return tbl[i].value;
	return -1;
}

void wlog_use_syslog(const char* ident, int facility)
{
	openlog(ident ? ident : "wayrdp", LOG_PID, facility >= 0 ? facility : LOG_DAEMON);
	g_use_syslog = 1;
}

static const char* prefix(wlog_lvl l)
{
	switch (l)
	{
		case WLOG_LVL_ERROR: return "[error] ";
		case WLOG_LVL_WARN: return "[warn]  ";
		case WLOG_LVL_TODO: return "[TODO]  ";
		case WLOG_LVL_DEBUG: return "[debug] ";
		default: return "[info]  ";
	}
}

static int severity(wlog_lvl l)
{
	switch (l)
	{
		case WLOG_LVL_ERROR: return LOG_ERR;
		case WLOG_LVL_WARN: return LOG_WARNING;
		case WLOG_LVL_TODO: return LOG_DEBUG;
		case WLOG_LVL_DEBUG: return LOG_DEBUG;
		default: return LOG_INFO;
	}
}

void wlog_emit(wlog_lvl lvl, const char* fmt, ...)
{
	if (lvl < g_min_level)
		return;

	va_list ap;
	va_start(ap, fmt);
	if (g_use_syslog)
		vsyslog(severity(lvl), fmt, ap);
	else
	{
		/* Format first, then a single fprintf, so concurrent threads (peer, capture,
		 * PipeWire, audio) can't interleave halves of two lines. */
		char line[2048];
		vsnprintf(line, sizeof(line), fmt, ap);
		fprintf(stderr, "%s%s\n", prefix(lvl), line);
	}
	va_end(ap);
}
