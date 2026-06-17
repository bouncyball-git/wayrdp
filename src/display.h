#ifndef WAYRDP_DISPLAY_H
#define WAYRDP_DISPLAY_H

#include <stddef.h>

/* Enumerate the compositor's outputs (KDE/KWin via kscreen-doctor) enriched with the
 * monitor's EDID model + serial (read from /sys/class/drm). Used to key portal
 * restore tokens per display (uuid) and to pick which output to capture. */

#define WAYRDP_DISPLAY_MAX 16

typedef struct
{
	char uuid[48];      /* KScreen output UUID (stable per EDID+connector) — the token key */
	char connector[32]; /* connector / port, e.g. "DP-1", "HDMI-A-3" */
	char model[32];     /* EDID monitor name, e.g. "DELL U2410" ("" if unknown) */
	char serial[24];    /* EDID serial string ("" if unknown) */
	int  x, y, w, h;    /* logical geometry */
	int  enabled;       /* output is enabled in the compositor */
	int  connected;     /* a display is connected to the port */
	int  primary;       /* kscreen priority == 1 */
} wayrdp_display;

/* Fill out[0..max) with the current outputs. Returns the count (>=0), or -1 on
 * failure to query the compositor. */
int wayrdp_display_list(wayrdp_display* out, int max);

/* Human label "MODEL @ CONNECTOR (SERIAL)" (for the token file). */
void wayrdp_display_label(const wayrdp_display* d, char* buf, size_t n);

#endif /* WAYRDP_DISPLAY_H */
