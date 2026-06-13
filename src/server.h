#ifndef WAYRDP_SERVER_H
#define WAYRDP_SERVER_H

#include <signal.h>

typedef struct
{
	const char* bind;                   /* listen address, NULL = all interfaces */
	int         port;                   /* listen port */
	const char* token_path;             /* portal restore-token cache path */
	const volatile sig_atomic_t* stop;  /* set by signal handler → graceful stop */
} wayrdp_server_config;

/* Run the RDP listener until *cfg->stop becomes nonzero. Returns 0 on clean
 * shutdown, <0 on fatal error. */
int wayrdp_server_run(const wayrdp_server_config* cfg);

#endif /* WAYRDP_SERVER_H */
