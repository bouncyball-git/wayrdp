#ifndef WAYRDP_INPUT_H
#define WAYRDP_INPUT_H

#include <stdbool.h>

/* Input subsystem: a uinput virtual device (keyboard + absolute pointer). The
 * compositor reads it through libinput like real hardware — no portal, no
 * consent, only write access to /dev/uinput. See docs/PLAN.md §4, §6.
 *
 * Pointer mapping (the hard-won part): libinput stretches an absolute device
 * across the WHOLE logical desktop, so the device's ABS range is the desktop
 * extent and RDP surface coordinates are mapped into the captured output's
 * logical sub-rectangle. */

typedef struct wayrdp_input wayrdp_input;

typedef struct
{
	int desk_w, desk_h;       /* logical desktop extent → uinput ABS range */
	int out_x, out_y;         /* captured output logical offset */
	int out_w, out_h;         /* captured output logical size */
	int surface_w, surface_h; /* RDP surface size (capture pixels) */
} wayrdp_input_geometry;

wayrdp_input* wayrdp_input_open(const wayrdp_input_geometry* geom);

/* scancode: RDP AT set-1 scancode; extended: E0-prefixed key; down: press/release. */
void wayrdp_input_key(wayrdp_input* in, int scancode, bool extended, bool down);

/* x,y: RDP surface coordinates (capture pixels). */
void wayrdp_input_motion(wayrdp_input* in, int x, int y);

/* button: 1=left 2=middle 3=right 4/5=wheel up/down 6/7=hwheel 8/9=X1/X2.
 * Wheel "buttons" emit one notch on down and ignore up. */
void wayrdp_input_button(wayrdp_input* in, int button, bool down);

void wayrdp_input_close(wayrdp_input* in);

#endif /* WAYRDP_INPUT_H */
