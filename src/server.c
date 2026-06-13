#include "server.h"
#include "log.h"

int wayrdp_server_run(const wayrdp_server_config* cfg)
{
	wlog_info("server: bind=%s port=%d", cfg->bind ? cfg->bind : "0.0.0.0", cfg->port);
	wlog_todo("RDP listener (freerdp_listener + peer accept) not yet implemented "
	          "(PLAN.md Phase 1)");
	return 0;
}
