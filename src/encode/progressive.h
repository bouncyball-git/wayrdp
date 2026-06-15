#ifndef WAYRDP_PROGRESSIVE_H
#define WAYRDP_PROGRESSIVE_H

#include <stddef.h>
#include <stdint.h>

#include "damage.h" /* wayrdp_rect */

/* RemoteFX Progressive codec (internal to the encode subsystem; the public
 * interface is encoder.h). */

typedef struct wayrdp_progressive wayrdp_progressive;

wayrdp_progressive* wayrdp_progressive_open(int width, int height);

/* Encode the surface, limited to the damaged region: only the tiles intersecting
 * `rects[0..n)` are compressed (the client keeps the rest), which is what makes a
 * mostly-static screen cheap. `full` (or n<=0) encodes the whole surface — used
 * for forced repaints. The decoder positions tiles by their own coordinates, so
 * the caller still issues a single full-surface SurfaceCommand.
 * 0 = new data (sets out/out_len), >0 = no change, <0 = error. */
int wayrdp_progressive_frame(wayrdp_progressive* p, const uint8_t* bgrx, int stride,
                             const wayrdp_rect* rects, int n, int full, const uint8_t** out,
                             size_t* out_len);

void wayrdp_progressive_close(wayrdp_progressive* p);

#endif /* WAYRDP_PROGRESSIVE_H */
