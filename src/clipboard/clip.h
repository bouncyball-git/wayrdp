#ifndef WAYRDP_CLIP_H
#define WAYRDP_CLIP_H

#include <freerdp/freerdp.h>
#include <winpr/synch.h>

/* Bidirectional clipboard bridge: the CLIPRDR server channel (over the peer's
 * `vcm`) glued to the Wayland ext-data-control client (wlclip.c). Both are driven
 * on the peer thread — wayrdp_clip_get_handles() hands the loop the channel + the
 * Wayland fd events, and wayrdp_clip_pump() services whichever fired. */

typedef struct wayrdp_clip wayrdp_clip;

/* Open the CLIPRDR channel and connect to the local clipboard. Returns NULL if the
 * channel can't open or no Wayland clipboard is reachable (clipboard then absent,
 * non-fatal to the session). */
wayrdp_clip* wayrdp_clip_open(HANDLE vcm, rdpContext* rdpcontext);

/* Append this subsystem's wait handles (CLIPRDR channel event + Wayland display
 * fd) to out[0..max). Returns the number appended. */
int wayrdp_clip_get_handles(wayrdp_clip* c, HANDLE* out, int max);

/* Service the channel + Wayland once (call each loop tick / when a handle fires).
 * Returns <0 if a connection died (caller should drop clipboard). */
int wayrdp_clip_pump(wayrdp_clip* c);

void wayrdp_clip_close(wayrdp_clip* c);

#endif /* WAYRDP_CLIP_H */
