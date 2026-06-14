#ifndef WAYRDP_PORTAL_H
#define WAYRDP_PORTAL_H

#include <stdbool.h>
#include <stdint.h>

/* xdg-desktop-portal ScreenCast control plane (sd-bus). A pure ScreenCast
 * session (persistable, restore-token), NOT RemoteDesktop — KDE refuses to
 * persist a session that includes RemoteDesktop, so input goes via uinput
 * instead. Ported from the Go prototype's portal/portal.go. */

typedef struct wayrdp_portal wayrdp_portal;

/* ScreenCast cursor modes (org.freedesktop.portal.ScreenCast cursor_mode bitmask).
 * METADATA keeps the cursor OUT of the captured frame (so mouse-move generates no
 * frame damage) but delivers its shape+position as PipeWire SPA_META_Cursor, which
 * we forward as RDP pointer updates — the only way touch clients (Android/iOS) get
 * a cursor. Falls back transparently if the compositor doesn't offer it. */
#define WAYRDP_CURSOR_HIDDEN   1u
#define WAYRDP_CURSOR_EMBEDDED 2u
#define WAYRDP_CURSOR_METADATA 4u

typedef struct
{
	int      fd;       /* PipeWire remote fd; ownership passes to the caller */
	uint32_t node_id;  /* PipeWire node to attach to */
	bool     have_geom;
	int      x, y;     /* logical position of the captured output (pointer mapping) */
	int      w, h;     /* size reported by the portal */
} wayrdp_portal_stream;

/* Negotiate a persistent ScreenCast session and open the PipeWire remote. On
 * first use this pops a one-time consent dialog; with a cached restore token
 * (token_path, NULL to disable) subsequent calls are silent. The D-Bus
 * connection is kept open — the session lives until wayrdp_portal_close().
 * Fills *out and returns the portal handle, or NULL on failure. */
wayrdp_portal* wayrdp_portal_open(const char* token_path, unsigned cursor_mode,
                                  wayrdp_portal_stream* out);

/* Close the D-Bus connection (ends the session). Does NOT close the fd in the
 * stream result — that has been handed to PipeWire. */
void wayrdp_portal_close(wayrdp_portal* p);

#endif /* WAYRDP_PORTAL_H */
