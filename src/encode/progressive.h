#ifndef WAYRDP_PROGRESSIVE_H
#define WAYRDP_PROGRESSIVE_H

#include <stddef.h>
#include <stdint.h>

/* RemoteFX Progressive codec (internal to the encode subsystem; the public
 * interface is encoder.h). */

typedef struct wayrdp_progressive wayrdp_progressive;

wayrdp_progressive* wayrdp_progressive_open(int width, int height);

/* 0 = new data (sets out/out_len), >0 = no change, <0 = error. */
int wayrdp_progressive_frame(wayrdp_progressive* p, const uint8_t* bgrx, int stride,
                             const uint8_t** out, size_t* out_len);

void wayrdp_progressive_close(wayrdp_progressive* p);

#endif /* WAYRDP_PROGRESSIVE_H */
