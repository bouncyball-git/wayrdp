#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "tokenstore.h"

#define TS_MAX_ENTRIES 32
#define TS_LINE        2048

typedef struct
{
	char uuid[48];
	char token[1024];
	char label[256];
} ts_entry;

/* Parse one line into e. Returns 1 if it has at least a uuid + token, else 0. */
static int parse_line(const char* line, ts_entry* e)
{
	memset(e, 0, sizeof(*e));
	/* uuid = first field, token = second field, label = remainder (may be empty). */
	int   off = 0;
	char  fmt[32];
	snprintf(fmt, sizeof(fmt), "%%47s %%1023s %%n");
	if (sscanf(line, fmt, e->uuid, e->token, &off) < 2)
		return 0;
	const char* rest = line + off;
	while (*rest == ' ' || *rest == '\t')
		rest++;
	snprintf(e->label, sizeof(e->label), "%s", rest);
	/* drop a trailing newline from the label */
	size_t n = strlen(e->label);
	while (n > 0 && (e->label[n - 1] == '\n' || e->label[n - 1] == '\r' || e->label[n - 1] == ' '))
		e->label[--n] = '\0';
	/* strip the surrounding [brackets] so the in-memory label is the inner text (the
	 * writer re-adds them) — else the brackets would accumulate on each rewrite. */
	if (n >= 2 && e->label[0] == '[' && e->label[n - 1] == ']')
	{
		e->label[n - 1] = '\0';
		memmove(e->label, e->label + 1, n - 1);
	}
	return 1;
}

static int load_all(const char* path, ts_entry* out, int max)
{
	FILE* f = fopen(path, "r");
	if (!f)
		return 0;
	int  n = 0;
	char line[TS_LINE];
	while (n < max && fgets(line, sizeof(line), f))
	{
		if (line[0] == '#' || line[0] == '\n')
			continue;
		if (parse_line(line, &out[n]))
			n++;
	}
	fclose(f);
	return n;
}

char* wayrdp_token_get(const char* path, const char* uuid)
{
	if (!path || !uuid || !*uuid)
		return NULL;
	ts_entry ents[TS_MAX_ENTRIES];
	int      n = load_all(path, ents, TS_MAX_ENTRIES);
	for (int i = 0; i < n; i++)
		if (strcmp(ents[i].uuid, uuid) == 0)
			return strdup(ents[i].token);
	return NULL;
}

int wayrdp_token_put(const char* path, const char* uuid, const char* token, const char* label)
{
	if (!path || !uuid || !*uuid || !token || !*token)
		return -1;

	ts_entry ents[TS_MAX_ENTRIES];
	int      n = load_all(path, ents, TS_MAX_ENTRIES);

	/* Replace an existing entry for this uuid, else append. */
	int idx = -1;
	for (int i = 0; i < n; i++)
		if (strcmp(ents[i].uuid, uuid) == 0)
		{
			idx = i;
			break;
		}
	if (idx < 0)
	{
		if (n >= TS_MAX_ENTRIES)
		{
			wlog_warn("tokenstore: too many entries, dropping oldest");
			memmove(&ents[0], &ents[1], sizeof(ents[0]) * (TS_MAX_ENTRIES - 1));
			n = TS_MAX_ENTRIES - 1;
		}
		idx = n++;
		memset(&ents[idx], 0, sizeof(ents[idx]));
		snprintf(ents[idx].uuid, sizeof(ents[idx].uuid), "%s", uuid);
	}
	snprintf(ents[idx].token, sizeof(ents[idx].token), "%s", token);
	snprintf(ents[idx].label, sizeof(ents[idx].label), "%s", label ? label : "");

	/* Rewrite atomically via a temp file + rename so a crash can't truncate it. */
	char tmp[1100];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* f = fopen(tmp, "w");
	if (!f)
	{
		wlog_error("tokenstore: cannot write %s", tmp);
		return -1;
	}
	for (int i = 0; i < n; i++)
	{
		if (ents[i].label[0])
			fprintf(f, "%s %s [%s]\n", ents[i].uuid, ents[i].token, ents[i].label);
		else
			fprintf(f, "%s %s\n", ents[i].uuid, ents[i].token);
	}
	fclose(f);
	if (rename(tmp, path) != 0)
	{
		wlog_error("tokenstore: cannot rename %s -> %s", tmp, path);
		remove(tmp);
		return -1;
	}
	return 0;
}
