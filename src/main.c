#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "capture/capture.h"
#include "log.h"
#include "server.h"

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
	       "  --bind ADDR        Listen address (default: all interfaces)\n"
	       "  --port PORT        Listen port (default: %d)\n"
	       "  --token PATH       Restore-token cache path (default: ~/.config/wayrdp/portal-token)\n"
	       "  --capture-test     Open the Wayland capture, grab frames, write a PPM, exit\n"
	       "  --version          Print version and exit\n"
	       "  --help             Print this help and exit\n",
	       argv0, WAYRDP_DEFAULT_PORT);
}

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

int main(int argc, char** argv)
{
	wayrdp_server_config cfg = {
		.bind = NULL,
		.port = WAYRDP_DEFAULT_PORT,
		.stop = &g_stop,
	};

	const char* token_path = NULL;
	int         capture_test = 0;

	enum
	{
		OPT_TOKEN = 256,
		OPT_CAPTURE_TEST,
	};
	static const struct option opts[] = {
		{ "bind", required_argument, NULL, 'b' },
		{ "port", required_argument, NULL, 'p' },
		{ "token", required_argument, NULL, OPT_TOKEN },
		{ "capture-test", no_argument, NULL, OPT_CAPTURE_TEST },
		{ "version", no_argument, NULL, 'V' },
		{ "help", no_argument, NULL, 'h' },
		{ 0, 0, 0, 0 },
	};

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
			case OPT_TOKEN:
				token_path = optarg;
				break;
			case OPT_CAPTURE_TEST:
				capture_test = 1;
				break;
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

	/* Default restore-token path under XDG config. */
	char token_buf[1024];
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

	struct sigaction sa = { 0 };
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	wlog_info("wayrdp %s starting", WAYRDP_VERSION);

	if (capture_test)
		return run_capture_test(token_path, 30) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;

	cfg.token_path = token_path;
	int rc = wayrdp_server_run(&cfg);
	wlog_info("wayrdp exiting (rc=%d)", rc);
	return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
