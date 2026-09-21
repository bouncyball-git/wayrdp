#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <freerdp/channels/cliprdr.h>
#include <freerdp/server/cliprdr.h>
#include <winpr/crt.h>
#include <winpr/synch.h>

#include "../log.h"
#include "clip.h"
#include "img.h"
#include "wlclip.h"

/* Per-operation clipboard tracing — silent by default; swap to wlog_info to debug
 * the format-list / data-request flow. */
#define clip_dbg(...) \
	do               \
	{                \
	} while (0)

/* Standard Windows clipboard format ids (WinUser.h) we bridge: text + bitmap. */
#define CF_TEXT 1
#define CF_DIB 8
#define CF_UNICODETEXT 13
#define CF_DIBV5 17

/* MIME types we map text to/from on the Wayland side, preference order. */
static const char* const TEXT_MIMES[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING",
	                                       "STRING", "TEXT" };
#define IMAGE_MIME "image/png"
/* A private MIME we add to our own offers so we can recognise (and ignore) the
 * compositor reflecting our selection back to us — otherwise we'd re-advertise it
 * to the client and tug clipboard ownership away from it. No real app offers it. */
#define SELF_MIME "application/x-wayrdp-self"

struct wayrdp_clip
{
	CliprdrServerContext* ctx;
	wayrdp_wlclip*        wl;
	HANDLE                wl_event; /* wl_display fd wrapped as a wait handle (created once) */
	BOOL                  opened;

	/* local→client: what the current local selection can serve. */
	char local_text_mime[64];
	BOOL local_has_text;
	BOOL local_has_image; /* image read via IMAGE_MIME (image/png) */

	/* client→local: a pending paste — a local app asked for `pending_fd`, we requested the
	 * format from the client and will write the converted bytes when the response arrives.
	 * `pending_format` is the CLIPRDR format requested (drives the response conversion). */
	int  pending_fd;
	int  pending_format;
	BOOL pending_active;
};

/* ---- text helpers ---- */

static BOOL mime_is_text(const char* m)
{
	if (!m)
		return FALSE;
	if (strncmp(m, "text/", 5) == 0)
		return TRUE;
	for (size_t i = 2; i < sizeof(TEXT_MIMES) / sizeof(TEXT_MIMES[0]); i++)
		if (strcmp(m, TEXT_MIMES[i]) == 0)
			return TRUE;
	return FALSE;
}

/* LF → CRLF (UTF-8 stays valid; only 0x0A bytes touched). Returns malloc'd, *outlen set. */
static char* lf_to_crlf(const char* in, size_t inlen, size_t* outlen)
{
	size_t lf = 0;
	for (size_t i = 0; i < inlen; i++)
		if (in[i] == '\n' && (i == 0 || in[i - 1] != '\r'))
			lf++;
	char* out = malloc(inlen + lf + 1);
	if (!out)
		return NULL;
	size_t o = 0;
	for (size_t i = 0; i < inlen; i++)
	{
		if (in[i] == '\n' && (i == 0 || in[i - 1] != '\r'))
			out[o++] = '\r';
		out[o++] = in[i];
	}
	out[o] = '\0';
	*outlen = o;
	return out;
}

/* CRLF → LF in place (drop 0x0D before 0x0A). */
static void crlf_to_lf(char* s, size_t* len)
{
	size_t o = 0;
	for (size_t i = 0; i < *len; i++)
	{
		if (s[i] == '\r' && i + 1 < *len && s[i + 1] == '\n')
			continue;
		s[o++] = s[i];
	}
	*len = o;
}

static void write_all(int fd, const uint8_t* buf, size_t len)
{
	size_t off = 0;
	while (off < len)
	{
		ssize_t w = write(fd, buf + off, len - off);
		if (w <= 0)
			break;
		off += (size_t)w;
	}
}

/* ===== local clipboard → RDP client ===== */

/* Local selection changed: advertise to the client what we can serve. */
static void on_local_selection(void* user, const char* const* mimes, int n)
{
	wayrdp_clip* c = user;
	for (int i = 0; i < n; i++)
		if (strcmp(mimes[i], SELF_MIME) == 0)
			return; /* our own offer reflected back — don't echo it to the client */
	c->local_has_text = FALSE;
	c->local_has_image = FALSE;

	const char* best = NULL;
	for (size_t pref = 0; pref < sizeof(TEXT_MIMES) / sizeof(TEXT_MIMES[0]) && !best; pref++)
		for (int i = 0; i < n; i++)
			if (strcmp(mimes[i], TEXT_MIMES[pref]) == 0)
			{
				best = TEXT_MIMES[pref];
				break;
			}
	if (!best) /* fall back to any text MIME the owner offers */
		for (int i = 0; i < n; i++)
			if (mime_is_text(mimes[i]))
			{
				best = mimes[i];
				break;
			}
	for (int i = 0; i < n; i++)
		if (strcmp(mimes[i], IMAGE_MIME) == 0)
			c->local_has_image = TRUE;

	CLIPRDR_FORMAT  fmts[2];
	UINT32          nfmt = 0;
	if (best)
	{
		snprintf(c->local_text_mime, sizeof(c->local_text_mime), "%s", best);
		c->local_has_text = TRUE;
		fmts[nfmt].formatId = CF_UNICODETEXT;
		fmts[nfmt].formatName = NULL;
		nfmt++;
	}
	if (c->local_has_image)
	{
		fmts[nfmt].formatId = CF_DIB;
		fmts[nfmt].formatName = NULL;
		nfmt++;
	}

	clip_dbg("clipboard: local selection changed (%d mimes), text=%s image=%d → %u format(s)", n,
	          c->local_has_text ? c->local_text_mime : "no", c->local_has_image, nfmt);

	/* Never advertise an empty clipboard: a 0-format ServerFormatList makes the client
	 * treat the server as the (empty) clipboard owner and drop its own data — which
	 * breaks the client→server handoff (its transient "cleared" selection lands here). */
	if (nfmt == 0)
		return;

	CLIPRDR_FORMAT_LIST list = { .common = { .msgType = CB_FORMAT_LIST },
		                         .numFormats = nfmt,
		                         .formats = fmts };
	if (c->ctx->ServerFormatList(c->ctx, &list) != CHANNEL_RC_OK)
		wlog_warn("clipboard: ServerFormatList failed");
}

/* Client wants data for a format we advertised → read from the local clipboard. */
static UINT on_client_format_data_request(CliprdrServerContext* ctx,
                                          const CLIPRDR_FORMAT_DATA_REQUEST* req)
{
	wayrdp_clip* c = ctx->custom;
	BYTE*        out = NULL; /* malloc'd reply payload, freed below */
	UINT32       outlen = 0;

	clip_dbg("clipboard: client requested format %u (text=%d image=%d)", req->requestedFormatId,
	          c->local_has_text, c->local_has_image);

	if (req->requestedFormatId == CF_UNICODETEXT && c->local_has_text)
	{
		uint8_t* utf8 = NULL;
		size_t   len = 0;
		int      rr = wayrdp_wlclip_read(c->wl, c->local_text_mime, &utf8, &len);
		clip_dbg("clipboard: read local '%s' rc=%d bytes=%zu", c->local_text_mime, rr, len);
		if (rr == 0)
		{
			size_t crlen = 0;
			char*  cr = lf_to_crlf((char*)utf8, len, &crlen); /* RDP text wants CRLF */
			free(utf8);
			if (cr)
			{
				size_t wlen = 0;
				WCHAR* wide = ConvertUtf8NToWCharAlloc(cr, crlen, &wlen); /* UTF-16, NUL-term */
				free(cr);
				if (wide)
				{
					out = (BYTE*)wide;
					outlen = (UINT32)((wlen + 1) * sizeof(WCHAR)); /* include NUL */
				}
			}
		}
	}
	else if (req->requestedFormatId == CF_DIB && c->local_has_image)
	{
		uint8_t* png = NULL;
		size_t   plen = 0;
		if (wayrdp_wlclip_read(c->wl, IMAGE_MIME, &png, &plen) == 0)
		{
			uint8_t* dib = NULL;
			size_t   dlen = 0;
			if (wayrdp_img_png_to_dib(png, plen, &dib, &dlen) == 0)
			{
				out = dib;
				outlen = (UINT32)dlen;
			}
			free(png);
		}
	}

	CLIPRDR_FORMAT_DATA_RESPONSE resp = {
		.common = { .msgType = CB_FORMAT_DATA_RESPONSE,
		            .msgFlags = out ? CB_RESPONSE_OK : CB_RESPONSE_FAIL,
		            .dataLen = outlen },
		.requestedFormatData = out,
	};
	UINT rc = ctx->ServerFormatDataResponse(ctx, &resp);
	clip_dbg("clipboard: data response %s, %u bytes (rc=0x%08X)", out ? "OK" : "FAIL", outlen, rc);
	free(out);
	return rc;
}

/* ===== RDP client clipboard → local ===== */

/* Client advertised its formats → offer matching MIME types to local apps. */
static UINT on_client_format_list(CliprdrServerContext* ctx, const CLIPRDR_FORMAT_LIST* list)
{
	wayrdp_clip* c = ctx->custom;
	BOOL         text = FALSE, image = FALSE;
	for (UINT32 i = 0; i < list->numFormats; i++)
	{
		UINT32 id = list->formats[i].formatId;
		if (id == CF_UNICODETEXT || id == CF_TEXT)
			text = TRUE;
		else if (id == CF_DIB || id == CF_DIBV5)
			image = TRUE;
	}

	const char* offer[8];
	int         n = 0;
	if (text)
		for (size_t i = 0; i < sizeof(TEXT_MIMES) / sizeof(TEXT_MIMES[0]); i++)
			offer[n++] = TEXT_MIMES[i];
	if (image)
		offer[n++] = IMAGE_MIME;
	clip_dbg("clipboard: client offered formats (text=%d image=%d) → %d local MIME(s)", text, image,
	          n);
	if (n > 0)
	{
		offer[n++] = SELF_MIME; /* sentinel so we ignore the reflected selection */
		wayrdp_wlclip_offer(c->wl, offer, n);
	}

	/* Acknowledge the client's format list — the server channel does NOT do this
	 * automatically, and mstsc stalls its clipboard exchange without the ack. */
	CLIPRDR_FORMAT_LIST_RESPONSE ack = { .common = { .msgType = CB_FORMAT_LIST_RESPONSE,
		                                             .msgFlags = CB_RESPONSE_OK } };
	return ctx->ServerFormatListResponse(ctx, &ack);
}

/* A local app is pasting our (client-originated) selection → fetch from the client. */
static void on_local_send(void* user, const char* mime, int fd)
{
	wayrdp_clip* c = user;
	int          fmt = 0;
	if (mime_is_text(mime))
		fmt = CF_UNICODETEXT;
	else if (strcmp(mime, IMAGE_MIME) == 0)
		fmt = CF_DIB;
	clip_dbg("clipboard: local paste of '%s' → request format %d from client (busy=%d)", mime, fmt,
	          c->pending_active);
	if (!fmt || c->pending_active)
	{
		close(fd); /* unsupported format or a request already in flight */
		return;
	}
	c->pending_fd = fd;
	c->pending_format = fmt;
	c->pending_active = TRUE;

	CLIPRDR_FORMAT_DATA_REQUEST req = { .common = { .msgType = CB_FORMAT_DATA_REQUEST },
		                                .requestedFormatId = (UINT32)fmt };
	if (c->ctx->ServerFormatDataRequest(c->ctx, &req) != CHANNEL_RC_OK)
	{
		close(fd);
		c->pending_active = FALSE;
	}
}

/* Client's data for our pending request → convert to the local MIME and feed the paste fd. */
static UINT on_client_format_data_response(CliprdrServerContext* ctx,
                                           const CLIPRDR_FORMAT_DATA_RESPONSE* resp)
{
	wayrdp_clip* c = ctx->custom;
	clip_dbg("clipboard: client data response (active=%d flags=0x%x len=%u fmt=%d)",
	          c->pending_active, resp->common.msgFlags, resp->common.dataLen, c->pending_format);
	if (!c->pending_active)
		return CHANNEL_RC_OK;

	if ((resp->common.msgFlags & CB_RESPONSE_OK) && resp->requestedFormatData && resp->common.dataLen)
	{
		if (c->pending_format == CF_UNICODETEXT)
		{
			size_t nwch = resp->common.dataLen / sizeof(WCHAR);
			size_t u8len = 0;
			char*  utf8 =
			    ConvertWCharNToUtf8Alloc((const WCHAR*)resp->requestedFormatData, nwch, &u8len);
			if (utf8)
			{
				if (u8len && utf8[u8len - 1] == '\0')
					u8len--; /* drop the CF_UNICODETEXT terminator */
				crlf_to_lf(utf8, &u8len);
				write_all(c->pending_fd, (const uint8_t*)utf8, u8len);
				free(utf8);
			}
		}
		else if (c->pending_format == CF_DIB)
		{
			uint8_t* png = NULL;
			size_t   plen = 0;
			if (wayrdp_img_dib_to_png(resp->requestedFormatData, resp->common.dataLen, &png, &plen) ==
			    0)
			{
				write_all(c->pending_fd, png, plen);
				free(png);
			}
		}
	}
	close(c->pending_fd);
	c->pending_fd = -1;
	c->pending_active = FALSE;
	return CHANNEL_RC_OK;
}

static void on_local_cancelled(void* user)
{
	wayrdp_clip* c = user;
	if (c->pending_active)
	{
		close(c->pending_fd);
		c->pending_fd = -1;
		c->pending_active = FALSE;
	}
}

/* ---- init / lifecycle ---- */

/* Pumped model: send ServerCapabilities + MonitorReady ourselves (the channel only
 * auto-sends these from its own Start thread, which we don't use). Mirrors
 * cliprdr_server_init() in FreeRDP. */
static UINT clip_send_init(CliprdrServerContext* ctx)
{
	CLIPRDR_GENERAL_CAPABILITY_SET gen = { .capabilitySetType = CB_CAPSTYPE_GENERAL,
		                                   .capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN,
		                                   .version = CB_CAPS_VERSION_2,
		                                   .generalFlags = CB_USE_LONG_FORMAT_NAMES };
	CLIPRDR_CAPABILITIES caps = { .common = { .msgType = CB_CLIP_CAPS,
		                                      .dataLen = 4 + CB_CAPSTYPE_GENERAL_LEN },
		                          .cCapabilitiesSets = 1,
		                          .capabilitySets = (CLIPRDR_CAPABILITY_SET*)&gen };
	UINT rc = ctx->ServerCapabilities(ctx, &caps);
	if (rc != CHANNEL_RC_OK)
		return rc;
	CLIPRDR_MONITOR_READY ready = { .common = { .msgType = CB_MONITOR_READY } };
	return ctx->MonitorReady(ctx, &ready);
}

wayrdp_clip* wayrdp_clip_open(HANDLE vcm, rdpContext* rdpcontext)
{
	wayrdp_clip* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->pending_fd = -1;

	c->ctx = cliprdr_server_context_new(vcm);
	if (!c->ctx)
	{
		wlog_error("clipboard: cliprdr_server_context_new failed");
		free(c);
		return NULL;
	}
	c->ctx->rdpcontext = rdpcontext;
	c->ctx->custom = c;
	c->ctx->useLongFormatNames = TRUE;
	c->ctx->autoInitializationSequence = FALSE; /* we drive init in the pumped model */
	c->ctx->ClientFormatList = on_client_format_list;
	c->ctx->ClientFormatDataRequest = on_client_format_data_request;
	c->ctx->ClientFormatDataResponse = on_client_format_data_response;

	if (c->ctx->Open(c->ctx) != CHANNEL_RC_OK)
	{
		wlog_warn("clipboard: CLIPRDR channel not available (client didn't offer it)");
		cliprdr_server_context_free(c->ctx);
		free(c);
		return NULL;
	}
	if (clip_send_init(c->ctx) != CHANNEL_RC_OK)
	{
		wlog_warn("clipboard: CLIPRDR init (caps/monitor-ready) failed");
		c->ctx->Close(c->ctx);
		cliprdr_server_context_free(c->ctx);
		free(c);
		return NULL;
	}
	c->opened = TRUE;

	const wayrdp_wlclip_callbacks wlcb = { .on_selection = on_local_selection,
		                                   .on_send = on_local_send,
		                                   .on_cancelled = on_local_cancelled };
	c->wl = wayrdp_wlclip_open(&wlcb, c);
	if (!c->wl)
	{
		/* RDP channel is up but no local clipboard — treat as unavailable rather than
		 * run a half-working bridge. */
		c->ctx->Close(c->ctx);
		cliprdr_server_context_free(c->ctx);
		free(c);
		return NULL;
	}
	int fd = wayrdp_wlclip_fd(c->wl);
	if (fd >= 0)
		c->wl_event = CreateFileDescriptorEvent(NULL, FALSE, FALSE, fd, WINPR_FD_READ);
	wlog_info("clipboard: CLIPRDR bridge active (text + images)");
	return c;
}

int wayrdp_clip_get_handles(wayrdp_clip* c, HANDLE* out, int max)
{
	int n = 0;
	if (!c)
		return 0;
	if (c->opened && n < max)
		out[n++] = c->ctx->GetEventHandle(c->ctx);
	if (c->wl_event && n < max)
		out[n++] = c->wl_event;
	return n;
}

int wayrdp_clip_pump(wayrdp_clip* c)
{
	if (!c)
		return 0;
	if (c->opened)
	{
		/* Poll the channel ONLY when it signals data. Since FreeRDP 3.28 cliprdr's
		 * CheckEventHandle goes straight into ChannelPduTracker_poll(), whose
		 * WTSVirtualChannelRead() fails with ERROR_NO_DATA on an empty queue; the
		 * tracker cannot tell that apart from a real fault and reports !ok, so
		 * CheckEventHandle returns ERROR_INVALID_DATA. We are pumped every loop tick,
		 * not just when the fd signals, so calling it unconditionally tore the bridge
		 * down on the very first idle tick — a second after it came up. FreeRDP's own
		 * cliprdr thread gates the call on exactly this wait. */
		HANDLE ev = c->ctx->GetEventHandle(c->ctx);
		if (ev && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0)
		{
			if (c->ctx->CheckEventHandle(c->ctx) != CHANNEL_RC_OK)
				return -1;
		}
	}
	if (wayrdp_wlclip_dispatch(c->wl) < 0)
		return -1;
	return 0;
}

void wayrdp_clip_close(wayrdp_clip* c)
{
	if (!c)
		return;
	if (c->pending_active)
		close(c->pending_fd);
	if (c->wl_event)
		CloseHandle(c->wl_event);
	if (c->wl)
		wayrdp_wlclip_close(c->wl);
	if (c->ctx)
	{
		if (c->opened)
			c->ctx->Close(c->ctx);
		cliprdr_server_context_free(c->ctx);
	}
	free(c);
}
