#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display.h"

/* Strip ANSI CSI escape sequences (kscreen-doctor -o colourises its output) in
 * place. Turns "\x1b[01;32menabled\x1b[0;0m" into "enabled". */
static void strip_ansi(char* s)
{
	char* w = s;
	for (char* r = s; *r;)
	{
		if (r[0] == '\x1b' && r[1] == '[')
		{
			r += 2;
			while (*r && *r != 'm')
				r++;
			if (*r == 'm')
				r++;
		}
		else
			*w++ = *r++;
	}
	*w = '\0';
}

static char* trim(char* s)
{
	while (*s && isspace((unsigned char)*s))
		s++;
	char* e = s + strlen(s);
	while (e > s && isspace((unsigned char)(e[-1])))
		*--e = '\0';
	return s;
}

/* Manufacturer PNP id (3 letters) from EDID bytes 8-9. */
static void edid_pnp(const unsigned char* e, char out[4])
{
	unsigned v = ((unsigned)e[8] << 8) | e[9];
	out[0] = (char)(((v >> 10) & 0x1f) + 'A' - 1);
	out[1] = (char)(((v >> 5) & 0x1f) + 'A' - 1);
	out[2] = (char)((v & 0x1f) + 'A' - 1);
	out[3] = '\0';
}

/* Copy an EDID descriptor's ASCII text (13 bytes, 0x0A-terminated) into dst. */
static void edid_desc_text(const unsigned char* d, char* dst, size_t n)
{
	size_t k = 0;
	for (int i = 5; i < 18 && k + 1 < n; i++)
	{
		if (d[i] == 0x0a)
			break;
		dst[k++] = (char)d[i];
	}
	dst[k] = '\0';
	/* trim trailing spaces */
	while (k > 0 && dst[k - 1] == ' ')
		dst[--k] = '\0';
}

/* Read /sys/class/drm/<card>-<connector>/edid and fill model + serial. */
static void read_edid(const char* connector, char* model, size_t model_n, char* serial,
                      size_t serial_n)
{
	model[0] = '\0';
	serial[0] = '\0';

	DIR* dir = opendir("/sys/class/drm");
	if (!dir)
		return;
	char           path[320] = { 0 };
	struct dirent* de;
	size_t         clen = strlen(connector);
	while ((de = readdir(dir)) != NULL)
	{
		size_t nlen = strlen(de->d_name);
		/* match "cardN-<connector>" exactly (ends with "-<connector>") */
		if (nlen > clen + 1 && de->d_name[nlen - clen - 1] == '-' &&
		    strcmp(de->d_name + nlen - clen, connector) == 0 &&
		    strncmp(de->d_name, "card", 4) == 0)
		{
			snprintf(path, sizeof(path), "/sys/class/drm/%s/edid", de->d_name);
			break;
		}
	}
	closedir(dir);
	if (!path[0])
		return;

	FILE* f = fopen(path, "rb");
	if (!f)
		return;
	unsigned char e[256];
	size_t        got = fread(e, 1, sizeof(e), f);
	fclose(f);
	if (got < 128)
		return;

	char pnp[4];
	edid_pnp(e, pnp);
	char name[20] = { 0 };
	for (int off = 54; off <= 108; off += 18)
	{
		if (e[off] == 0 && e[off + 1] == 0 && e[off + 2] == 0)
		{
			if (e[off + 3] == 0xfc)
				edid_desc_text(e + off, name, sizeof(name));
			else if (e[off + 3] == 0xff)
				edid_desc_text(e + off, serial, serial_n);
		}
	}
	/* Prefer the descriptor name; prefix the manufacturer only if the name doesn't
	 * already start with it (DELL panels embed "DELL ..." in the name). */
	if (name[0])
		snprintf(model, model_n, "%s", name);
	else
		snprintf(model, model_n, "%s", pnp);
}

int wayrdp_display_list(wayrdp_display* out, int max)
{
	FILE* p = popen("kscreen-doctor -o 2>/dev/null", "r");
	if (!p)
		return -1;

	int  n = -1; /* index of the output currently being parsed */
	char line[1024];
	while (fgets(line, sizeof(line), p))
	{
		strip_ansi(line);
		char* t = trim(line);
		if (strncmp(t, "Output:", 7) == 0)
		{
			if (n + 1 >= max)
				continue;
			n++;
			memset(&out[n], 0, sizeof(out[n]));
			/* "Output: <id> <connector> <uuid>" */
			int  id = 0;
			char conn[32] = { 0 }, uuid[48] = { 0 };
			if (sscanf(t, "Output: %d %31s %47s", &id, conn, uuid) >= 2)
			{
				snprintf(out[n].connector, sizeof(out[n].connector), "%s", conn);
				snprintf(out[n].uuid, sizeof(out[n].uuid), "%s", uuid);
			}
			continue;
		}
		if (n < 0)
			continue;
		if (strcmp(t, "enabled") == 0)
			out[n].enabled = 1;
		else if (strcmp(t, "connected") == 0)
			out[n].connected = 1;
		else if (strncmp(t, "priority ", 9) == 0)
			out[n].primary = (atoi(t + 9) == 1);
		else if (strncmp(t, "Geometry:", 9) == 0)
			sscanf(t + 9, " %d,%d %dx%d", &out[n].x, &out[n].y, &out[n].w, &out[n].h);
	}
	pclose(p);

	int count = n + 1;
	for (int i = 0; i < count; i++)
		if (out[i].connected)
			read_edid(out[i].connector, out[i].model, sizeof(out[i].model), out[i].serial,
			          sizeof(out[i].serial));
	return count;
}

void wayrdp_display_label(const wayrdp_display* d, char* buf, size_t n)
{
	const char* model = d->model[0] ? d->model : "unknown";
	if (d->serial[0])
		snprintf(buf, n, "%s @ %s (%s)", model, d->connector, d->serial);
	else
		snprintf(buf, n, "%s @ %s", model, d->connector);
}
