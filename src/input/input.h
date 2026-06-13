#ifndef WAYRDP_INPUT_H
#define WAYRDP_INPUT_H

#include <stdbool.h>

/* Input subsystem: uinput keyboard + absolute pointer. The abs device is ranged
 * to the desktop bounding box; RDP surface coords map into the captured output's
 * logical sub-rect (layout/HiDPI-independent). See docs/PLAN.md §4, §6. */

typedef struct wayrdp_input wayrdp_input;

typedef struct
{
	int desk_x, desk_y, desk_w, desk_h;  /* desktop bounding box */
	int out_x, out_y, out_w, out_h;      /* captured output sub-rect */
} wayrdp_input_geometry;

wayrdp_input* wayrdp_input_open(const wayrdp_input_geometry* geom);
void          wayrdp_input_key(wayrdp_input* in, int scancode, bool extended, bool down);
void          wayrdp_input_motion(wayrdp_input* in, int x, int y);
void          wayrdp_input_button(wayrdp_input* in, int button, bool down);
void          wayrdp_input_close(wayrdp_input* in);

#endif /* WAYRDP_INPUT_H */
