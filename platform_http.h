/* platform_http.h — async HTTP behind the platform seam (the
   platform_clipboard.m pattern): fire-and-poll, no callbacks into app code,
   no threads visible above this header. c89check-exempt implementation;
   this header is strict C89. */
#ifndef PLATFORM_HTTP_H
#define PLATFORM_HTTP_H

typedef struct {
    int   id;        /* caller's request id */
    int   status;    /* HTTP status; 0 = transport error (offline, DNS, TLS) */
    char *body;      /* malloc'd, NUL-terminated; caller frees; never NULL on delivery */
    long  body_len;
} HttpResult;

void http_init(void);   /* idempotent; call once at boot */
/* POST json_body (Content-Type: application/json), or GET when json_body is
   NULL. bearer: token for "Authorization: Bearer ..." or NULL. 15s timeout.
   Results are queued internally until polled. */
void http_request(int id, const char *url, const char *bearer,
                  const char *json_body);
/* Drain up to max completed results; returns the count. Thread-safe against
   the session's completion callbacks; call from the main loop. */
int  http_poll(HttpResult *out, int max);
/* Like http_poll but only drains results whose id is in [id_lo, id_hi]
   (inclusive); results outside the range are left in the queue (compacted
   in-place). Use to give disjoint id ranges to independent pollers. */
int  http_poll_range(HttpResult *out, int max, int id_lo, int id_hi);

#endif /* PLATFORM_HTTP_H */
