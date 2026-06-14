#ifndef WAYRDP_POINTER_H
#define WAYRDP_POINTER_H

#include "capture/capture.h"
#include "input/input.h"

/* RDP coordinates → compositor logical coordinates. See docs/PLAN.md §4, §5. */

/* Fill the input geometry: the desktop bounding box comes from the compositor
 * (kscreen-doctor on KDE); the captured output sub-rect and surface size come
 * from the capture. If the desktop extent can't be determined it falls back to
 * the captured output (correct for a single-monitor layout). Returns 0. */
int wayrdp_pointer_geometry(const wayrdp_capture_info* cap, wayrdp_input_geometry* out);

/* Map an RDP surface coordinate into an absolute logical desktop coordinate,
 * clamped to the desktop bounds. */
void wayrdp_pointer_map(const wayrdp_input_geometry* g, int rdp_x, int rdp_y, int* abs_x,
                        int* abs_y);

/* Total logical desktop size from the compositor (kscreen-doctor on KDE).
 * Returns 0 on success. */
int wayrdp_pointer_desktop_size(int* w, int* h);

/* Parse screen.currentSize {width,height} from a NUL-terminated kscreen JSON
 * string (the fuzzable seam). Returns 0 on success, -1 otherwise. */
int wayrdp_pointer_parse_desktop(const char* json, int* w, int* h);

#endif /* WAYRDP_POINTER_H */
