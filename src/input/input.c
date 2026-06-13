#include <stddef.h>

#include "../log.h"
#include "input.h"

wayrdp_input* wayrdp_input_open(const wayrdp_input_geometry* geom)
{
	(void)geom;
	wlog_todo("input: uinput keyboard + pointer not yet implemented (PLAN.md Phase 5)");
	return NULL;
}

void wayrdp_input_key(wayrdp_input* in, int scancode, bool extended, bool down)
{
	(void)in;
	(void)scancode;
	(void)extended;
	(void)down;
}

void wayrdp_input_motion(wayrdp_input* in, int x, int y)
{
	(void)in;
	(void)x;
	(void)y;
}

void wayrdp_input_button(wayrdp_input* in, int button, bool down)
{
	(void)in;
	(void)button;
	(void)down;
}

void wayrdp_input_close(wayrdp_input* in)
{
	(void)in;
}
