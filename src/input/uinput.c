#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>

#include "../log.h"
#include "input.h"
#include "pointer.h"

struct wayrdp_input
{
	int                   fd;
	wayrdp_input_geometry g;
	int                   caps, num, scroll; /* last-known lock LED state (0/1) */
};

static void drain_leds(struct wayrdp_input* in);

static void emit(int fd, uint16_t type, uint16_t code, int32_t value)
{
	struct input_event ev;
	memset(&ev, 0, sizeof(ev)); /* kernel timestamps it */
	ev.type = type;
	ev.code = code;
	ev.value = value;
	if (write(fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev))
	{
		/* best-effort; a dropped event isn't worth tearing the session down */
	}
}

static void syn(int fd)
{
	emit(fd, EV_SYN, SYN_REPORT, 0);
}

/* Map an RDP AT set-1 scancode to a Linux evdev keycode. For the base block the
 * keycodes equal the scancodes; E0-prefixed (extended) keys need translation. */
static int scancode_to_evdev(int scancode, bool extended)
{
	if (extended)
	{
		switch (scancode)
		{
			case 0x1C: return KEY_KPENTER;
			case 0x1D: return KEY_RIGHTCTRL;
			case 0x35: return KEY_KPSLASH;
			case 0x38: return KEY_RIGHTALT;
			case 0x47: return KEY_HOME;
			case 0x48: return KEY_UP;
			case 0x49: return KEY_PAGEUP;
			case 0x4B: return KEY_LEFT;
			case 0x4D: return KEY_RIGHT;
			case 0x4F: return KEY_END;
			case 0x50: return KEY_DOWN;
			case 0x51: return KEY_PAGEDOWN;
			case 0x52: return KEY_INSERT;
			case 0x53: return KEY_DELETE;
			case 0x5B: return KEY_LEFTMETA;
			case 0x5C: return KEY_RIGHTMETA;
			case 0x5D: return KEY_COMPOSE;
			default: return scancode;
		}
	}
	return scancode;
}

static bool setup_device(int fd, const wayrdp_input_geometry* g)
{
	const int evbits[] = { EV_KEY, EV_SYN, EV_REL, EV_ABS, EV_LED };
	for (size_t i = 0; i < sizeof(evbits) / sizeof(evbits[0]); i++)
		if (ioctl(fd, UI_SET_EVBIT, evbits[i]) < 0)
			return false;

	/* Advertise lock LEDs so the compositor pushes their state to us (read back in
	 * drain_leds), letting wayrdp_input_sync_locks align with the client. */
	const int leds[] = { LED_NUML, LED_CAPSL, LED_SCROLLL };
	for (size_t i = 0; i < sizeof(leds) / sizeof(leds[0]); i++)
		if (ioctl(fd, UI_SET_LEDBIT, leds[i]) < 0)
			return false;

	/* All keyboard keycodes (1..255 covers everything we map). */
	for (int code = 1; code < 256; code++)
		if (ioctl(fd, UI_SET_KEYBIT, code) < 0)
			return false;

	const int btns[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };
	for (size_t i = 0; i < sizeof(btns) / sizeof(btns[0]); i++)
		if (ioctl(fd, UI_SET_KEYBIT, btns[i]) < 0)
			return false;

	if (ioctl(fd, UI_SET_RELBIT, REL_WHEEL) < 0 || ioctl(fd, UI_SET_RELBIT, REL_HWHEEL) < 0)
		return false;
	if (ioctl(fd, UI_SET_ABSBIT, ABS_X) < 0 || ioctl(fd, UI_SET_ABSBIT, ABS_Y) < 0)
		return false;

	struct uinput_user_dev uidev;
	memset(&uidev, 0, sizeof(uidev));
	strncpy(uidev.name, "wayrdp-input", UINPUT_MAX_NAME_SIZE - 1);
	uidev.id.bustype = BUS_VIRTUAL;
	uidev.id.vendor = 0x1234;
	uidev.id.product = 0x5678;
	uidev.id.version = 1;
	/* ABS range spans the whole logical desktop — libinput stretches the device
	 * across all outputs, so the range must match the desktop extent. */
	uidev.absmin[ABS_X] = 0;
	uidev.absmin[ABS_Y] = 0;
	uidev.absmax[ABS_X] = g->desk_w - 1;
	uidev.absmax[ABS_Y] = g->desk_h - 1;

	if (write(fd, &uidev, sizeof(uidev)) != (ssize_t)sizeof(uidev))
		return false;
	if (ioctl(fd, UI_DEV_CREATE) < 0)
		return false;
	return true;
}

wayrdp_input* wayrdp_input_open(const wayrdp_input_geometry* geom)
{
	if (geom->desk_w <= 0 || geom->desk_h <= 0 || geom->surface_w <= 0 || geom->surface_h <= 0)
	{
		wlog_error("input: invalid geometry");
		return NULL;
	}

	/* O_RDWR (not just write) so we can read the compositor's LED feedback for lock
	 * synchronisation; O_NONBLOCK so the LED drain never stalls the session. */
	int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
	{
		wlog_warn("input: cannot open /dev/uinput (need root or a udev rule granting the "
		          "input group) — input disabled");
		return NULL;
	}

	struct wayrdp_input* in = calloc(1, sizeof(*in));
	if (!in)
	{
		close(fd);
		return NULL;
	}
	in->fd = fd;
	in->g = *geom;

	if (!setup_device(fd, geom))
	{
		wlog_error("input: failed to create uinput device");
		close(fd);
		free(in);
		return NULL;
	}

	/* Give the compositor a moment to enumerate the device before injecting. */
	nanosleep(&(struct timespec){ .tv_nsec = 250 * 1000000L }, NULL);
	drain_leds(in); /* capture the initial lock state the compositor pushes on bind */
	wlog_info("input: uinput device created (ABS range %dx%d)", geom->desk_w, geom->desk_h);
	return in;
}

void wayrdp_input_key(wayrdp_input* in, int scancode, bool extended, bool down)
{
	int code = scancode_to_evdev(scancode, extended);
	if (code <= 0 || code > 255)
		return;
	emit(in->fd, EV_KEY, (uint16_t)code, down ? 1 : 0);
	syn(in->fd);
}

/* Map a Unicode codepoint to a US-layout evdev keycode (+shift). Returns false for
 * anything not on a US keyboard — uinput injects keycodes, so non-Latin / IME input
 * and non-US layouts can't be represented here. */
static bool unicode_to_us(uint32_t cp, int* key, bool* shift)
{
	*shift = false;
	if (cp >= 'a' && cp <= 'z') { *key = KEY_A + (int)(cp - 'a'); return true; }
	if (cp >= 'A' && cp <= 'Z') { *key = KEY_A + (int)(cp - 'A'); *shift = true; return true; }
	if (cp >= '1' && cp <= '9') { *key = KEY_1 + (int)(cp - '1'); return true; }
	switch (cp)
	{
		case '0': *key = KEY_0; return true;
		case ' ': *key = KEY_SPACE; return true;
		case '\t': *key = KEY_TAB; return true;
		case '\r': case '\n': *key = KEY_ENTER; return true;
		case '\b': *key = KEY_BACKSPACE; return true;
		case 0x1B: *key = KEY_ESC; return true;
		case '-': *key = KEY_MINUS; return true;
		case '=': *key = KEY_EQUAL; return true;
		case '[': *key = KEY_LEFTBRACE; return true;
		case ']': *key = KEY_RIGHTBRACE; return true;
		case '\\': *key = KEY_BACKSLASH; return true;
		case ';': *key = KEY_SEMICOLON; return true;
		case '\'': *key = KEY_APOSTROPHE; return true;
		case '`': *key = KEY_GRAVE; return true;
		case ',': *key = KEY_COMMA; return true;
		case '.': *key = KEY_DOT; return true;
		case '/': *key = KEY_SLASH; return true;
		case '!': *key = KEY_1; *shift = true; return true;
		case '@': *key = KEY_2; *shift = true; return true;
		case '#': *key = KEY_3; *shift = true; return true;
		case '$': *key = KEY_4; *shift = true; return true;
		case '%': *key = KEY_5; *shift = true; return true;
		case '^': *key = KEY_6; *shift = true; return true;
		case '&': *key = KEY_7; *shift = true; return true;
		case '*': *key = KEY_8; *shift = true; return true;
		case '(': *key = KEY_9; *shift = true; return true;
		case ')': *key = KEY_0; *shift = true; return true;
		case '_': *key = KEY_MINUS; *shift = true; return true;
		case '+': *key = KEY_EQUAL; *shift = true; return true;
		case '{': *key = KEY_LEFTBRACE; *shift = true; return true;
		case '}': *key = KEY_RIGHTBRACE; *shift = true; return true;
		case '|': *key = KEY_BACKSLASH; *shift = true; return true;
		case ':': *key = KEY_SEMICOLON; *shift = true; return true;
		case '"': *key = KEY_APOSTROPHE; *shift = true; return true;
		case '~': *key = KEY_GRAVE; *shift = true; return true;
		case '<': *key = KEY_COMMA; *shift = true; return true;
		case '>': *key = KEY_DOT; *shift = true; return true;
		case '?': *key = KEY_SLASH; *shift = true; return true;
		default: return false;
	}
}

void wayrdp_input_unicode(wayrdp_input* in, uint32_t codepoint)
{
	int  key;
	bool shift;
	if (!unicode_to_us(codepoint, &key, &shift))
	{
		static int warned = 0;
		if (warned++ < 5)
			wlog_warn("input: Unicode U+%04X has no US-layout key — not injected "
			          "(uinput is keycode-based)",
			          codepoint);
		return;
	}
	if (shift)
	{
		emit(in->fd, EV_KEY, KEY_LEFTSHIFT, 1);
		syn(in->fd);
	}
	emit(in->fd, EV_KEY, (uint16_t)key, 1);
	syn(in->fd);
	emit(in->fd, EV_KEY, (uint16_t)key, 0);
	syn(in->fd);
	if (shift)
	{
		emit(in->fd, EV_KEY, KEY_LEFTSHIFT, 0);
		syn(in->fd);
	}
}

/* Drain the compositor's LED feedback (sent to our virtual keyboard) to learn the
 * current lock state. Non-blocking; returns when the fd has no more events. */
static void drain_leds(struct wayrdp_input* in)
{
	struct input_event ev;
	while (read(in->fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
	{
		if (ev.type != EV_LED)
			continue;
		if (ev.code == LED_CAPSL)
			in->caps = ev.value ? 1 : 0;
		else if (ev.code == LED_NUML)
			in->num = ev.value ? 1 : 0;
		else if (ev.code == LED_SCROLLL)
			in->scroll = ev.value ? 1 : 0;
	}
}

static void tap(wayrdp_input* in, uint16_t key)
{
	emit(in->fd, EV_KEY, key, 1);
	syn(in->fd);
	emit(in->fd, EV_KEY, key, 0);
	syn(in->fd);
}

void wayrdp_input_sync_locks(wayrdp_input* in, bool caps, bool num, bool scroll)
{
	drain_leds(in); /* refresh in->caps/num/scroll from the compositor */
	if (in->caps != (caps ? 1 : 0))
	{
		tap(in, KEY_CAPSLOCK);
		in->caps = caps ? 1 : 0;
	}
	if (in->num != (num ? 1 : 0))
	{
		tap(in, KEY_NUMLOCK);
		in->num = num ? 1 : 0;
	}
	if (in->scroll != (scroll ? 1 : 0))
	{
		tap(in, KEY_SCROLLLOCK);
		in->scroll = scroll ? 1 : 0;
	}
}

void wayrdp_input_motion(wayrdp_input* in, int x, int y)
{
	int ax, ay;
	wayrdp_pointer_map(&in->g, x, y, &ax, &ay);
	emit(in->fd, EV_ABS, ABS_X, ax);
	emit(in->fd, EV_ABS, ABS_Y, ay);
	syn(in->fd);
}

void wayrdp_input_button(wayrdp_input* in, int button, bool down)
{
	switch (button)
	{
		case 4: /* wheel up */
		case 5: /* wheel down */
		case 6: /* hwheel left */
		case 7: /* hwheel right */
			if (!down)
				return; /* one notch on press, ignore release */
			switch (button)
			{
				case 4: emit(in->fd, EV_REL, REL_WHEEL, 1); break;
				case 5: emit(in->fd, EV_REL, REL_WHEEL, -1); break;
				case 6: emit(in->fd, EV_REL, REL_HWHEEL, -1); break;
				case 7: emit(in->fd, EV_REL, REL_HWHEEL, 1); break;
			}
			syn(in->fd);
			return;
	}

	uint16_t code;
	switch (button)
	{
		case 1: code = BTN_LEFT; break;
		case 2: code = BTN_MIDDLE; break;
		case 3: code = BTN_RIGHT; break;
		case 8: code = BTN_SIDE; break;
		case 9: code = BTN_EXTRA; break;
		default: return;
	}
	emit(in->fd, EV_KEY, code, down ? 1 : 0);
	syn(in->fd);
}

void wayrdp_input_close(wayrdp_input* in)
{
	if (!in)
		return;
	if (in->fd >= 0)
	{
		ioctl(in->fd, UI_DEV_DESTROY);
		close(in->fd);
	}
	free(in);
}
