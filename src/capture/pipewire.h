#ifndef WAYRDP_PIPEWIRE_H
#define WAYRDP_PIPEWIRE_H

#include <stdint.h>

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

void wayrdp_pw_close(wayrdp_pw* p);

#endif /* WAYRDP_PIPEWIRE_H */
