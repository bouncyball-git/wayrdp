#ifndef WAYRDP_DAMAGE_H
#define WAYRDP_DAMAGE_H

#include <stddef.h>
#include <stdint.h>

/* Per-frame damage tracking: which rectangles of the surface changed since the
 * last frame, so the session sends only those instead of the whole screen
 * (docs/MULTICODEC.md P2a). This is the dominant fix for full-frame bandwidth —
 * a static desktop produces zero rects.
 *
 * Detection is an exact per-tile compare against a retained copy of the previous
 * frame (no hashing → no false-negatives that would leave stale pixels on
 * screen). Changed tiles are coalesced into a small set of rectangles. */

typedef struct
{
	int x, y, w, h;
} wayrdp_rect;

typedef struct wayrdp_damage wayrdp_damage;

/* Track an w×h surface on a `tile`×`tile` grid (tile e.g. 64). NULL on failure. */
wayrdp_damage* wayrdp_damage_new(int w, int h, int tile);

/* Compare `bgrx` (BGRx, `stride` bytes/row) to the previous frame and write the
 * changed rectangles into rects[0..max_rects). Returns the rect count, or 0 if
 * nothing changed (caller skips the frame). The first call after _new()/_reset()
 * reports the whole surface so the client gets a full initial paint. If the dirty
 * set is too fragmented to fit max_rects, returns a single bounding-box rect. */
int wayrdp_damage_compute(wayrdp_damage* d, const uint8_t* bgrx, int stride, wayrdp_rect* rects,
                          int max_rects);

/* Force the next compute() to report the full surface (after a resize / surface
 * recreate / requested keyframe). */
void wayrdp_damage_reset(wayrdp_damage* d);

void wayrdp_damage_free(wayrdp_damage* d);

#endif /* WAYRDP_DAMAGE_H */
