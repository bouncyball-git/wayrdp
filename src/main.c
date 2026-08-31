#include <errno.h>
#include <getopt.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <winpr/wlog.h>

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
#include "input/input.h"
#include "input/pointer.h"
#endif

/* Defined by the build from the version in CMakeLists.txt — the single source of
 * truth. Deliberately no fallback literal here: a second copy is exactly what let the
 * binary and the package version drift apart. */
#ifndef WAYRDP_VERSION
#error "WAYRDP_VERSION must be defined by the build (see CMakeLists.txt)"
#endif

#define WAYRDP_DEFAULT_PORT 3389

static volatile sig_atomic_t g_stop = 0;

/* wayrdp's config directory: $XDG_CONFIG_HOME/wayrdp, else ~/.config/wayrdp. */
static void config_dir(char* out, size_t n)
{
	const char* xdg = getenv("XDG_CONFIG_HOME");
	const char* home = getenv("HOME");
	if (xdg && *xdg)
		snprintf(out, n, "%s/wayrdp", xdg);
	else if (home && *home)
		snprintf(out, n, "%s/.config/wayrdp", home);
	else
		snprintf(out, n, ".");
}

/* Resolve a `log` value to a full path. An absolute path is taken as given; anything
 * else (a bare filename, or empty for the default) lands in the log/ directory beside
 * the config — ~/.config/wayrdp/log/ — so logs have a home without needing root or a
 * path in the config. */
static void resolve_log_path(const char* v, char* out, size_t n)
{
	if (v && v[0] == '/')
	{
		snprintf(out, n, "%s", v);
		return;
	}
	char dir[768];
	config_dir(dir, sizeof(dir));
	snprintf(out, n, "%s/log/%s", dir, (v && *v) ? v : "wayrdp.log");
}

/* mkdir -p for a file's parent directories (best effort; open reports real errors). */
static void make_parent_dirs(const char* path)
{
	char tmp[1024];
	snprintf(tmp, sizeof(tmp), "%s", path);
	char* slash = strrchr(tmp, '/');
	if (!slash || slash == tmp)
		return;
	*slash = '\0';
	for (char* p = tmp + 1; *p; p++)
	{
		if (*p != '/')
			continue;
		*p = '\0';
		mkdir(tmp, 0700);
		*p = '/';
	}
	mkdir(tmp, 0700);
}

/* Point stderr at `path` (append) so both our wlog_* output and FreeRDP's WLog —
 * which all goes to stderr — land in one log file. dup2 (not freopen) keeps
 * stderr valid if the open fails; line-buffered so `tail -f` sees lines live. */
static int redirect_log(const char* path)
{
	make_parent_dirs(path); /* create ~/.config/wayrdp/log/ on first use */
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
	       "  --log FILE         Append all logs (ours + FreeRDP's) to FILE instead of stderr.\n"
	       "                     A bare name goes in ~/.config/wayrdp/log/ (created if needed);\n"
	       "                     an absolute path is used as given.\n"
	       "  --syslog           Log to syslog/journald with real severities (for systemd;\n"
	       "                     `journalctl -t wayrdp` / `journalctl -p warning` then work)\n"
	       "  --log-level LVL    Minimum level: debug, info (default), warn, error.\n"
	       "                     'debug' also turns on FreeRDP's own debug output (very\n"
	       "                     chatty) — use it when reporting a bug.\n"
	       "  --syslog-facility F  Syslog facility (implies --syslog): daemon (default), user,\n"
	       "                     local0..local7, auth, authpriv, syslog. Use a localN facility\n"
	       "                     plus one rsyslog rule to send wayrdp to its own file.\n"
	       "  --allow-user USER  Allow this user to connect (repeatable; default: the running "
	       "user)\n"
	       "  --pam-service NAME PAM service name (default: wayrdp)\n"
	       "  --reconnect-window S  Hold the session S seconds for the owner to reconnect "
	       "(default: 30)\n"
	       "  --capture-idle-timeout S  Tear down the screen-share S seconds after the last\n"
	       "                     client disconnects (0 = at once); a reconnect within S resumes\n"
	       "                     instantly. Smaller = KDE 'sharing' indicator clears sooner but\n"
	       "                     reconnects re-open the capture (~1s). (default: 3)\n"
	       "  --capture-display UUID  Prefer this KScreen output UUID (see 'kscreen-doctor -o');\n"
	       "                     default auto = primary, then any enabled+connected.\n"
	       "  --no-respect-client-resolution  Stream the monitor 1:1 instead of downscaling it\n"
	       "                     into the size the client asks for (MS-RDPEDISP). Default is to\n"
	       "                     respect it, so the client never has to scroll or rescale.\n"
	       "  --lock-on-release  Lock the desktop on disconnect (default: leave it unlocked)\n"
	       "  --logout-on-release   loginctl terminate-user on release (instead of locking)\n"
	       "  --set-nla-password Set the NLA password (writes its NT hash to the SAM file), exit.\n"
	       "                     NLA's secret is separate from your login password (NTLM≠PAM).\n"
	       "  --ntlm-sam FILE    Use NLA with this NTLM SAM file. NLA is the master-switched by the\n"
	       "                     'ntlm-sam' config key (set by default → NLA when the file exists,\n"
	       "                     TLS+PAM if not; comment it out to disable NLA entirely).\n"
	       "  --reset-consent    Forget the saved portal consent and re-prompt (to pick a "
	       "monitor)\n"
	       "  --h264-bitrate KBPS  AVC420 bitrate in kbps (0 = auto, resolution-scaled)\n"
	       "  --h264-encoder ENC   AVC420 backend: auto|nvenc|vaapi|x264 (default: auto)\n"
	       "  --codec CODEC        auto|clear|no-avc (default auto = full-frame AVC420/H.264,\n"
	       "                       fast+smooth; clear = lossless ClearCodec [EXPERIMENTAL];\n"
	       "                       no-avc = never H.264, force RemoteFX Progressive)\n"
	       "  --no-avc           Shorthand for --codec no-avc (exclude AVC/H.264)\n"
#ifdef WAYRDP_DIAGNOSTICS
	       "  --capture-test     Open the Wayland capture, grab frames, write a PPM, exit\n"
	       "  --input-test       Inject a test cursor + keyboard sequence via uinput, exit\n"
	       "  --auth-test        Exercise the single-owner ownership state machine, exit\n"
	       "  --clearcodec-test  Round-trip the ClearCodec encoder vs FreeRDP's decoder, exit\n"
#endif
	       "  --version          Print version and exit\n"
	       "  --help             Print this help and exit\n",
	       argv0, WAYRDP_DEFAULT_PORT);
}

/* Read a line from stdin with terminal echo off (for password entry). Returns 0 on
 * success; trailing CR/LF stripped. */
static int read_secret(const char* prompt, char* buf, size_t len)
{
	fputs(prompt, stdout);
	fflush(stdout);

	struct termios old;
	const int      tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
	if (tty)
	{
		struct termios noecho = old;
		noecho.c_lflag &= ~(tcflag_t)ECHO;
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &noecho);
	}

	char* r = fgets(buf, (int)len, stdin);
	if (tty)
	{
		tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
		fputs("\n", stdout);
	}
	if (!r)
		return -1;
	buf[strcspn(buf, "\r\n")] = '\0';
	return 0;
}

/* One-shot MD4 (RFC 1320). We carry our own because the NT hash is MD4-based and
 * OpenSSL 3 dropped MD4 from the default provider, so WinPR's NTOWFv1A fails at
 * runtime. Only used here for provisioning; server-side NLA needs no MD4. */
static void md4(const uint8_t* msg, size_t len, uint8_t out[16])
{
	uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
	size_t   total = len + 1;
	while (total % 64 != 56)
		total++;
	total += 8;
	uint8_t* m = calloc(1, total);
	if (!m)
		return;
	memcpy(m, msg, len);
	m[len] = 0x80;
	uint64_t bits = (uint64_t)len * 8;
	for (int i = 0; i < 8; i++)
		m[total - 8 + i] = (uint8_t)((bits >> (8 * i)) & 0xFF);

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define MF(x, y, z) (((x) & (y)) | (~(x) & (z)))
#define MG(x, y, z) (((x) & (y)) | ((x) & (z)) | ((y) & (z)))
#define MH(x, y, z) ((x) ^ (y) ^ (z))
	for (size_t off = 0; off < total; off += 64)
	{
		uint32_t X[16];
		for (int i = 0; i < 16; i++)
			X[i] = (uint32_t)m[off + 4 * i] | ((uint32_t)m[off + 4 * i + 1] << 8) |
			       ((uint32_t)m[off + 4 * i + 2] << 16) | ((uint32_t)m[off + 4 * i + 3] << 24);
		uint32_t a = a0, b = b0, c = c0, d = d0;
#define R1(a, b, c, d, k, s) (a) = ROL((a) + MF(b, c, d) + X[k], s)
		R1(a, b, c, d, 0, 3); R1(d, a, b, c, 1, 7); R1(c, d, a, b, 2, 11); R1(b, c, d, a, 3, 19);
		R1(a, b, c, d, 4, 3); R1(d, a, b, c, 5, 7); R1(c, d, a, b, 6, 11); R1(b, c, d, a, 7, 19);
		R1(a, b, c, d, 8, 3); R1(d, a, b, c, 9, 7); R1(c, d, a, b, 10, 11); R1(b, c, d, a, 11, 19);
		R1(a, b, c, d, 12, 3); R1(d, a, b, c, 13, 7); R1(c, d, a, b, 14, 11); R1(b, c, d, a, 15, 19);
#define R2(a, b, c, d, k, s) (a) = ROL((a) + MG(b, c, d) + X[k] + 0x5a827999, s)
		R2(a, b, c, d, 0, 3); R2(d, a, b, c, 4, 5); R2(c, d, a, b, 8, 9); R2(b, c, d, a, 12, 13);
		R2(a, b, c, d, 1, 3); R2(d, a, b, c, 5, 5); R2(c, d, a, b, 9, 9); R2(b, c, d, a, 13, 13);
		R2(a, b, c, d, 2, 3); R2(d, a, b, c, 6, 5); R2(c, d, a, b, 10, 9); R2(b, c, d, a, 14, 13);
		R2(a, b, c, d, 3, 3); R2(d, a, b, c, 7, 5); R2(c, d, a, b, 11, 9); R2(b, c, d, a, 15, 13);
#define R3(a, b, c, d, k, s) (a) = ROL((a) + MH(b, c, d) + X[k] + 0x6ed9eba1, s)
		R3(a, b, c, d, 0, 3); R3(d, a, b, c, 8, 9); R3(c, d, a, b, 4, 11); R3(b, c, d, a, 12, 15);
		R3(a, b, c, d, 2, 3); R3(d, a, b, c, 10, 9); R3(c, d, a, b, 6, 11); R3(b, c, d, a, 14, 15);
		R3(a, b, c, d, 1, 3); R3(d, a, b, c, 9, 9); R3(c, d, a, b, 5, 11); R3(b, c, d, a, 13, 15);
		R3(a, b, c, d, 3, 3); R3(d, a, b, c, 11, 9); R3(c, d, a, b, 7, 11); R3(b, c, d, a, 15, 15);
#undef R1
#undef R2
#undef R3
		a0 += a; b0 += b; c0 += c; d0 += d;
	}
#undef ROL
#undef MF
#undef MG
#undef MH
	const uint32_t v[4] = { a0, b0, c0, d0 };
	for (int i = 0; i < 4; i++)
	{
		out[4 * i] = (uint8_t)(v[i] & 0xFF);
		out[4 * i + 1] = (uint8_t)((v[i] >> 8) & 0xFF);
		out[4 * i + 2] = (uint8_t)((v[i] >> 16) & 0xFF);
		out[4 * i + 3] = (uint8_t)((v[i] >> 24) & 0xFF);
	}
	explicit_bzero(m, total);
	free(m);
}

/* NT hash = MD4(UTF-16LE(password)). ASCII passwords only (each byte → byte,0);
 * a non-ASCII byte returns -1 since we don't carry a full UTF-8→UTF-16 converter. */
static int nt_hash(const char* pw, uint8_t out[16])
{
	const size_t n = strlen(pw);
	uint8_t*     u16 = calloc(n ? n : 1, 2);
	if (!u16)
		return -1;
	for (size_t i = 0; i < n; i++)
	{
		if ((unsigned char)pw[i] >= 0x80)
		{
			explicit_bzero(u16, n * 2);
			free(u16);
			return -1;
		}
		u16[2 * i] = (uint8_t)pw[i];
	}
	md4(u16, n * 2, out);
	explicit_bzero(u16, n * 2);
	free(u16);
	return 0;
}

/* --set-nla-password: provision the NLA credential. NLA (CredSSP/NTLM) authenticates
 * against an NT password hash, which PAM cannot provide — so we compute it here and
 * write a WinPR SAM file ("user:::NTHASH:"). NLA turns on automatically when this file
 * exists. The NLA secret is independent of the system login password (NTLM limitation). */
static int run_set_nla_password(const char* sam_path, const char* user)
{
	if (!user || !*user)
	{
		fprintf(stderr, "set-nla-password: could not determine the user\n");
		return 1;
	}

	char p1[256], p2[256];
	if (read_secret("NLA password: ", p1, sizeof(p1)) != 0 ||
	    read_secret("Confirm password: ", p2, sizeof(p2)) != 0)
		return 1;
	if (strcmp(p1, p2) != 0)
	{
		fprintf(stderr, "set-nla-password: passwords do not match\n");
		return 1;
	}
	if (!*p1)
	{
		fprintf(stderr, "set-nla-password: empty password\n");
		return 1;
	}

	uint8_t nt[16];
	if (nt_hash(p1, nt) != 0)
	{
		fprintf(stderr, "set-nla-password: only ASCII passwords are supported "
		                "(NTLM NT hash, no UTF-8→UTF-16 converter)\n");
		explicit_bzero(p1, sizeof(p1));
		explicit_bzero(p2, sizeof(p2));
		return 1;
	}
	char hex[33];
	for (int i = 0; i < 16; i++)
		snprintf(hex + i * 2, 3, "%02X", nt[i]);

	/* Ensure the parent directory exists (best-effort), then write 0600. */
	char dir[1024];
	snprintf(dir, sizeof(dir), "%s", sam_path);
	char* slash = strrchr(dir, '/');
	if (slash)
	{
		*slash = '\0';
		mkdir(dir, 0700); /* ignore EEXIST */
	}

	FILE* f = fopen(sam_path, "we");
	if (!f)
	{
		fprintf(stderr, "set-nla-password: cannot write %s: %s\n", sam_path, strerror(errno));
		return 1;
	}
	fchmod(fileno(f), 0600);
	fprintf(f, "%s:::%s:\n", user, hex);
	fclose(f);

	explicit_bzero(p1, sizeof(p1));
	explicit_bzero(p2, sizeof(p2));
	explicit_bzero(nt, sizeof(nt));

	printf("Wrote NLA credential for '%s' to %s.\n", user, sam_path);
	printf("NLA is used on the next start when 'ntlm-sam' is enabled in the config "
	       "(it is by default); comment it out to disable NLA.\n");
	return 0;
}

#ifdef WAYRDP_DIAGNOSTICS
/* Diagnostic subcommands (--capture-test/--input-test/--auth-test). Compiled in
 * only when WAYRDP_DIAGNOSTICS is set (dev builds); stripped from release. */

/* Grab `frames` frames from the live session and write the last one to
 * capture-test.ppm. Verifies the Phase 3 capture path end to end. */
static int run_capture_test(const char* token_path, int frames)
{
	wayrdp_capture* cap = wayrdp_capture_open(token_path, NULL);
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
#endif /* WAYRDP_DIAGNOSTICS */

int main(int argc, char** argv)
{
	wayrdp_server_config cfg = {
		.bind = NULL,
		.port = WAYRDP_DEFAULT_PORT,
		.pam_service = "wayrdp",
		.reconnect_window_s = 30,
		.capture_idle_timeout_s = 3, /* tear the screencast down 3s after the last client leaves */
		.respect_client_res = 1,     /* honour the client's requested resolution */
		.lock_on_release = 0, /* default: leave the session untouched on disconnect */
		.clipboard = 1,       /* default: clipboard redirection on (client must enable it too) */
		.audio = 1,           /* default: audio output on (client must enable it too) */
		.stop = &g_stop,
	};

	const char* token_path = NULL;
	int         reset_consent = 0;
	int         set_nla_password = 0;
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
		OPT_ALLOW_USER,
		OPT_PAM_SERVICE,
		OPT_RECONNECT,
		OPT_CAPTURE_IDLE_TIMEOUT,
		OPT_CAPTURE_DISPLAY,
		OPT_NO_RESPECT_CLIENT_RES,
		OPT_LOGOUT_ON_RELEASE,
		OPT_LOCK_ON_RELEASE,
		OPT_NTLM_SAM,
		OPT_SET_NLA_PASSWORD,
		OPT_RESET_CONSENT,
		OPT_H264_BITRATE,
		OPT_H264_ENCODER,
		OPT_CODEC,
		OPT_NO_AVC,
		OPT_LOG,
		OPT_SYSLOG,
		OPT_LOG_LEVEL,
		OPT_SYSLOG_FACILITY,
	};
	static const struct option opts[] = {
		{ "bind", required_argument, NULL, 'b' },
		{ "port", required_argument, NULL, 'p' },
		{ "config", required_argument, NULL, OPT_CONFIG },
		{ "token", required_argument, NULL, OPT_TOKEN },
		{ "allow-user", required_argument, NULL, OPT_ALLOW_USER },
		{ "pam-service", required_argument, NULL, OPT_PAM_SERVICE },
		{ "reconnect-window", required_argument, NULL, OPT_RECONNECT },
		{ "capture-idle-timeout", required_argument, NULL, OPT_CAPTURE_IDLE_TIMEOUT },
		{ "capture-display", required_argument, NULL, OPT_CAPTURE_DISPLAY },
		{ "no-respect-client-resolution", no_argument, NULL, OPT_NO_RESPECT_CLIENT_RES },
		{ "logout-on-release", no_argument, NULL, OPT_LOGOUT_ON_RELEASE },
		{ "lock-on-release", no_argument, NULL, OPT_LOCK_ON_RELEASE },
		{ "ntlm-sam", required_argument, NULL, OPT_NTLM_SAM },
		{ "set-nla-password", no_argument, NULL, OPT_SET_NLA_PASSWORD },
		{ "reset-consent", no_argument, NULL, OPT_RESET_CONSENT },
		{ "h264-bitrate", required_argument, NULL, OPT_H264_BITRATE },
		{ "h264-encoder", required_argument, NULL, OPT_H264_ENCODER },
		{ "codec", required_argument, NULL, OPT_CODEC },
		{ "no-avc", no_argument, NULL, OPT_NO_AVC },
		{ "log", required_argument, NULL, OPT_LOG },
		{ "syslog", no_argument, NULL, OPT_SYSLOG },
		{ "log-level", required_argument, NULL, OPT_LOG_LEVEL },
		{ "syslog-facility", required_argument, NULL, OPT_SYSLOG_FACILITY },
#ifdef WAYRDP_DIAGNOSTICS
		{ "capture-test", no_argument, NULL, OPT_CAPTURE_TEST },
		{ "input-test", no_argument, NULL, OPT_INPUT_TEST },
		{ "auth-test", no_argument, NULL, OPT_AUTH_TEST },
		{ "clearcodec-test", no_argument, NULL, OPT_CLEARCODEC_TEST },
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
			case OPT_CAPTURE_IDLE_TIMEOUT:
				cfg.capture_idle_timeout_s = (int)strtol(optarg, NULL, 10);
				break;
			case OPT_CAPTURE_DISPLAY:
				cfg.capture_display = optarg;
				break;
			case OPT_NO_RESPECT_CLIENT_RES:
				cfg.respect_client_res = 0;
				break;
			case OPT_LOGOUT_ON_RELEASE:
				cfg.logout_on_release = 1;
				break;
			case OPT_LOCK_ON_RELEASE:
				cfg.lock_on_release = 1;
				break;
			case OPT_NTLM_SAM:
				cfg.ntlm_sam = optarg;
				break;
			case OPT_SET_NLA_PASSWORD:
				set_nla_password = 1;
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
			case OPT_NO_AVC:
				cfg.codec_pref = WAYRDP_CODEC_PREF_NO_AVC;
				break;
			case OPT_LOG:
				cfg.log_path = optarg;
				break;
			case OPT_SYSLOG:
				cfg.use_syslog = 1;
				break;
			case OPT_LOG_LEVEL:
				cfg.log_level = optarg;
				break;
			case OPT_SYSLOG_FACILITY:
				cfg.syslog_facility = optarg;
				cfg.use_syslog = 1; /* naming a facility implies --syslog */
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

	/* Provision the NLA credential and exit (one-shot admin command). Write to the
	 * configured SAM path if set, else the default under XDG config. The SAM user is
	 * the primary allowed user — the account the client authenticates as. */
	if (set_nla_password)
	{
		char        sam_buf[1024];
		const char* sam_path = cfg.ntlm_sam;
		if (!sam_path)
		{
			const char* xdg = getenv("XDG_CONFIG_HOME");
			const char* home = getenv("HOME");
			if (xdg && *xdg)
				snprintf(sam_buf, sizeof(sam_buf), "%s/wayrdp/sam", xdg);
			else if (home && *home)
				snprintf(sam_buf, sizeof(sam_buf), "%s/.config/wayrdp/sam", home);
			else
				snprintf(sam_buf, sizeof(sam_buf), "sam");
			sam_path = sam_buf;
		}
		return run_set_nla_password(sam_path, allow_n ? allow[0] : NULL) == 0 ? EXIT_SUCCESS
		                                                                      : EXIT_FAILURE;
	}

	struct sigaction sa = { 0 };
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	/* Logging policy, before anything chatty runs. The threshold and the syslog
	 * routing are applied to FreeRDP's WLog as well, so its output follows the same
	 * rules as ours (journald gets real priorities under systemd). */
	if (cfg.log_level && *cfg.log_level)
	{
		const int lvl = wlog_level_from_string(cfg.log_level);
		if (lvl < 0)
			wlog_warn("log-level '%s' unknown (use debug|info|warn|error) — keeping the default",
			          cfg.log_level);
		else
		{
			wlog_set_level((wlog_lvl)lvl);
			WLog_SetLogLevel(WLog_GetRoot(), lvl == WLOG_LVL_ERROR   ? WLOG_ERROR
			                                 : lvl == WLOG_LVL_WARN  ? WLOG_WARN
			                                 : lvl == WLOG_LVL_DEBUG ? WLOG_DEBUG
			                                                         : WLOG_INFO);
		}
	}
	if (cfg.use_syslog)
	{
		int fac = -1; /* -1 = LOG_DAEMON default */
		if (cfg.syslog_facility && *cfg.syslog_facility)
		{
			fac = wlog_facility_from_string(cfg.syslog_facility);
			if (fac < 0)
				wlog_warn("syslog-facility '%s' unknown (use daemon|user|local0..7|auth|"
				          "authpriv|syslog) — using daemon",
				          cfg.syslog_facility);
		}
		wlog_use_syslog("wayrdp", fac);
		if (!WLog_SetLogAppenderType(WLog_GetRoot(), WLOG_APPENDER_SYSLOG))
			wlog_warn("syslog: FreeRDP's WLog could not switch appenders — its output stays "
			          "on stderr");
	}

	if (cfg.log_path && *cfg.log_path)
	{
		char log_buf[1024];
		resolve_log_path(cfg.log_path, log_buf, sizeof(log_buf));
		if (redirect_log(log_buf) != 0)
			fprintf(stdout, "warning: could not open log file '%s' — logging to stderr\n", log_buf);
	}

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
