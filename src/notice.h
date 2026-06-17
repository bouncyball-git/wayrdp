#ifndef WAYRDP_NOTICE_H
#define WAYRDP_NOTICE_H

#include <stdint.h>

#include <freerdp/server/rdpgfx.h>

#include "encode/encoder.h"

/* Render a centered two-line text notice and push it to surface `surface_id`
 * (w x h) as a single full-surface GFX frame. Used when no capture/display is
 * available, so the client sees an explanation instead of a black screen.
 * `line2` may be NULL. Returns 0 on success, -1 on failure. */
int wayrdp_notice_show(RdpgfxServerContext* gfx, uint16_t surface_id, int w, int h,
                       wayrdp_codec codec, wayrdp_h264_encoder h264_enc, int bitrate_kbps,
                       const char* line1, const char* line2);

#endif /* WAYRDP_NOTICE_H */
