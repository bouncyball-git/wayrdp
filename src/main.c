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
#include "auth.h"
#include "capture/capture.h"
#include "input/input.h"
#include "input/pointer.h"
#endif

#define WAYRDP_VERSION      "0.1.0-dev"
#define WAYRDP_DEFAULT_PORT 3389

static volatile sig_atomic_t g_stop = 0;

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
#ifdef WAYRDP_DIAGNOSTICS
	       "  --capture-test     Open the Wayland capture, grab frames, write a PPM, exit\n"
	       "  --input-test       Inject a test cursor + keyboard sequence via uinput, exit\n"
	       "  --auth-test        Exercise the single-owner ownership state machine, exit\n"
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
		OPT_ALLOW_USER,
		OPT_PAM_SERVICE,
		OPT_RECONNECT,
		OPT_LOGOUT_ON_RELEASE,
		OPT_NO_LOCK,
		OPT_NTLM_SAM,
		OPT_RESET_CONSENT,
		OPT_H264_BITRATE,
		OPT_H264_ENCODER,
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
#ifdef WAYRDP_DIAGNOSTICS
		{ "capture-test", no_argument, NULL, OPT_CAPTURE_TEST },
		{ "input-test", no_argument, NULL, OPT_INPUT_TEST },
		{ "auth-test", no_argument, NULL, OPT_AUTH_TEST },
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
#ifdef WAYRDP_DIAGNOSTICS
			case OPT_CAPTURE_TEST:
				capture_test = 1;
				break;
			case OPT_INPUT_TEST:
				input_test = 1;
				break;
			case OPT_AUTH_TEST:
				return run_auth_test() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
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
