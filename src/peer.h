#ifndef WAYRDP_PEER_H
#define WAYRDP_PEER_H

#include <signal.h>

#include <freerdp/freerdp.h>
#include <freerdp/listener.h>
#include <freerdp/peer.h>
#include <freerdp/server/rdpgfx.h>

/* Shared, process-lifetime parameters handed to every peer thread via
 * listener->info / client->ContextExtra. Must outlive all peer threads. */
typedef struct
{
	const char* cert_file;
	const char* key_file;
	const volatile sig_atomic_t* stop;
} wayrdp_peer_params;

/* Per-peer context (extends rdpContext). Owns the virtual channel manager and the
 * RDPGFX server channel. Grows with capture/encode state in later phases. */
typedef struct
{
	rdpContext           _p;
	HANDLE               vcm;
	RdpgfxServerContext* gfx;
	BOOL                 gfx_opened; /* GFX dynamic channel Open() succeeded */
	BOOL                 caps_ready; /* CapsConfirm sent + surface created */
	UINT16               surface_id;
} wayrdp_peer_context;

/* freerdp_listener PeerAccepted callback: spawns the per-peer thread. */
BOOL wayrdp_peer_accepted(freerdp_listener* listener, freerdp_peer* client);

#endif /* WAYRDP_PEER_H */
