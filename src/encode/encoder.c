#include <errno.h>
#include <stddef.h>

#include "../log.h"
#include "encoder.h"

wayrdp_encoder* wayrdp_encoder_open(int width, int height)
{
	(void)width;
	(void)height;
	wlog_todo("encode: RemoteFX Progressive not yet implemented (PLAN.md Phase 4)");
	return NULL;
}

int wayrdp_encoder_frame(wayrdp_encoder* enc, const uint8_t* bgrx, int stride,
                         const uint8_t** out, size_t* out_len)
{
	(void)enc;
	(void)bgrx;
	(void)stride;
	(void)out;
	(void)out_len;
	return -ENOSYS;
}

void wayrdp_encoder_close(wayrdp_encoder* enc)
{
	(void)enc;
}
