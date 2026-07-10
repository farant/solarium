/* sync.h — the sync engine: a main-thread state machine over an injected
   transport (production: platform_http; tests: a fake). Owns push batching,
   pull cadence, backoff, cursor/journal state via syncstore. Never touches
   the Scene — pulled event batches go to the app through the apply callback
   (spec §7/§8). */
#ifndef SYNC_H
#define SYNC_H
#include "sol_base.h"
#include "syncstore.h"

typedef struct {
    int   id;
    int   status;
    char *body;
    long  body_len;
} SyncHttpResult;   /* layout-identical to platform_http.h's HttpResult */

typedef struct {
    void (*request)(int id, const char *url, const char *bearer, const char *json_body);
    int  (*poll)(SyncHttpResult *out, int max);
} SyncTransport;

typedef enum {
    SYNC_OFF = 0, SYNC_IDLE, SYNC_PUSHING, SYNC_PULLING, SYNC_BACKOFF, SYNC_SIGNED_OUT
} SyncState;

#define SYNC_PUSH_BATCH   100
#define SYNC_PULL_PERIOD  30.0
#define SYNC_BACKOFF_MAX  300.0
#define SYNC_ERR_CAP      160

/* the app applies a pull batch (the events-array JSON verbatim); returns
   SOL_TRUE if applied (cursor may then advance) */
typedef sol_bool (*SyncApplyFn)(void *ctx, const char *events_json);

typedef struct {
    SyncTransport t;
    SyncStore    *store;
    char          world_id[NID_LEN + 1];
    char          url[SYNCSTORE_URL_CAP];     /* base, no trailing slash */
    char          token[64];
    SyncState     state;
    long          cursor;
    double        next_pull_at, retry_at, backoff;
    int           req_seq, inflight_id, inflight_lines;
    char          last_error[SYNC_ERR_CAP];
    double        last_push_t, last_pull_t;
    sol_bool      wake;                        /* journal grew / manual */
} SyncEngine;

void sync_init(SyncEngine *e, SyncTransport t, SyncStore *store,
               const char *world_id, const char *url, const char *token);
/* one frame: poll transport, advance the machine. now = seconds (monotonic). */
void sync_tick(SyncEngine *e, double now, SyncApplyFn apply, void *ctx);
void sync_wake(SyncEngine *e);        /* journal grew or user hit Sync now */
/* one status line for the HUD/palette, e.g. "idle · 3 queued · pulled 12s ago" */
void sync_status(const SyncEngine *e, double now, char *out, int cap);
#endif /* SYNC_H */
