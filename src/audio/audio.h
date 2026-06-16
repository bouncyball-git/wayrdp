#ifndef WAYRDP_AUDIO_H
#define WAYRDP_AUDIO_H

#include <freerdp/freerdp.h>
#include <winpr/synch.h>

/* Server→client audio: the RDPSND server channel (over the peer's `vcm`) fed by a
 * PipeWire capture of the session's sink monitor (pwaudio.c). Both run their own
 * threads — no peer-loop integration; the peer just opens and closes it. */

typedef struct wayrdp_audio wayrdp_audio;

/* Open RDPSND and start capturing the session output. Returns NULL if the channel
 * can't open (client didn't request audio) or capture is unavailable. */
wayrdp_audio* wayrdp_audio_open(HANDLE vcm, rdpContext* rdpcontext);

void wayrdp_audio_close(wayrdp_audio* a);

#endif /* WAYRDP_AUDIO_H */
