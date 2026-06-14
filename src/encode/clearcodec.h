#ifndef WAYRDP_CLEARCODEC_H
#define WAYRDP_CLEARCODEC_H

#include <stddef.h>
#include <stdint.h>

#include "damage.h" /* wayrdp_rect */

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

/* Encode a sub-rectangle (rx,ry,rw,rh) of the BGRx buffer — the damage path sends
 * one ClearCodec command per changed rect (docs/MULTICODEC.md P2a). The emitted
 * stream is a self-contained rw×rh tile the client blits at (rx,ry). The rect
 * must lie within the surface the encoder was opened for. Same return contract as
 * _frame; the output buffer is reused, so consume it before the next call. */
int wayrdp_clearcodec_frame_rect(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride, int rx,
                                 int ry, int rw, int rh, const uint8_t** out, size_t* out_len);

/* One encoded rect's wire bytes (encoder-owned, valid until the next call). */
typedef struct
{
	const uint8_t* data;
	size_t         length;
} wayrdp_cc_out;

/* Encode `n` damage rects in one shot, each into its own encoder-owned buffer
 * (out[0..n)), seqNumbers stamped in rect order. Rects covering many pixels are
 * encoded across worker threads; small frames stay single-threaded. The whole
 * batch is one captured frame, so the caller sends out[] in order within a single
 * StartFrame/EndFrame. Returns 0, or <0 on error. */
int wayrdp_clearcodec_frame_rects(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                                  const wayrdp_rect* rects, int n, wayrdp_cc_out* out);

/* Two-phase variant for the region scheduler: encode_rects produces the wire
 * bytes for all rects with the seqNumber byte left 0 (no seq consumed); then for
 * each rect actually sent as ClearCodec, in send order, call seq_stamp(idx) to
 * write the next seqNumber into out[idx]. Rects routed to AVC are simply not
 * stamped, so the ClearCodec seqNumber stays contiguous over sent commands. */
int wayrdp_clearcodec_encode_rects(wayrdp_clearcodec* c, const uint8_t* bgrx, int stride,
                                   const wayrdp_rect* rects, int n, wayrdp_cc_out* out);
void wayrdp_clearcodec_seq_stamp(wayrdp_clearcodec* c, int idx);

void wayrdp_clearcodec_close(wayrdp_clearcodec* c);

#endif /* WAYRDP_CLEARCODEC_H */
