#ifndef WAYRDP_CAPTURE_H
#define WAYRDP_CAPTURE_H

#include <stdint.h>

/* Wayland capture subsystem: xdg-desktop-portal ScreenCast control plane +
 * PipeWire data plane → BGRx frames. See docs/PLAN.md §6. */

typedef struct wayrdp_capture wayrdp_capture;

typedef struct
{
	int width, height;       /* captured pixel size */
	int origin_x, origin_y;  /* output's logical position (for pointer mapping) */
	int log_w, log_h;        /* output's logical size */
} wayrdp_capture_info;

wayrdp_capture* wayrdp_capture_open(const char* restore_token_path);
void            wayrdp_capture_info_get(wayrdp_capture* cap, wayrdp_capture_info* info);
/* Returns 0 on a fresh frame, >0 for no-change, <0 on error. */
int             wayrdp_capture_grab(wayrdp_capture* cap, const uint8_t** bgrx, int* stride);
void            wayrdp_capture_close(wayrdp_capture* cap);

#endif /* WAYRDP_CAPTURE_H */
