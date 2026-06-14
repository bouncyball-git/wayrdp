#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../log.h"
#include "pointer.h"

static int clampi(int v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

/* Read the total logical desktop size from `kscreen-doctor -j` (KDE). The
 * top-level screen.currentSize already holds the logical bounding box of all
 * enabled outputs, so we only need that one field. Returns 0 on success. */
int wayrdp_pointer_parse_desktop(const char* json, int* w, int* h)
{
	/* The top-level screen.currentSize is the logical bounding box of all enabled
	 * outputs. "currentSize" is unique to the screen object (outputs have
	 * currentModeId, not currentSize), so a direct scan is safe. */
	const char* cs = strstr(json, "\"currentSize\"");
	if (!cs)
		return -1;
	const char* wp = strstr(cs, "\"width\"");
	const char* hp = strstr(cs, "\"height\"");
	if (!wp || !hp)
		return -1;
	const char* wc = strchr(wp, ':');
	const char* hc = strchr(hp, ':');
	if (!wc || !hc)
		return -1;
	int ww = atoi(wc + 1);
	int hh = atoi(hc + 1);
	if (ww <= 0 || hh <= 0)
		return -1;
	*w = ww;
	*h = hh;
	return 0;
}

static int query_desktop_bbox(int* w, int* h)
{
	FILE* p = popen("kscreen-doctor -j 2>/dev/null", "r");
	if (!p)
		return -1;

	/* The screen object comes after the (large) outputs array, so read it all. */
	size_t cap = 1 << 16, len = 0;
	char*  buf = malloc(cap);
	if (!buf)
	{
		pclose(p);
		return -1;
	}
	for (;;)
	{
		if (len + 4096 > cap)
		{
			cap *= 2;
			char* nb = realloc(buf, cap);
			if (!nb)
				break;
			buf = nb;
		}
		size_t n = fread(buf + len, 1, 4096, p);
		len += n;
		if (n < 4096)
			break;
	}
	pclose(p);

	/* Ensure room for the NUL terminator (len can equal cap above). */
	char* nb = realloc(buf, len + 1);
	if (nb)
		buf = nb;
	buf[len] = '\0';

	int ret = wayrdp_pointer_parse_desktop(buf, w, h);
	free(buf);
	return ret;
}

int wayrdp_pointer_desktop_size(int* w, int* h)
{
	return query_desktop_bbox(w, h);
}

int wayrdp_pointer_geometry(const wayrdp_capture_info* cap, wayrdp_input_geometry* out)
{
	out->out_x = cap->origin_x;
	out->out_y = cap->origin_y;
	out->out_w = cap->log_w > 0 ? cap->log_w : cap->width;
	out->out_h = cap->log_h > 0 ? cap->log_h : cap->height;
	out->surface_w = cap->width;
	out->surface_h = cap->height;

	int dw = 0, dh = 0;
	if (query_desktop_bbox(&dw, &dh) == 0)
	{
		out->desk_w = dw;
		out->desk_h = dh;
		wlog_info("input: desktop %dx%d, captured output %dx%d at (%d,%d)", dw, dh, out->out_w,
		          out->out_h, out->out_x, out->out_y);
	}
	else
	{
		/* No compositor query — assume the captured output is the whole desktop. */
		out->desk_w = out->out_x + out->out_w;
		out->desk_h = out->out_y + out->out_h;
		wlog_warn("input: could not query desktop size (kscreen-doctor); assuming single "
		          "output %dx%d",
		          out->desk_w, out->desk_h);
	}
	return 0;
}

void wayrdp_pointer_map(const wayrdp_input_geometry* g, int rdp_x, int rdp_y, int* abs_x,
                        int* abs_y)
{
	int x = g->out_x + (g->surface_w > 0 ? rdp_x * g->out_w / g->surface_w : rdp_x);
	int y = g->out_y + (g->surface_h > 0 ? rdp_y * g->out_h / g->surface_h : rdp_y);
	*abs_x = clampi(x, 0, g->desk_w - 1);
	*abs_y = clampi(y, 0, g->desk_h - 1);
}
