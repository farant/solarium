/* sync.c — main-thread sync engine state machine. Strict C89.
   Talks to the server only through the injected SyncTransport (never touches
   platform_http directly). Uses syncstore for journal/cursor persistence and
   json.h for building push bodies and parsing responses. */

#include "sync.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SYNC_SEP " · "
#define SYNC_SEP_LEN 4 /* UTF-8 middle-dot: space (1) + dot (2 bytes) + space (1) */

/* ---------------------------------------------------------------------------
   Internal helpers
   --------------------------------------------------------------------------- */

/* strncpy that always NUL-terminates dst[cap-1]. */
static void scopy(char *dst, const char *src, int cap)
{
    int i;
    for (i = 0; i < cap - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* Copy an error string into last_error (capped). */
static void set_error(SyncEngine *e, const char *msg)
{
    scopy(e->last_error, msg, SYNC_ERR_CAP);
}

/* Free a null-terminated array of lines returned by syncstore_journal_load. */
static void free_lines(char **lines, int n)
{
    if (lines) syncstore_lines_free(lines, n);
}

/* ---------------------------------------------------------------------------
   Push
   --------------------------------------------------------------------------- */

static void start_push(SyncEngine *e, double now)
{
    char **lines = NULL;
    int n, i, batch;
    /* e->url(255) + "/sync/push" (10) + NUL = 266 bytes; 16 bytes headroom */
    char url[SYNCSTORE_URL_CAP + 16];
    JsonW jw;

    (void)now;

    n = syncstore_journal_load(e->store, e->world_id, &lines);
    if (n <= 0) {
        /* nothing to push — try pull instead */
        free_lines(lines, 0);
        return;
    }

    batch = (n > SYNC_PUSH_BATCH) ? SYNC_PUSH_BATCH : n;

    jw_init(&jw);
    jw_obj_open(&jw);
    jw_key(&jw, "world_id");
    jw_str(&jw, e->world_id);
    jw_key(&jw, "ops");
    jw_arr_open(&jw);
    for (i = 0; i < batch; i++) {
        jw_raw(&jw, lines[i]);
    }
    jw_arr_close(&jw);
    jw_obj_close(&jw);

    free_lines(lines, n);

    sprintf(url, "%s/sync/push", e->url);
    e->req_seq++;
    e->inflight_id = e->req_seq;
    e->inflight_lines = batch;
    e->t.request(e->inflight_id, url, e->token, jw_cstr(&jw));
    jw_free(&jw);

    e->state = SYNC_PUSHING;
}

/* ---------------------------------------------------------------------------
   Pull
   --------------------------------------------------------------------------- */

static void start_pull(SyncEngine *e)
{
    /* worst-case: e->url(255) + "/sync/pull?world=" (17) + world_id(26) +
       "&after=" (7) + cursor(20-digit long) + NUL = ~326 bytes */
    char url[SYNCSTORE_URL_CAP + 96];

    sprintf(url, "%s/sync/pull?world=%s&after=%ld",
            e->url, e->world_id, e->cursor);

    e->req_seq++;
    e->inflight_id = e->req_seq;
    e->inflight_lines = 0;
    e->t.request(e->inflight_id, url, e->token, NULL);

    e->state = SYNC_PULLING;
}

/* ---------------------------------------------------------------------------
   Result handlers
   --------------------------------------------------------------------------- */

static void handle_push_result(SyncEngine *e, double now, SyncHttpResult *r)
{
    if (r->status == 200) {
        /* truncate the acked lines from the journal */
        syncstore_journal_truncate(e->store, e->world_id, e->inflight_lines);
        e->wake = SOL_FALSE;
        e->backoff = 5.0;
        e->last_error[0] = '\0';
        /* immediately begin a pull */
        e->next_pull_at = 0.0;
        e->state = SYNC_IDLE;
    } else if (r->status == 401) {
        set_error(e, "401 signed out");
        e->state = SYNC_SIGNED_OUT;
    } else if (r->status >= 400 && r->status <= 499) {
        /* deterministic 4xx (not 401): server rejected the batch; retrying
           the same batch forever would spin forever, so treat as SIGNED_OUT
           (stop, surface error) — the user must re-auth or clear the journal. */
        char msg[SYNC_ERR_CAP];
        sprintf(msg, "push blocked (HTTP %d)", r->status);
        set_error(e, msg);
        e->state = SYNC_SIGNED_OUT;
    } else {
        /* 0 (transport error) or 5xx -> BACKOFF; journal kept */
        char msg[SYNC_ERR_CAP];
        sprintf(msg, "push status %d", r->status);
        set_error(e, msg);
        e->retry_at = now + e->backoff;
        e->backoff = e->backoff * 2.0;
        if (e->backoff > SYNC_BACKOFF_MAX) e->backoff = SYNC_BACKOFF_MAX;
        e->state = SYNC_BACKOFF;
    }
}

static void handle_pull_result(SyncEngine *e, double now,
                               SyncHttpResult *r,
                               SyncApplyFn apply, void *ctx)
{
    if (r->status == 200) {
        JsonValue *root = json_parse(r->body);
        if (root) {
            JsonValue *events_val = json_member(root, "events");
            sol_u32 count = json_count(events_val);
            JsonValue *cursor_val = json_member(root, "cursor");
            long new_cursor = (long)json_number(cursor_val, (double)e->cursor);
            sol_bool applied = SOL_FALSE;

            if (apply && events_val) {
                /* re-serialize the events array via json_write_value */
                JsonW jw;
                jw_init(&jw);
                json_write_value(&jw, events_val);
                applied = apply(ctx, jw_cstr(&jw));
                jw_free(&jw);
            } else if (apply) {
                /* no events member: pass empty array */
                JsonW jw;
                jw_init(&jw);
                jw_arr_open(&jw);
                jw_arr_close(&jw);
                applied = apply(ctx, jw_cstr(&jw));
                jw_free(&jw);
            }

            if (applied && new_cursor > e->cursor) {
                syncstore_cursor_save(e->store, e->world_id, new_cursor);
                e->cursor = new_cursor;
            }

            json_free(root);

            e->backoff = 5.0;
            e->last_error[0] = '\0';
            e->last_pull_t = now;

            if (count == 500) {
                /* full batch — pull again immediately */
                start_pull(e);
                return;
            }

            e->next_pull_at = now + SYNC_PULL_PERIOD;
            e->state = SYNC_IDLE;
        } else {
            /* parse error — treat as transient failure */
            char msg[SYNC_ERR_CAP];
            sprintf(msg, "pull parse error");
            set_error(e, msg);
            e->retry_at = now + e->backoff;
            e->backoff = e->backoff * 2.0;
            if (e->backoff > SYNC_BACKOFF_MAX) e->backoff = SYNC_BACKOFF_MAX;
            e->state = SYNC_BACKOFF;
        }
    } else if (r->status == 401) {
        set_error(e, "401 signed out");
        e->state = SYNC_SIGNED_OUT;
    } else {
        char msg[SYNC_ERR_CAP];
        sprintf(msg, "pull status %d", r->status);
        set_error(e, msg);
        e->retry_at = now + e->backoff;
        e->backoff = e->backoff * 2.0;
        if (e->backoff > SYNC_BACKOFF_MAX) e->backoff = SYNC_BACKOFF_MAX;
        e->state = SYNC_BACKOFF;
    }
}

/* ---------------------------------------------------------------------------
   Public API
   --------------------------------------------------------------------------- */

void sync_init(SyncEngine *e, SyncTransport t, SyncStore *store,
               const char *world_id, const char *url, const char *token)
{
    memset(e, 0, sizeof(*e));
    e->t     = t;
    e->store = store;
    scopy(e->world_id, world_id, NID_LEN + 1);
    scopy(e->url,      url,      SYNCSTORE_URL_CAP);
    scopy(e->token,    token,    64);
    e->cursor       = syncstore_cursor_load(store, world_id);
    e->state        = SYNC_IDLE;
    e->backoff      = 5.0;
    e->next_pull_at = 0.0; /* pull soon on first tick */
    e->wake         = SOL_FALSE;
    e->inflight_id  = 0;
}

void sync_tick(SyncEngine *e, double now, SyncApplyFn apply, void *ctx)
{
    SyncHttpResult results[4];
    int got, i;

    if (e->state == SYNC_OFF || e->state == SYNC_SIGNED_OUT)
        return;

    /* (1) drain transport; handle results matching our inflight_id */
    got = e->t.poll(results, 4);
    for (i = 0; i < got; i++) {
        if (results[i].id == e->inflight_id && e->inflight_id != 0) {
            /* dispatch by current state */
            if (e->state == SYNC_PUSHING) {
                handle_push_result(e, now, &results[i]);
            } else if (e->state == SYNC_PULLING) {
                handle_pull_result(e, now, &results[i], apply, ctx);
            }
            e->inflight_id = 0;
        }
        /* always free the body */
        free(results[i].body);
        results[i].body = NULL;
    }

    /* SIGNED_OUT may have been set by a handler above */
    if (e->state == SYNC_SIGNED_OUT)
        return;

    /* (2) if still in-flight, wait */
    if (e->inflight_id != 0)
        return;

    /* (3) decide what to do next */
    if (e->state == SYNC_BACKOFF) {
        if (now < e->retry_at)
            return;
        /* retry window elapsed — fall through to IDLE logic */
        e->state = SYNC_IDLE;
    }

    if (e->state == SYNC_IDLE) {
        char **lines = NULL;
        int n;

        /* check if journal has anything */
        n = syncstore_journal_load(e->store, e->world_id, &lines);
        free_lines(lines, n < 0 ? 0 : n);

        if (n > 0) {
            /* journal non-empty: always push */
            start_push(e, now);
        } else if (e->wake || now >= e->next_pull_at) {
            /* wake or periodic pull cadence */
            e->wake = SOL_FALSE;
            start_pull(e);
        }
        /* else: nothing to do, wait for next tick */
    }
}

void sync_wake(SyncEngine *e)
{
    e->wake = SOL_TRUE;
    if (e->state == SYNC_IDLE) {
        e->next_pull_at = 0.0; /* allow immediate pull if no push queued */
    }
}

void sync_status(const SyncEngine *e, double now, char *out, int cap)
{
    char tmp[256];
    const char *state_name;
    int queued = 0;
    char **lines = NULL;
    int n;

    switch (e->state) {
    case SYNC_OFF:        state_name = "off";        break;
    case SYNC_IDLE:       state_name = "idle";       break;
    case SYNC_PUSHING:    state_name = "pushing";    break;
    case SYNC_PULLING:    state_name = "pulling";    break;
    case SYNC_BACKOFF:    state_name = "backoff";    break;
    case SYNC_SIGNED_OUT: state_name = "signed-out"; break;
    default:              state_name = "unknown";    break;
    }

    n = syncstore_journal_load(e->store, e->world_id, &lines);
    if (n > 0) {
        queued = n;
        free_lines(lines, n);
    }

    if (e->last_pull_t > 0.0) {
        double ago = now - e->last_pull_t;
        sprintf(tmp, "%s" SYNC_SEP "%d queued" SYNC_SEP "pulled %.0fs ago", state_name, queued, ago);
    } else {
        sprintf(tmp, "%s" SYNC_SEP "%d queued" SYNC_SEP "never pulled", state_name, queued);
    }

    if (e->last_error[0]) {
        int tlen = (int)strlen(tmp);
        int elen = (int)strlen(e->last_error);
        if (tlen + SYNC_SEP_LEN + elen < (int)sizeof(tmp) - 1) {
            strcat(tmp, SYNC_SEP);
            strcat(tmp, e->last_error);
        }
    }

    if (cap > 0) {
        strncpy(out, tmp, (size_t)(cap - 1));
        out[cap - 1] = '\0';
    }
}
