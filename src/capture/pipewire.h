#ifndef WAYRDP_PIPEWIRE_H
#define WAYRDP_PIPEWIRE_H

#include <stdint.h>

#include "../encode/damage.h" /* wayrdp_rect */
#include "capture.h"          /* wayrdp_cursor_state */

/* PipeWire data plane: attach a pw_stream to the portal-provided node and
 * deliver packed 32-bit BGRx frames. The pw thread loop owns all callbacks; the
 * frame buffer is mutex-guarded. Ported from the Go prototype's capture/pw.go. */

typedef struct wayrdp_pw wayrdp_pw;

/* Attach to PipeWire node `node_id` on `fd` (ownership of fd passes to PipeWire)
 * and block until the first frame arrives. Returns NULL on failure. */
wayrdp_pw* wayrdp_pw_open(int fd, uint32_t node_id);

/* Current negotiated geometry. */
void wayrdp_pw_dims(wayrdp_pw* p, int* w, int* h, int* stride);

/* Copy the latest frame into an internal buffer and point bgrx/stride at it
 * (valid until the next grab). Returns 0 on a fresh frame, >0 if none yet,
 * <0 on stream error. */
int wayrdp_pw_grab(wayrdp_pw* p, const uint8_t** bgrx, int* stride);

/* Compositor damage rects for the most recent grab, written to out[0..n). *full
 * is set when the whole surface should be repainted (first frame, no damage meta,
 * or too many rects). Call after a 0-return grab, on the same thread. */
int wayrdp_pw_damage(wayrdp_pw* p, wayrdp_rect* out, int max, int* full);

/* Make the next grab return the current buffer as a full-surface frame even if no
 * new frame has arrived (a consumer connecting onto an idle, undamaged screen).
 * One-shot: cleared once that grab is served. */
void wayrdp_pw_request_full(wayrdp_pw* p);

/* Re-deliver the current buffer on the next grab even if unchanged, but WITHOUT
 * forcing full damage — the consumer supplies the region (a client RefreshRect on
 * an otherwise static screen). One-shot. */
void wayrdp_pw_redeliver(wayrdp_pw* p);

/* Cursor (SPA_META_Cursor) accessors — see the capture.h equivalents. */
void wayrdp_pw_cursor(wayrdp_pw* p, wayrdp_cursor_state* out);
int  wayrdp_pw_cursor_shape(wayrdp_pw* p, uint8_t* dst, int dst_cap);

/* Pause (active=0) or resume (active=1) frame production. While paused the
 * compositor stops feeding the node and drops the recording indicator; resume is
 * immediate since the negotiated format is retained. */
void wayrdp_pw_set_active(wayrdp_pw* p, int active);

void wayrdp_pw_close(wayrdp_pw* p);

#endif /* WAYRDP_PIPEWIRE_H */
