#ifndef WAYRDP_H264_H
#define WAYRDP_H264_H

#include <stdint.h>

#include <freerdp/channels/rdpgfx.h>

/* AVC420 / H.264 codec (internal to the encode subsystem; public interface is
 * encoder.h). Wraps FreeRDP's h264_context, which picks a hardware (VAAPI/NVENC)
 * or x264 backend internally. */

#include <stdbool.h>

typedef struct wayrdp_h264 wayrdp_h264;

/* Whether an H.264 encoder backend can actually encode at width x height (probes
 * new + reset at that exact size — the part that fails if a backend can't handle
 * the resolution). Used to decide whether to negotiate AVC420, so the confirmed
 * codec never diverges from what the session can stream. */
bool wayrdp_h264_available(int width, int height);

/* Open an H.264 encoder. bitrate_kbps <= 0 selects an automatic, resolution-
 * scaled bitrate. Returns NULL if no H.264 backend is available. */
wayrdp_h264* wayrdp_h264_open(int width, int height, int bitrate_kbps);

/* Encode one full-frame BGRx buffer into an AVC420 bitmap stream (H.264 data +
 * region metablock). *out is valid until the next frame/close. Returns 0 on a
 * new frame, >0 if there was no new data, <0 on error. */
int wayrdp_h264_frame(wayrdp_h264* h, const uint8_t* bgrx, int stride,
                      RDPGFX_AVC420_BITMAP_STREAM* out);

void wayrdp_h264_close(wayrdp_h264* h);

#endif /* WAYRDP_H264_H */
