#ifndef WAYRDP_PWAUDIO_H
#define WAYRDP_PWAUDIO_H

#include <stddef.h>

/* PipeWire capture of the default sink's monitor — the mix of everything the Linux
 * session is playing — as interleaved S16LE 48 kHz stereo, delivered to a callback
 * on its own thread. Used to feed RDPSND (audio.c). */

typedef struct wayrdp_pwaudio wayrdp_pwaudio;

/* `on_samples` receives interleaved S16LE stereo PCM (`bytes` = frames*4) on the
 * PipeWire thread. Returns NULL if capture can't start. */
wayrdp_pwaudio* wayrdp_pwaudio_open(void (*on_samples)(void* user, const void* pcm, size_t bytes),
                                    void* user);

void wayrdp_pwaudio_close(wayrdp_pwaudio* a);

#endif /* WAYRDP_PWAUDIO_H */
