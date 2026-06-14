#ifndef WAYRDP_DAMAGE_H
#define WAYRDP_DAMAGE_H

/* A changed rectangle of the surface. The damage itself now comes from the
 * compositor's PipeWire VideoDamage metadata (see capture/pipewire.c) rather than
 * a CPU diff — the capture accumulates it and the session sends only those rects
 * via ClearCodec. This header just defines the shared rect type. */

typedef struct
{
	int x, y, w, h;
} wayrdp_rect;

#endif /* WAYRDP_DAMAGE_H */
