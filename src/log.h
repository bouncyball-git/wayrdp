#ifndef WAYRDP_LOG_H
#define WAYRDP_LOG_H

#include <stdio.h>

/* Minimal logging for the pre-peer-loop phases. Migrate to WinPR WLog once the
 * peer loop exists (see docs/PLAN.md §5). */

#define wlog_info(fmt, ...)  fprintf(stderr, "[info]  " fmt "\n", ##__VA_ARGS__)
#define wlog_warn(fmt, ...)  fprintf(stderr, "[warn]  " fmt "\n", ##__VA_ARGS__)
#define wlog_error(fmt, ...) fprintf(stderr, "[error] " fmt "\n", ##__VA_ARGS__)
#define wlog_todo(fmt, ...)  fprintf(stderr, "[TODO]  " fmt "\n", ##__VA_ARGS__)

#endif /* WAYRDP_LOG_H */
