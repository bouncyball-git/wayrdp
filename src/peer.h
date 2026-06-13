#ifndef WAYRDP_PEER_H
#define WAYRDP_PEER_H

#include <signal.h>

#include <freerdp/listener.h>
#include <freerdp/peer.h>

/* Shared, process-lifetime parameters handed to every peer thread via
 * listener->info / client->ContextExtra. Must outlive all peer threads. */
typedef struct
{
	const char* cert_file;
	const char* key_file;
	const volatile sig_atomic_t* stop;
} wayrdp_peer_params;

/* freerdp_listener PeerAccepted callback: spawns the per-peer thread. */
BOOL wayrdp_peer_accepted(freerdp_listener* listener, freerdp_peer* client);

#endif /* WAYRDP_PEER_H */
