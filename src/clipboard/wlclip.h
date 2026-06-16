#ifndef WAYRDP_WLCLIP_H
#define WAYRDP_WLCLIP_H

#include <stddef.h>
#include <stdint.h>

/* Wayland ext-data-control client: read and write the compositor clipboard
 * (selection) without a visible window, on the user's $WAYLAND_DISPLAY (kwin
 * advertises ext_data_control_manager_v1). Byte/MIME-oriented; the CLIPRDR layer
 * (clip.c) maps RDP formats ↔ MIME types and converts payloads.
 *
 * Driven on the peer thread (no internal thread): the wl_display fd is exposed for
 * the peer event loop; wayrdp_wlclip_dispatch() pumps pending events. */

typedef struct wayrdp_wlclip wayrdp_wlclip;

typedef struct
{
	/* The local selection changed: `mimes[0..n)` are the offered MIME types (NULL/0
	 * = cleared). Fires only for selections owned by OTHER clients, so it is safe to
	 * forward to the RDP client without echoing our own offers back. */
	void (*on_selection)(void* user, const char* const* mimes, int n);
	/* A local app is pasting OUR offered selection (set via wayrdp_wlclip_offer): it
	 * wants `mime` written to `fd`. Takes ownership of `fd` — write the bytes (which
	 * the CLIPRDR layer fetches from the RDP client) and close it. */
	void (*on_send)(void* user, const char* mime, int fd);
	/* Our offered selection was replaced by another owner — drop pending send state. */
	void (*on_cancelled)(void* user);
} wayrdp_wlclip_callbacks;

/* Connect to $WAYLAND_DISPLAY and bind the data-control manager + seat. Returns
 * NULL if unavailable (no display, protocol absent). */
wayrdp_wlclip* wayrdp_wlclip_open(const wayrdp_wlclip_callbacks* cb, void* user);

/* The wl_display fd, for adding to the peer loop's wait set (readable → dispatch). */
int wayrdp_wlclip_fd(wayrdp_wlclip* w);

/* Flush outbound requests and dispatch any pending events (firing callbacks).
 * Returns <0 if the display connection died. */
int wayrdp_wlclip_dispatch(wayrdp_wlclip* w);

/* Synchronously read the current local selection's data for `mime` into a freshly
 * malloc'd buffer (caller frees). Returns 0 on success, <0 on error/none. */
int wayrdp_wlclip_read(wayrdp_wlclip* w, const char* mime, uint8_t** out, size_t* len);

/* Become the selection owner, offering `mimes[0..n)`. A subsequent local paste
 * fires on_send. Replaces any previous offer. */
int wayrdp_wlclip_offer(wayrdp_wlclip* w, const char* const* mimes, int n);

void wayrdp_wlclip_close(wayrdp_wlclip* w);

#endif /* WAYRDP_WLCLIP_H */
