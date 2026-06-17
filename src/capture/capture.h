#ifndef WAYRDP_CAPTURE_H
#define WAYRDP_CAPTURE_H

#include <stdint.h>

#include "../encode/damage.h" /* wayrdp_rect */

/* Wayland capture subsystem: xdg-desktop-portal ScreenCast control plane +
 * PipeWire data plane → BGRx frames. See docs/PLAN.md §6. */

typedef struct wayrdp_capture wayrdp_capture;

typedef struct
{
	int width, height;       /* captured pixel size */
	int origin_x, origin_y;  /* output's logical position (for pointer mapping) */
	int log_w, log_h;        /* output's logical size */
} wayrdp_capture_info;

/* Cursor state from the compositor (SPA_META_Cursor), for forwarding as RDP pointer
 * updates. pos_seq/shape_seq let the consumer detect a move / reshape without
 * holding any lock — re-read when either changes. */
typedef struct
{
	int      present;        /* a cursor has been reported at least once */
	int      x, y;           /* position in captured pixels */
	int      hot_x, hot_y;   /* hotspot within the shape */
	int      width, height;  /* current shape dimensions */
	uint64_t pos_seq;        /* bumps on every position change */
	uint64_t shape_seq;      /* bumps on every shape (bitmap) change */
} wayrdp_cursor_state;

/* Open a capture. `token_path` is the per-display restore-token file (NULL to
 * disable persistence); `prefer_uuid` is the KScreen UUID to capture by preference
 * (NULL/"" = auto: primary, then any enabled+connected). */
wayrdp_capture* wayrdp_capture_open(const char* token_path, const char* prefer_uuid);
void            wayrdp_capture_info_get(wayrdp_capture* cap, wayrdp_capture_info* info);
/* Returns 0 on a fresh frame, >0 for no-change, <0 on error. */
int             wayrdp_capture_grab(wayrdp_capture* cap, const uint8_t** bgrx, int* stride);
/* Compositor damage rects for the most recent grab (out[0..n)); *full means
 * repaint the whole surface. Call right after a 0-return grab. */
int  wayrdp_capture_damage(wayrdp_capture* cap, wayrdp_rect* out, int max, int* full);
/* Force the next grab to deliver a full-surface frame (e.g. a new client connecting
 * onto an idle screen), so the first paint isn't gated on compositor damage. */
void wayrdp_capture_request_full(wayrdp_capture* cap);
/* Re-deliver the current frame on the next grab even if unchanged, without forcing
 * a full repaint — for answering a client RefreshRect on a static screen (the caller
 * supplies the region to encode). */
void wayrdp_capture_redeliver(wayrdp_capture* cap);
/* Pause (active=0) or resume (active=1) the capture. Paused frees the heavy
 * resources (frames/encode/GPU) and drops the compositor's recording indicator
 * while keeping the portal+PipeWire session, so resume is immediate. Used to idle
 * the capture between client connections without paying the portal cost on connect. */
void wayrdp_capture_set_active(wayrdp_capture* cap, int active);

/* Snapshot the current cursor position/metadata (cheap; safe to call every poll). */
void wayrdp_capture_cursor(wayrdp_capture* cap, wayrdp_cursor_state* out);
/* Copy the current cursor shape as packed BGRA (top-down, width*height*4) into dst.
 * Returns bytes written, or 0 if there's no shape or dst is too small. */
int  wayrdp_capture_cursor_shape(wayrdp_capture* cap, uint8_t* dst, int dst_cap);
void wayrdp_capture_close(wayrdp_capture* cap);

#endif /* WAYRDP_CAPTURE_H */
