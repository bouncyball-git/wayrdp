#ifndef WAYRDP_CLEARCODEC_H
#define WAYRDP_CLEARCODEC_H

#include <stddef.h>
#include <stdint.h>

/* ClearCodec lossless codec (RDPGFX 0x0008), internal to the encode subsystem;
 * the public interface is encoder.h. MS-RDPEGFX 2.2.4.1.
 *
 * FreeRDP ships only a ClearCodec *decoder* (clear_decompress); clear_compress is
 * a deprecated stub. So unlike progressive.c (a thin wrapper over FreeRDP's real
 * progressive_compress), this is a from-scratch encoder. It uses the residual
 * (BGR run-length) layer only — the same lossless, full-coverage strategy
 * IronRDP's encoder uses — and verifies byte-for-byte against FreeRDP's decoder
 * (our conformance oracle, equivalent to mstsc). */

typedef struct wayrdp_clearcodec wayrdp_clearcodec;

wayrdp_clearcodec* wayrdp_clearcodec_open(int width, int height);

/* Encode one full-frame BGRx buffer (stride bytes per row). On success sets
 * out/out_len to an encoder-owned buffer valid until the next frame/close.
 * 0 = new data, <0 = error. (Never returns >0: ClearCodec always emits a frame;
 * upstream capture already drops unchanged frames.) */
int wayrdp_clearcodec_frame(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                            const uint8_t** out, size_t* out_len);

void wayrdp_clearcodec_close(wayrdp_clearcodec* c);

#endif /* WAYRDP_CLEARCODEC_H */
