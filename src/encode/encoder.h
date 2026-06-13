#ifndef WAYRDP_ENCODER_H
#define WAYRDP_ENCODER_H

#include <stddef.h>
#include <stdint.h>

/* Encode subsystem: RemoteFX Progressive (RDPGFX codec 0x0009) via FreeRDP's
 * progressive_compress, fed BGRX32 directly. AVC420 lands later. See PLAN.md §6. */

typedef struct wayrdp_encoder wayrdp_encoder;

wayrdp_encoder* wayrdp_encoder_open(int width, int height);
/* Returns 0 on success (out/out_len set), >0 for no-change, <0 on error. */
int             wayrdp_encoder_frame(wayrdp_encoder* enc, const uint8_t* bgrx, int stride,
                                     const uint8_t** out, size_t* out_len);
void            wayrdp_encoder_close(wayrdp_encoder* enc);

#endif /* WAYRDP_ENCODER_H */
