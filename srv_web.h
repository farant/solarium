/* srv_web.h — the server's pure HTML layer: a growable string builder, the
   HTML escape, and whole-page renderers (spec §7 web surface). No sqlite, no
   civetweb, no GL — Task 8 feeds it rows and ships the bytes. Every dynamic
   value MUST go through sb_put_html. */
#ifndef SRV_WEB_H
#define SRV_WEB_H

#include "nid.h"
#include <stddef.h>

typedef struct Sb {
    char  *buf;   /* always NUL-terminated */
    size_t len, cap;
} Sb;

void sb_init    (Sb *s);   /* aborts on OOM (server posture) */
void sb_free    (Sb *s);
void sb_puts    (Sb *s, const char *str);
void sb_put_html(Sb *s, const char *str);   /* & < > " ' escaped */
void sb_put_long(Sb *s, long v);

/* Human relative time: writes into out[>=32]. now/then are Unix seconds; now
   is a parameter (not the clock) so callers and tests are deterministic.
   "just now" / "N min ago" / "N h ago" / "N days ago" / "on YYYY-MM-DD". */
void web_reltime(long now, long then, char *out);

typedef struct WebBoardRow {
    char nid[NID_LEN + 1];
    char title[256];
    char world[64];   /* "" when the board has no world */
    char by[64];      /* "" -> rendered as "system"     */
    long updated_at;
} WebBoardRow;

typedef struct WebCardRow {
    char  nid[NID_LEN + 1];
    char  page[64];
    char  kind[32];
    char *text;        /* OWNED by the caller; renderer reads only, NULL ok */
    char  by[64];      /* "" -> "system" */
    long  updated_at;
} WebCardRow;

/* Board detail: header (reuses a WebBoardRow) then cards grouped by page.
   cards MUST be pre-sorted by page. truncated != 0 appends a cap notice.
   now is Unix seconds for relative time. */
void web_page_board(Sb *out, const WebBoardRow *board,
                    const WebCardRow *cards, int n, int truncated, long now);

void web_page_login (Sb *out, const char *err_msg, const char *next);   /* err_msg NULL = none; next NULL = no redirect */
void web_page_boards(Sb *out, const WebBoardRow *rows, int n, long now);
void web_page_error (Sb *out, int status, const char *msg);

#endif /* SRV_WEB_H */
