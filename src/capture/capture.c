#include <errno.h>
#include <stddef.h>

#include "../log.h"
#include "capture.h"

wayrdp_capture* wayrdp_capture_open(const char* restore_token_path)
{
	(void)restore_token_path;
	wlog_todo("capture: portal + PipeWire not yet implemented (PLAN.md Phase 3)");
	return NULL;
}

void wayrdp_capture_info_get(wayrdp_capture* cap, wayrdp_capture_info* info)
{
	(void)cap;
	(void)info;
}

int wayrdp_capture_grab(wayrdp_capture* cap, const uint8_t** bgrx, int* stride)
{
	(void)cap;
	(void)bgrx;
	(void)stride;
	return -ENOSYS;
}

void wayrdp_capture_close(wayrdp_capture* cap)
{
	(void)cap;
}
