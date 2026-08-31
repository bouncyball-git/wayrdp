#ifndef WAYRDP_LOG_H
#define WAYRDP_LOG_H

#include <stdio.h> /* kept: call sites historically rely on log.h providing stdio */

/* Minimal logging front-end. Defaults to stderr with the classic "[info]  " style
 * prefixes; wlog_use_syslog() (--syslog) reroutes wayrdp's own messages to syslog(3)
 * with proper severities — under systemd that means real journal priorities, so
 * `journalctl -p warning -t wayrdp` works. wlog_set_level() (--log-level) filters
 * below a threshold. The wlog_* macros keep the call-site API unchanged. */

typedef enum
{
	WLOG_LVL_DEBUG = 0, /* verbose tracing — opt in with --log-level debug */
	WLOG_LVL_TODO = 1,  /* dev notes */
	WLOG_LVL_INFO = 2,  /* the default floor */
	WLOG_LVL_WARN = 3,
	WLOG_LVL_ERROR = 4,
} wlog_lvl;

void wlog_emit(wlog_lvl lvl, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

/* Drop messages below `min`. Default is WLOG_LVL_INFO, so debug tracing is opt-in. */
void wlog_set_level(wlog_lvl min);

/* Parse "debug" / "info" / "warn" / "error" (also accepts "warning"). Returns the
 * level, or -1 for an unknown name. */
int wlog_level_from_string(const char* s);

/* From now on send wayrdp's own lines to syslog(3) as `ident`, under `facility`
 * (a LOG_* constant; pass -1 for the LOG_DAEMON default). stderr itself is untouched
 * — FreeRDP/ffmpeg output stays there unless the WLog appender is switched too
 * (main.c does that alongside this call). */
void wlog_use_syslog(const char* ident, int facility);

/* Parse a syslog facility name: daemon (default), user, local0..local7, auth,
 * authpriv, syslog. Returns the LOG_* constant, or -1 if the name is unknown. */
int wlog_facility_from_string(const char* s);

#define wlog_debug(fmt, ...) wlog_emit(WLOG_LVL_DEBUG, fmt, ##__VA_ARGS__)
#define wlog_info(fmt, ...)  wlog_emit(WLOG_LVL_INFO, fmt, ##__VA_ARGS__)
#define wlog_warn(fmt, ...)  wlog_emit(WLOG_LVL_WARN, fmt, ##__VA_ARGS__)
#define wlog_error(fmt, ...) wlog_emit(WLOG_LVL_ERROR, fmt, ##__VA_ARGS__)
#define wlog_todo(fmt, ...)  wlog_emit(WLOG_LVL_TODO, fmt, ##__VA_ARGS__)

#endif /* WAYRDP_LOG_H */
