#include <getopt.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "log.h"
#include "server.h"

#ifdef WAYRDP_DIAGNOSTICS
#include <freerdp/codec/clear.h>
#include <freerdp/codec/color.h>

#include "auth.h"
#include "capture/capture.h"
#include "encode/clearcodec.h"
#include "encode/damage.h"
#include "encode/scheduler.h"
#include "input/input.h"
#include "input/pointer.h"
#endif

#define WAYRDP_VERSION      "0.1.0-dev"
#define WAYRDP_DEFAULT_PORT 3389

static volatile sig_atomic_t g_stop = 0;

/* Point stderr at `path` (append) so both our wlog_* output and FreeRDP's WLog —
 * which all goes to stderr — land in one log file. dup2 (not freopen) keeps
 * stderr valid if the open fails; line-buffered so `tail -f` sees lines live. */
static int redirect_log(const char* path)
{
	FILE* f = fopen(path, "a");
	if (!f)
		return -1;
	fflush(stderr);
	int rc = dup2(fileno(f), STDERR_FILENO);
	fclose(f); /* closes the temp fd; STDERR_FILENO keeps the duplicate */
	if (rc < 0)
		return -1;
	setvbuf(stderr, NULL, _IOLBF, 0);
	return 0;
}

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void usage(const char* argv0)
{
	printf("wayrdp — Wayland-native, single-session RDP server\n"
	       "\n"
	       "Usage: %s [options]\n"
	       "\n"
	       "Options:\n"
	       "  --config FILE      Config file (default: ~/.config/wayrdp/wayrdp.conf; CLI overrides)\n"
	       "  --bind ADDR        Listen address (default: all interfaces)\n"
	       "  --port PORT        Listen port (default: %d)\n"
	       "  --token PATH       Restore-token cache path (default: ~/.config/wayrdp/portal-token)\n"
	       "  --log FILE         Append all logs (ours + FreeRDP's) to FILE instead of stderr\n"
	       "  --allow-user USER  Allow this user to connect (repeatable; default: the running "
	       "user)\n"
	       "  --pam-service NAME PAM service name (default: wayrdp)\n"
	       "  --reconnect-window S  Hold the session S seconds for the owner to reconnect "
	       "(default: 30)\n"
	       "  --no-lock          Don't lock the desktop on disconnect (default: lock it)\n"
	       "  --logout-on-release   loginctl terminate-user on release (instead of locking)\n"
	       "  --ntlm-sam FILE    Enable NLA, validating against this NTLM SAM file (else TLS+PAM)\n"
	       "  --reset-consent    Forget the saved portal consent and re-prompt (to pick a "
	       "monitor)\n"
	       "  --h264-bitrate KBPS  AVC420 bitrate in kbps (0 = auto, resolution-scaled)\n"
	       "  --h264-encoder ENC   AVC420 backend: auto|nvenc|vaapi|x264 (default: auto)\n"
	       "  --codec CODEC        auto|clear|mixed (default auto = full-frame AVC420/H.264,\n"
	       "                       fast+smooth; clear = lossless ClearCodec; mixed = scheduler)\n"
#ifdef WAYRDP_DIAGNOSTICS
	       "  --capture-test     Open the Wayland capture, grab frames, write a PPM, exit\n"
	       "  --input-test       Inject a test cursor + keyboard sequence via uinput, exit\n"
	       "  --auth-test        Exercise the single-owner ownership state machine, exit\n"
	       "  --clearcodec-test  Round-trip the ClearCodec encoder vs FreeRDP's decoder, exit\n"
	       "  --damage-test      Unit-test the tile-diff damage tracker, exit\n"
	       "  --scheduler-test   Unit-test the ClearCodec+AVC420 region scheduler, exit\n"
#endif
	       "  --version          Print version and exit\n"
	       "  --help             Print this help and exit\n",
	       argv0, WAYRDP_DEFAULT_PORT);
}

#ifdef WAYRDP_DIAGNOSTICS
/* Diagnostic subcommands (--capture-test/--input-test/--auth-test). Compiled in
 * only when WAYRDP_DIAGNOSTICS is set (dev builds); stripped from release. */

/* Grab `frames` frames from the live session and write the last one to
 * capture-test.ppm. Verifies the Phase 3 capture path end to end. */
static int run_capture_test(const char* token_path, int frames)
{
	wayrdp_capture* cap = wayrdp_capture_open(token_path);
	if (!cap)
	{
		wlog_error("capture-test: open failed (consent declined or no portal?)");
		return 1;
	}

	wayrdp_capture_info info;
	wayrdp_capture_info_get(cap, &info);

	const uint8_t* bgrx = NULL;
	int            stride = 0;
	int            got = 0;
	for (int i = 0; i < frames; i++)
	{
		int rc = wayrdp_capture_grab(cap, &bgrx, &stride);
		if (rc == 0)
			got++;
		else if (rc < 0)
		{
			wlog_error("capture-test: grab error on frame %d", i);
			break;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 33 * 1000000L };
		nanosleep(&ts, NULL);
	}

	int rc = 1;
	if (got > 0 && bgrx && stride > 0)
	{
		wayrdp_capture_info_get(cap, &info);
		FILE* f = fopen("capture-test.ppm", "wb");
		if (f)
		{
			fprintf(f, "P6\n%d %d\n255\n", info.width, info.height);
			for (int y = 0; y < info.height; y++)
			{
				const uint8_t* row = bgrx + (size_t)y * stride;
				for (int x = 0; x < info.width; x++)
				{
					const uint8_t* px = row + (size_t)x * 4;
					/* BGRx -> RGB */
					fputc(px[2], f);
					fputc(px[1], f);
					fputc(px[0], f);
				}
			}
			fclose(f);
			wlog_info("capture-test: %d frames grabbed; wrote capture-test.ppm (%dx%d)", got,
			          info.width, info.height);
			rc = 0;
		}
	}
	else
	{
		wlog_error("capture-test: no frames grabbed");
	}

	wayrdp_capture_close(cap);
	return rc;
}

/* Exercise the single-owner ownership state machine (the exact claim/release/
 * reconnect-window logic used in the live Logon/PostConnect path) — no PAM, no
 * network, no side effects (lock/terminate disabled). Verifies Phase 6 ownership. */
static int run_auth_test(void)
{
	const char* const  allow[] = { NULL }; /* empty = allow any user (skip allowlist) */
	wayrdp_auth_config cfg = {
		.allow_users = allow,
		.pam_service = "wayrdp",
		.reconnect_window_s = 1,
		.lock_on_release = false,
		.logout_on_release = false,
	};
	wayrdp_auth_init(&cfg);

	int n_fail = 0;
#define CHECK(cond, desc)                                                      \
	do                                                                         \
	{                                                                          \
		bool _r = (cond);                                                      \
		printf("  [%s] %s\n", _r ? "ok  " : "FAIL", desc);                     \
		if (!_r)                                                               \
			n_fail++;                                                          \
	} while (0)

	CHECK(wayrdp_auth_authorize("alice"), "alice claims the unowned session");
	CHECK(!wayrdp_auth_authorize("alice"), "alice's 2nd CONCURRENT connection REJECTED (single active)");
	CHECK(!wayrdp_auth_authorize("bob"), "bob REJECTED while alice is active");
	wayrdp_auth_logout("alice"); /* active → 0, reconnect window opens */
	CHECK(!wayrdp_auth_authorize("bob"), "bob REJECTED within the reconnect window");
	CHECK(wayrdp_auth_authorize("alice"), "alice reconnects within the window");
	wayrdp_auth_logout("alice");
	struct timespec two_s = { .tv_sec = 2 };
	nanosleep(&two_s, NULL); /* exceed the 1s window */
	CHECK(wayrdp_auth_authorize("bob"), "bob claims after the window expires");
#undef CHECK

	printf("auth-test: %s\n", n_fail == 0 ? "ALL PASS" : "FAILURES");
	return n_fail;
}

/* Inject a recognizable cursor + keyboard sequence so injection can be confirmed
 * visually. Focus a text editor before running. Verifies the Phase 5 input path. */
static int run_input_test(void)
{
	int dw = 0, dh = 0;
	if (wayrdp_pointer_desktop_size(&dw, &dh) != 0)
	{
		wlog_error("input-test: could not query desktop size (kscreen-doctor)");
		return 1;
	}
	/* Treat the whole desktop as the target: RDP coords == logical coords here. */
	wayrdp_input_geometry g = {
		.desk_w = dw, .desk_h = dh, .out_x = 0, .out_y = 0,
		.out_w = dw, .out_h = dh, .surface_w = dw, .surface_h = dh,
	};
	wayrdp_input* in = wayrdp_input_open(&g);
	if (!in)
		return 1;

	wlog_info("input-test: moving cursor to centre of %dx%d desktop in 2s — watch your screen", dw,
	          dh);
	struct timespec one_s = { .tv_sec = 1 };
	nanosleep(&one_s, NULL);
	nanosleep(&one_s, NULL);

	/* Trace a small diamond around the centre so the motion is unmistakable. */
	const int cx = dw / 2, cy = dh / 2, r = dh / 6;
	const int pts[5][2] = { { cx, cy }, { cx, cy - r }, { cx + r, cy }, { cx, cy + r }, { cx - r, cy } };
	for (int i = 0; i < 5; i++)
	{
		wayrdp_input_motion(in, pts[i][0], pts[i][1]);
		nanosleep(&(struct timespec){ .tv_nsec = 400 * 1000000L }, NULL);
	}

	/* Type "wayrdp ok" via AT set-1 scancodes (focus a text field to see it). */
	wlog_info("input-test: typing 'wayrdp ok' — focus a text editor now");
	nanosleep(&one_s, NULL);
	const int keys[] = { 0x11, 0x1E, 0x15, 0x13, 0x20, 0x19, 0x39, 0x18, 0x25 }; /* w a y r d p _ o k */
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
	{
		wayrdp_input_key(in, keys[i], false, true);
		wayrdp_input_key(in, keys[i], false, false);
		nanosleep(&(struct timespec){ .tv_nsec = 120 * 1000000L }, NULL);
	}

	wlog_info("input-test: done");
	wayrdp_input_close(in);
	return 0;
}

/* Conformance self-test for the hand-written ClearCodec encoder: encode synthetic
 * BGRx patterns, decode them through FreeRDP's clear_decompress (the same decoder
 * mstsc/xfreerdp use), and assert the result is pixel-exact. One encoder + one
 * decoder context across a frame sequence also exercises the seqNumber handshake. */
static void cc_fill(uint8_t* buf, int w, int h, int stride, int pat)
{
	for (int y = 0; y < h; y++)
	{
		uint8_t* row = buf + (size_t)y * stride;
		for (int x = 0; x < w; x++)
		{
			uint8_t* p = row + x * 4;
			uint8_t  b, g, r;
			switch (pat % 5)
			{
				case 0: b = 0; g = 0; r = 0xFF; break;                            /* solid */
				case 1: b = (x & 1) ? 0xFF : 0; g = 0; r = (x & 1) ? 0 : 0xFF; break; /* stripes */
				case 2: b = (uint8_t)y; g = (uint8_t)x; r = (uint8_t)(x + y); break;  /* gradient */
				case 3: b = (uint8_t)(x * 7 + y * 13); g = (uint8_t)(x * 31 + y);
				        r = (uint8_t)(y * 17 + x * 3); break;                     /* pseudo-random */
				default: b = ((x / 8 + y / 8) & 1) ? 0xF0 : 0x10; g = b; r = b; break; /* checker */
			}
			p[0] = b; p[1] = g; p[2] = r; p[3] = 0xFF;
		}
	}
}

static int cc_case(int w, int h, int pat, int frames, const char* name)
{
	const int          stride = w * 4;
	uint8_t*           in = malloc((size_t)stride * h);
	uint8_t*           dec = malloc((size_t)stride * h);
	wayrdp_clearcodec* enc = wayrdp_clearcodec_open(w, h);
	CLEAR_CONTEXT*     dctx = clear_context_new(FALSE); /* FALSE = decompressor */
	int                bad = 0;

	if (!in || !dec || !enc || !dctx)
		bad = 1;
	for (int f = 0; !bad && f < frames; f++)
	{
		cc_fill(in, w, h, stride, pat + f);
		const uint8_t* wire = NULL;
		size_t         wlen = 0;
		if (wayrdp_clearcodec_frame(enc, in, stride, &wire, &wlen) != 0)
		{
			bad = 1;
			break;
		}
		if (clear_decompress(dctx, wire, (UINT32)wlen, (UINT32)w, (UINT32)h, dec,
		                     PIXEL_FORMAT_BGRX32, (UINT32)stride, 0, 0, (UINT32)w, (UINT32)h,
		                     NULL) != 0)
		{
			bad = 1;
			break;
		}
		for (int y = 0; !bad && y < h; y++)
			for (int x = 0; x < w; x++)
			{
				const uint8_t* a = in + (size_t)y * stride + x * 4;
				const uint8_t* b = dec + (size_t)y * stride + x * 4;
				if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2])
				{
					bad = 1;
					break;
				}
			}
	}

	printf("  [%s] %s (%dx%d, %d frame%s)\n", bad ? "FAIL" : "ok  ", name, w, h, frames,
	       frames == 1 ? "" : "s");
	if (enc)
		wayrdp_clearcodec_close(enc);
	if (dctx)
		clear_context_free(dctx);
	free(in);
	free(dec);
	return bad;
}

/* Round-trip the parallel multi-rect path: encode N rects in one frame_rects call
 * (which threads them and stamps seqNumbers in order), then decode each rect in
 * order through one CLEAR_CONTEXT and compare to its source sub-rectangle. This
 * exercises the worker threads, seq ordering, and sub-rect encoding together. */
static int cc_rects_case(int w, int h, int tiles, const char* name)
{
	const int          stride = w * 4;
	const int           tcols = w / 64;
	uint8_t*           in = malloc((size_t)stride * h);
	uint8_t*           dec = malloc(64 * 64 * 4);
	wayrdp_clearcodec* enc = wayrdp_clearcodec_open(w, h);
	CLEAR_CONTEXT*     dctx = clear_context_new(FALSE);
	wayrdp_rect        rects[128];
	wayrdp_cc_out      out[128];
	int                bad = 0;

	cc_fill(in, w, h, stride, 3); /* pseudo-random: lots of short runs */
	for (int i = 0; i < tiles; i++)
		rects[i] = (wayrdp_rect){ .x = (i % tcols) * 64, .y = (i / tcols) * 64, .w = 64, .h = 64 };

	if (!in || !dec || !enc || !dctx ||
	    wayrdp_clearcodec_frame_rects(enc, in, stride, rects, tiles, out) != 0)
		bad = 1;

	for (int i = 0; !bad && i < tiles; i++)
	{
		if (clear_decompress(dctx, out[i].data, (UINT32)out[i].length, 64, 64, dec,
		                     PIXEL_FORMAT_BGRX32, 64 * 4, 0, 0, 64, 64, NULL) != 0)
		{
			bad = 1;
			break;
		}
		for (int y = 0; !bad && y < 64; y++)
			for (int x = 0; x < 64; x++)
			{
				const uint8_t* a = in + (size_t)(rects[i].y + y) * stride + (size_t)(rects[i].x + x) * 4;
				const uint8_t* b = dec + ((size_t)y * 64 + x) * 4;
				if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2])
				{
					bad = 1;
					break;
				}
			}
	}

	printf("  [%s] %s (%d rects)\n", bad ? "FAIL" : "ok  ", name, tiles);
	if (enc)
		wayrdp_clearcodec_close(enc);
	if (dctx)
		clear_context_free(dctx);
	free(in);
	free(dec);
	return bad;
}

static int run_clearcodec_test(void)
{
	int n_fail = 0;
	n_fail += cc_case(4, 4, 0, 1, "solid");
	n_fail += cc_case(16, 16, 1, 1, "stripes");
	n_fail += cc_case(13, 7, 2, 1, "gradient-odd");
	n_fail += cc_case(64, 64, 3, 1, "random");
	n_fail += cc_case(1, 1, 0, 1, "single-pixel");
	n_fail += cc_case(256, 1, 1, 1, "wide-row-u16-runs");
	n_fail += cc_case(640, 480, 0, 5, "vga-seq");
	n_fail += cc_case(32, 32, 2, 300, "seqnum-wrap-300");
	n_fail += cc_case(2560, 1440, 3, 1, "fullhd-worstcase");
	n_fail += cc_rects_case(512, 256, 3, "rects-single-threaded"); /* < CC_PARALLEL_FLOOR */
	n_fail += cc_rects_case(512, 256, 24, "rects-parallel");       /* triggers worker threads */
	printf("clearcodec-test: %s\n", n_fail == 0 ? "ALL PASS" : "FAILURES");
	return n_fail;
}

/* Exercise the region scheduler's per-frame codec choice: a small-damage frame
 * goes entirely to ClearCodec (lossless, contiguous seqNumbers, round-trips
 * through FreeRDP's decoder); a large-damage (motion) frame becomes one
 * full-surface AVC420 command. No within-frame mixing, no sparse AVC regions. */
static int run_scheduler_test(void)
{
	/* 1024x512 = 16x8 tiles of 64 (128 tiles). SCHED_MOTION_PCT is 1% ≈ 1.3 tiles. */
	const int w = 1024, h = 512, stride = w * 4;
	uint8_t*  buf = malloc((size_t)stride * h);
	int       n_fail = 0;
	memset(buf, 0x30, (size_t)stride * h); /* solid → ClearCodec-friendly */

	/* Force x264: NVENC/VAAPI probing leaks inside the GPU drivers under ASan, and
	 * x264 exercises the same full-frame AVC path. */
	wayrdp_scheduler* s = wayrdp_scheduler_open(w, h, 0, WAYRDP_H264_X264);
	const int         has_avc = s && wayrdp_scheduler_has_avc(s);
	wayrdp_sched_cmd  cmds[40];
	int               ncmd = 0;
	CLEAR_CONTEXT*    dctx = clear_context_new(FALSE);
	uint8_t*          dec = malloc(64 * 64 * 4);

#define CHECK(cond, desc)                                                      \
	do                                                                         \
	{                                                                          \
		bool _r = (cond);                                                      \
		printf("  [%s] %s\n", _r ? "ok  " : "FAIL", desc);                     \
		if (!_r)                                                               \
			n_fail++;                                                          \
	} while (0)

	printf("  (H.264 backend %savailable)\n", has_avc ? "" : "NOT ");

	/* Small damage: 1 tile (~0.8% < 1%) → ClearCodec. */
	const wayrdp_rect few[1] = { { 0, 0, 64, 64 } };
	int               seq_ok = 1, all_clear = 1, expect_seq = 0;
	if (!s || !buf || wayrdp_scheduler_frame(s, buf, stride, few, 1, cmds, 8, &ncmd) != 0)
		n_fail++;
	for (int i = 0; i < ncmd; i++)
	{
		if (cmds[i].codec_id != RDPGFX_CODECID_CLEARCODEC)
		{
			all_clear = 0;
			continue;
		}
		if (cmds[i].data[1] != (uint8_t)expect_seq++)
			seq_ok = 0;
		if (clear_decompress(dctx, cmds[i].data, (UINT32)cmds[i].length, 64, 64, dec,
		                     PIXEL_FORMAT_BGRX32, 64 * 4, 0, 0, 64, 64, NULL) != 0)
			seq_ok = 0;
	}
	CHECK(ncmd == 1 && all_clear, "small-damage frame → all ClearCodec");
	CHECK(seq_ok, "ClearCodec cmds: contiguous seq + decode OK");

	/* Large damage: 12 tiles (~9.4% > 5%) → one full-surface AVC420 command. */
	wayrdp_rect many[12];
	for (int i = 0; i < 12; i++)
		many[i] = (wayrdp_rect){ i * 64, 0, 64, 64 };
	if (wayrdp_scheduler_frame(s, buf, stride, many, 12, cmds, 16, &ncmd) != 0)
		n_fail++;
	if (has_avc)
		CHECK(ncmd == 1 && cmds[0].codec_id == RDPGFX_CODECID_AVC420 && cmds[0].rect.w == w &&
		          cmds[0].rect.h == h,
		      "large-damage frame → one full-surface AVC420");
	else
		CHECK(ncmd == 12, "no H.264: large-damage frame stays ClearCodec");

	if (has_avc)
	{
		/* Motion just stopped: a small-damage frame produces one clean settle
		 * keyframe (full AVC), so the final image is complete. */
		if (wayrdp_scheduler_frame(s, buf, stride, few, 1, cmds, 8, &ncmd) != 0)
			n_fail++;
		CHECK(ncmd == 1 && cmds[0].codec_id == RDPGFX_CODECID_AVC420,
		      "settle after motion → one full-surface AVC keyframe");
		/* Settled now: the next small change goes back to lossless ClearCodec. */
		if (wayrdp_scheduler_frame(s, buf, stride, few, 1, cmds, 8, &ncmd) != 0)
			n_fail++;
		CHECK(ncmd == 1 && cmds[0].codec_id == RDPGFX_CODECID_CLEARCODEC,
		      "after settle → ClearCodec for tiny changes");
	}
#undef CHECK

	if (dctx)
		clear_context_free(dctx);
	wayrdp_scheduler_close(s);
	free(dec);
	free(buf);
	printf("scheduler-test: %s\n", n_fail == 0 ? "ALL PASS" : "FAILURES");
	return n_fail;
}

/* Unit-test the damage tracker: dirty-tile detection, prev-frame update, and
 * row-run rectangle coalescing on a 256x128 surface (4x2 tiles of 64). */
static void dt_set(uint8_t* b, int stride, int x, int y, uint8_t v)
{
	uint8_t* p = b + (size_t)y * stride + (size_t)x * 4;
	p[0] = p[1] = p[2] = v;
	p[3] = 0xFF;
}

static int dt_covers(const wayrdp_rect* r, int n, int x, int y)
{
	for (int i = 0; i < n; i++)
		if (x >= r[i].x && x < r[i].x + r[i].w && y >= r[i].y && y < r[i].y + r[i].h)
			return 1;
	return 0;
}

static int run_damage_test(void)
{
	const int   w = 256, h = 128, stride = 256 * 4;
	uint8_t*    buf = malloc((size_t)stride * h);
	wayrdp_rect rects[96];
	int         n, n_fail = 0;

	memset(buf, 0x40, (size_t)stride * h);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
			buf[(size_t)y * stride + (size_t)x * 4 + 3] = 0xFF;

	wayrdp_damage* d = wayrdp_damage_new(w, h, 64);

#define CHECK(cond, desc)                                                      \
	do                                                                         \
	{                                                                          \
		bool _r = (cond);                                                      \
		printf("  [%s] %s\n", _r ? "ok  " : "FAIL", desc);                     \
		if (!_r)                                                               \
			n_fail++;                                                          \
	} while (0)

	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n > 0 && dt_covers(rects, n, 0, 0) && dt_covers(rects, n, 255, 127),
	      "first frame repaints the whole surface");

	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n == 0, "unchanged frame reports nothing");

	dt_set(buf, stride, 80, 10, 0xFF); /* tile (1,0) */
	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n == 1 && dt_covers(rects, n, 80, 10), "single-tile change -> 1 rect on it");
	CHECK(!dt_covers(rects, n, 0, 0) && !dt_covers(rects, n, 0, 64),
	      "change excludes untouched tiles/rows");

	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n == 0, "prev-frame updated -> repeat is clean");

	dt_set(buf, stride, 10, 80, 0xAA); /* tile (0,1) */
	dt_set(buf, stride, 80, 80, 0xAA); /* tile (1,1), adjacent */
	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n == 1 && dt_covers(rects, n, 10, 80) && dt_covers(rects, n, 80, 80),
	      "two adjacent tiles merge into 1 rect");

	(void)wayrdp_damage_compute(d, buf, stride, rects, 96);
	dt_set(buf, stride, 10, 10, 0x11);  /* tile (0,0) */
	dt_set(buf, stride, 200, 10, 0x11); /* tile (3,0), non-adjacent */
	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n == 2 && dt_covers(rects, n, 10, 10) && dt_covers(rects, n, 200, 10),
	      "two non-adjacent tiles -> 2 rects");
	CHECK(!dt_covers(rects, n, 80, 10), "gap tile between them is not sent");

	(void)wayrdp_damage_compute(d, buf, stride, rects, 96); /* settle to clean */

	wayrdp_damage_reset(d);
	n = wayrdp_damage_compute(d, buf, stride, rects, 96);
	CHECK(n > 0 && dt_covers(rects, n, 0, 0) && dt_covers(rects, n, 255, 127),
	      "reset() forces a full repaint");
#undef CHECK

	wayrdp_damage_free(d);
	free(buf);
	printf("damage-test: %s\n", n_fail == 0 ? "ALL PASS" : "FAILURES");
	return n_fail;
}
#endif /* WAYRDP_DIAGNOSTICS */

int main(int argc, char** argv)
{
	wayrdp_server_config cfg = {
		.bind = NULL,
		.port = WAYRDP_DEFAULT_PORT,
		.pam_service = "wayrdp",
		.reconnect_window_s = 30,
		.lock_on_release = 1, /* secure default: lock the desktop on disconnect */
		.stop = &g_stop,
	};

	const char* token_path = NULL;
	int         reset_consent = 0;
#ifdef WAYRDP_DIAGNOSTICS
	int capture_test = 0;
	int input_test = 0;
#endif

	/* Allowlist accumulated from --allow-user (NULL-terminated). */
	const char* allow[32] = { 0 };
	size_t      allow_n = 0;

	enum
	{
		OPT_TOKEN = 256,
		OPT_CONFIG,
		OPT_CAPTURE_TEST,
		OPT_INPUT_TEST,
		OPT_AUTH_TEST,
		OPT_CLEARCODEC_TEST,
		OPT_DAMAGE_TEST,
		OPT_SCHEDULER_TEST,
		OPT_ALLOW_USER,
		OPT_PAM_SERVICE,
		OPT_RECONNECT,
		OPT_LOGOUT_ON_RELEASE,
		OPT_NO_LOCK,
		OPT_NTLM_SAM,
		OPT_RESET_CONSENT,
		OPT_H264_BITRATE,
		OPT_H264_ENCODER,
		OPT_CODEC,
		OPT_LOG,
	};
	static const struct option opts[] = {
		{ "bind", required_argument, NULL, 'b' },
		{ "port", required_argument, NULL, 'p' },
		{ "config", required_argument, NULL, OPT_CONFIG },
		{ "token", required_argument, NULL, OPT_TOKEN },
		{ "allow-user", required_argument, NULL, OPT_ALLOW_USER },
		{ "pam-service", required_argument, NULL, OPT_PAM_SERVICE },
		{ "reconnect-window", required_argument, NULL, OPT_RECONNECT },
		{ "logout-on-release", no_argument, NULL, OPT_LOGOUT_ON_RELEASE },
		{ "no-lock", no_argument, NULL, OPT_NO_LOCK },
		{ "ntlm-sam", required_argument, NULL, OPT_NTLM_SAM },
		{ "reset-consent", no_argument, NULL, OPT_RESET_CONSENT },
		{ "h264-bitrate", required_argument, NULL, OPT_H264_BITRATE },
		{ "h264-encoder", required_argument, NULL, OPT_H264_ENCODER },
		{ "codec", required_argument, NULL, OPT_CODEC },
		{ "log", required_argument, NULL, OPT_LOG },
#ifdef WAYRDP_DIAGNOSTICS
		{ "capture-test", no_argument, NULL, OPT_CAPTURE_TEST },
		{ "input-test", no_argument, NULL, OPT_INPUT_TEST },
		{ "auth-test", no_argument, NULL, OPT_AUTH_TEST },
		{ "clearcodec-test", no_argument, NULL, OPT_CLEARCODEC_TEST },
		{ "damage-test", no_argument, NULL, OPT_DAMAGE_TEST },
		{ "scheduler-test", no_argument, NULL, OPT_SCHEDULER_TEST },
#endif
		{ "version", no_argument, NULL, 'V' },
		{ "help", no_argument, NULL, 'h' },
		{ 0, 0, 0, 0 },
	};

	/* Load the config file first so CLI args (parsed below) override it. The path
	 * comes from --config, else the default under XDG config. */
	const char* config_path = NULL;
	for (int i = 1; i < argc; i++)
	{
		if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
			config_path = argv[i + 1];
		else if (strncmp(argv[i], "--config=", 9) == 0)
			config_path = argv[i] + 9;
	}
	char config_buf[1024];
	if (!config_path)
	{
		const char* xdg = getenv("XDG_CONFIG_HOME");
		const char* home = getenv("HOME");
		if (xdg && *xdg)
			snprintf(config_buf, sizeof(config_buf), "%s/wayrdp/wayrdp.conf", xdg);
		else if (home && *home)
			snprintf(config_buf, sizeof(config_buf), "%s/.config/wayrdp/wayrdp.conf", home);
		else
			config_buf[0] = '\0';
		config_path = config_buf;
	}
	if (*config_path)
		wayrdp_config_load(config_path, &cfg, allow, sizeof(allow) / sizeof(allow[0]), &allow_n);

	int c;
	while ((c = getopt_long(argc, argv, "b:p:Vh", opts, NULL)) != -1)
	{
		switch (c)
		{
			case 'b':
				cfg.bind = optarg;
				break;
			case 'p':
			{
				char* end = NULL;
				long  v = strtol(optarg, &end, 10);
				if (*end != '\0' || v <= 0 || v > 65535)
				{
					fprintf(stderr, "invalid --port: %s\n", optarg);
					return EXIT_FAILURE;
				}
				cfg.port = (int)v;
				break;
			}
			case OPT_CONFIG:
				break; /* handled in the pre-scan before getopt */
			case OPT_TOKEN:
				token_path = optarg;
				break;
			case OPT_ALLOW_USER:
				if (allow_n < (sizeof(allow) / sizeof(allow[0])) - 1)
					allow[allow_n++] = optarg;
				break;
			case OPT_PAM_SERVICE:
				cfg.pam_service = optarg;
				break;
			case OPT_RECONNECT:
				cfg.reconnect_window_s = (int)strtol(optarg, NULL, 10);
				break;
			case OPT_LOGOUT_ON_RELEASE:
				cfg.logout_on_release = 1;
				break;
			case OPT_NO_LOCK:
				cfg.lock_on_release = 0;
				break;
			case OPT_NTLM_SAM:
				cfg.ntlm_sam = optarg;
				break;
			case OPT_RESET_CONSENT:
				reset_consent = 1;
				break;
			case OPT_H264_BITRATE:
				cfg.h264_bitrate_kbps = (int)strtol(optarg, NULL, 10);
				break;
			case OPT_H264_ENCODER:
				cfg.h264_encoder = wayrdp_h264_encoder_from_string(optarg);
				break;
			case OPT_CODEC:
				cfg.codec_pref = wayrdp_codec_pref_from_string(optarg);
				break;
			case OPT_LOG:
				cfg.log_path = optarg;
				break;
#ifdef WAYRDP_DIAGNOSTICS
			case OPT_CAPTURE_TEST:
				capture_test = 1;
				break;
			case OPT_INPUT_TEST:
				input_test = 1;
				break;
			case OPT_AUTH_TEST:
				return run_auth_test() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
			case OPT_CLEARCODEC_TEST:
				return run_clearcodec_test() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
			case OPT_DAMAGE_TEST:
				return run_damage_test() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
			case OPT_SCHEDULER_TEST:
				return run_scheduler_test() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
#endif
			case 'V':
				printf("wayrdp %s\n", WAYRDP_VERSION);
				return EXIT_SUCCESS;
			case 'h':
				usage(argv[0]);
				return EXIT_SUCCESS;
			default:
				usage(argv[0]);
				return EXIT_FAILURE;
		}
	}

	/* Restore-token path: --token (CLI) wins, else the config file's value, else
	 * the default under XDG config. */
	char token_buf[1024];
	if (!token_path)
		token_path = cfg.token_path; /* from config file (may be NULL) */
	if (!token_path)
	{
		const char* xdg = getenv("XDG_CONFIG_HOME");
		const char* home = getenv("HOME");
		if (xdg && *xdg)
			snprintf(token_buf, sizeof(token_buf), "%s/wayrdp/portal-token", xdg);
		else if (home && *home)
			snprintf(token_buf, sizeof(token_buf), "%s/.config/wayrdp/portal-token", home);
		else
			snprintf(token_buf, sizeof(token_buf), "portal-token");
		token_path = token_buf;
	}

	/* Default the allowlist to the user wayrdp runs as (its own session). */
	if (allow_n == 0)
	{
		const struct passwd* pw = getpwuid(geteuid());
		if (pw && pw->pw_name)
			allow[allow_n++] = pw->pw_name;
	}
	cfg.allow_users = allow;

	struct sigaction sa = { 0 };
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (cfg.log_path && *cfg.log_path && redirect_log(cfg.log_path) != 0)
		fprintf(stdout, "warning: could not open log file '%s' — logging to stderr\n",
		        cfg.log_path);

	wlog_info("wayrdp %s starting", WAYRDP_VERSION);

#ifdef WAYRDP_DIAGNOSTICS
	if (capture_test)
		return run_capture_test(token_path, 30) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
	if (input_test)
		return run_input_test() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
#endif

	/* Drop the cached portal consent so the next capture re-prompts — this is how
	 * you pick a different monitor (the portal's dialog is the monitor selector). */
	if (reset_consent && token_path && *token_path)
	{
		if (unlink(token_path) == 0)
			wlog_info("reset consent: removed %s — the portal will prompt to re-select", token_path);
	}

	cfg.token_path = token_path;
	int rc = wayrdp_server_run(&cfg);
	wlog_info("wayrdp exiting (rc=%d)", rc);
	return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
