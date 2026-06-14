#ifndef WAYRDP_H264_H
#define WAYRDP_H264_H

#include <stdint.h>

#include <freerdp/channels/rdpgfx.h>

/* AVC420 / H.264 codec (internal to the encode subsystem; public interface is
 * encoder.h). Wraps FreeRDP's h264_context, which picks a hardware (VAAPI/NVENC)
 * or x264 backend internally. */

#include <stdbool.h>

#include "encoder.h" /* wayrdp_h264_encoder */

typedef struct wayrdp_h264 wayrdp_h264;

/* Whether an H.264 encoder (the `enc` backend, AUTO = first that works) can be
 * opened at width x height. Used to decide whether to negotiate AVC420, so the
 * confirmed codec never diverges from what the session can stream. */
bool wayrdp_h264_available(int width, int height, wayrdp_h264_encoder enc);

/* Open an H.264 encoder. bitrate_kbps <= 0 selects an automatic, resolution-
 * scaled bitrate; `enc` selects the backend (AUTO tries NVENC → VAAPI → x264).
 * Returns NULL if no backend could be opened. */
wayrdp_h264* wayrdp_h264_open(int width, int height, int bitrate_kbps, wayrdp_h264_encoder enc);

/* Encode one full-frame BGRx buffer into an AVC420 bitmap stream (H.264 data +
 * region metablock). *out is valid until the next frame/close. Returns 0 on a
 * new frame, >0 if there was no new data, <0 on error. */
int wayrdp_h264_frame(wayrdp_h264* h, const uint8_t* bgrx, int stride,
                      RDPGFX_AVC420_BITMAP_STREAM* out);

/* Like wayrdp_h264_frame, but the AVC420 metablock advertises `rects` for blit
 * (the H.264 image is still the full surface, so temporal prediction stays
 * intact), and `force_key` requests an IDR keyframe — set it when AVC resumes
 * after a gap so a P-frame never references a frame the client lacks. */
int wayrdp_h264_frame_regions(wayrdp_h264* h, const uint8_t* bgrx, int stride,
                              const wayrdp_rect* rects, int n, int force_key,
                              RDPGFX_AVC420_BITMAP_STREAM* out);

void wayrdp_h264_close(wayrdp_h264* h);

#endif /* WAYRDP_H264_H */
