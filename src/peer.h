#ifndef WAYRDP_PEER_H
#define WAYRDP_PEER_H

#include <signal.h>

#include <freerdp/freerdp.h>
#include <freerdp/listener.h>
#include <freerdp/peer.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpgfx.h>

#include "capture/capture.h"
#include "input/input.h"
#include "session.h"

/* Shared, process-lifetime parameters handed to every peer thread via
 * listener->info / client->ContextExtra. Must outlive all peer threads. */
typedef struct
{
	const char*                  cert_file;
	const char*                  key_file;
	const char*                  token_path;        /* portal restore-token cache (lazy capture open) */
	const char*                  capture_display;   /* preferred display UUID to capture (NULL = auto) */
	int                          respect_client_res; /* honour the client's requested resolution */
	const char*                  ntlm_sam;          /* NLA NTLM SAM file; NULL = TLS-only + PAM */
	int                          h264_bitrate_kbps; /* AVC420 bitrate; <=0 = auto */
	wayrdp_h264_encoder          h264_encoder;      /* AVC420 backend preference */
	wayrdp_codec_pref            codec_pref;        /* AUTO, or force ClearCodec */
	int                          clipboard;    /* CLIPRDR clipboard redirection enabled */
	int                          audio;        /* RDPSND audio output enabled */
	wayrdp_capture*              capture;      /* shared live capture, NULL until opened */
	volatile int                 capture_failed; /* background capture open failed (no display) */
	const volatile sig_atomic_t* stop;
} wayrdp_peer_params;

/* Per-peer context (extends rdpContext). Owns the virtual channel manager, the
 * RDPGFX server channel, and (while streaming) the capture→encode→send session. */
typedef struct
{
	rdpContext           _p;
	HANDLE               vcm;
	RdpgfxServerContext* gfx;
	DispServerContext*   disp;        /* MS-RDPEDISP: the client's requested viewport size */
	BOOL                 disp_opened;
	/* Size the client asked for via Display Control (0 = never asked). We cannot
	 * resize a physical monitor, so we downscale the view into it instead. */
	int                  fit_w, fit_h;
	int                  fit_pending;       /* a new request arrived; rebuild the stream */
	int                  respect_client_res; /* from params; 0 = always stream 1:1 */
	BOOL                 gfx_opened;      /* GFX dynamic channel Open() succeeded */
	BOOL                 caps_ready;      /* CapsConfirm sent + surface created */
	BOOL                 resize_requested; /* DesktopResize to capture size issued */
	BOOL                 resizing;         /* following a host resolution change; the GFX
	                                        * surface is rebuilt on the next reactivation */
	/* Which monitor the client is shown: 0 = the whole desktop (one surface per
	 * monitor), 1..N = cropped to that monitor. Switched live by Ctrl+Alt+<n> — the
	 * capture is unchanged, we just stream a different region and resize the client. */
	int                  view_mode;
	int                  view_pending; /* hotkey request; -1 = none */
	int                  view_x, view_y;         /* view origin within the capture */
	int                  view_src_w, view_src_h; /* view size in CAPTURE pixels (pre-scale) */
	int                  n_monitors;     /* monitors in the capture (1 = nothing to crop) */
	int                  mod_ctrl, mod_alt; /* modifier state, for the switch hotkey */
	UINT16               surface_id; /* base/first surface id */
	/* Streamed surfaces: one covering the whole capture normally, or one per monitor
	 * when the grab is the whole multi-output desktop (filled by wayrdp_gfx_*). */
	wayrdp_surface_region surfaces[WAYRDP_MAX_SURFACES];
	int                   n_surfaces;
	int                  cap_w, cap_h;         /* VIEW size = the client desktop (0 if none) */
	int                  capture_w, capture_h; /* full capture size, for host-resize detection */
	wayrdp_codec         codec;        /* negotiated codec (set at CapsConfirm) */
	wayrdp_codec_pref    codec_pref;   /* operator preference (from params) */
	wayrdp_h264_encoder  h264_encoder; /* AVC420 backend preference (from params) */
	wayrdp_session*      session;      /* owned; created once GFX is ready */
	wayrdp_input*        input;        /* owned; uinput device (NULL if unavailable) */
	BOOL                 authenticated; /* Logon succeeded → must release on teardown */
	char                 owner_user[256];
	/* Cursor forwarding: last shape seq sent, to detect a shape change (position is
	 * not forwarded — the client tracks it locally). 0 = nothing sent yet. */
	uint64_t             cur_shape_seq;
	/* Client sent Suppress Output (minimized / lost focus): pause all graphics +
	 * pointer sends until it allows output again, else it protocol-errors. */
	BOOL                 output_suppressed;
	BOOL                 notice_shown;    /* a status notice is currently painted (no capture) */
	int                  notice_kind;     /* which notice: 0 none, 1 connecting, 2 no-display */
	struct wayrdp_clip*  clip;            /* CLIPRDR⇄Wayland clipboard bridge (NULL = off) */
	BOOL                 clip_attempted;  /* tried to open the clipboard bridge once */
	struct wayrdp_audio* audio;           /* RDPSND⇄PipeWire audio output (NULL = off) */
	BOOL                 audio_attempted; /* tried to open the audio channel once */
} wayrdp_peer_context;

/* freerdp_listener PeerAccepted callback: spawns the per-peer thread. */
BOOL wayrdp_peer_accepted(freerdp_listener* listener, freerdp_peer* client);

#endif /* WAYRDP_PEER_H */
