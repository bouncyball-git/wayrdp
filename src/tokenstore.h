#ifndef WAYRDP_TOKENSTORE_H
#define WAYRDP_TOKENSTORE_H

/* Per-display portal restore-token store. The file holds one line per display:
 *
 *     <uuid> <token> [<model> @ <connector> (<serial>)]
 *
 * The uuid (KScreen output UUID) is the key; the token is the opaque portal
 * restore token; the bracketed label is human-readable and ignored on load. uuid
 * and token contain no spaces, so parsing reads the first two fields and treats the
 * rest of the line as the label. */

/* Return a malloc'd copy of the token saved for `uuid`, or NULL if absent. */
char* wayrdp_token_get(const char* path, const char* uuid);

/* Insert or replace the entry for `uuid` with `token` and `label`, preserving all
 * other entries, and rewrite the file (created with 0600). Returns 0, or -1. */
int wayrdp_token_put(const char* path, const char* uuid, const char* token, const char* label);

#endif /* WAYRDP_TOKENSTORE_H */
