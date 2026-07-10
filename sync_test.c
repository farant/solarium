/* sync_test.c — the sync engine against a scripted fake transport + a
   scratch store: push batching + truncation, push->pull chaining, cursor
   advance gated on apply, 401 -> signed out, backoff on failure, full-batch
   re-pull. Built by `build.sh synctest` with ASan/UBSan. */

#include "sync.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE "sync_test_dir"
#define W    "01WSYNCAAAAAAAAAAAAAAAAAAA"

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

/* ---- scripted transport ---- */
static char g_req_url[512], g_req_body[8192];
static int  g_req_id = 0, g_req_pending = 0, g_req_count = 0;
static SyncHttpResult g_resp;
static int g_resp_ready = 0;

static void ft_request(int id, const char *url, const char *bearer, const char *body) {
    (void)bearer;
    g_req_id = id;
    strcpy(g_req_url, url);
    strcpy(g_req_body, body ? body : "");
    g_req_pending = 1;
    g_req_count++;
}
static int ft_poll(SyncHttpResult *out, int max) {
    (void)max;
    if (!g_resp_ready) return 0;
    g_resp_ready = 0;
    out[0] = g_resp;
    return 1;
}
static void respond(int status, const char *body) {
    g_resp.id = g_req_id;
    g_resp.status = status;
    g_resp.body = (char *)malloc(strlen(body) + 1);
    strcpy(g_resp.body, body);
    g_resp.body_len = (long)strlen(body);
    g_resp_ready = 1;
    g_req_pending = 0;
}
static sol_bool apply_ok;
static char apply_seen[8192];
static sol_bool fake_apply(void *ctx, const char *events_json) {
    (void)ctx;
    strcpy(apply_seen, events_json);
    return apply_ok;
}

int main(void) {
    SyncStore store;
    SyncEngine e;
    SyncTransport t;
    double now = 1000.0;

    system("rm -rf " BASE);
    syncstore_init(&store, BASE);
    t.request = ft_request;
    t.poll = ft_poll;

    /* two queued ops */
    syncstore_journal_append(&store, W, "{\"client_op\":\"A\"}");
    syncstore_journal_append(&store, W, "{\"client_op\":\"B\"}");

    sync_init(&e, t, &store, W, "http://x", "TOK");
    expect(e.state == SYNC_IDLE && e.cursor == 0, "init idle, cursor 0");

    sync_tick(&e, now, fake_apply, NULL);
    expect(g_req_pending && strstr(g_req_url, "/sync/push") != NULL, "push fired");
    expect(strstr(g_req_body, "\"client_op\":\"A\"") != NULL
        && strstr(g_req_body, "\"client_op\":\"B\"") != NULL, "push carries both ops");
    expect(strstr(g_req_body, "\"world_id\":\"" W "\"") != NULL, "push carries world");

    respond(200, "{\"cursor\":7}");
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    {
        char **lines = NULL;
        int n = syncstore_journal_load(&store, W, &lines);
        expect(n == 0, "acked journal truncated");
        (void)lines;
    }
    expect(g_req_pending && strstr(g_req_url, "/sync/pull?world=" W "&after=0") != NULL,
           "pull chains after push, from cursor 0");

    apply_ok = SOL_TRUE;
    respond(200, "{\"cursor\":7,\"events\":[{\"id\":7,\"origin\":\"m\",\"op\":\"create\"}]}");
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    expect(strstr(apply_seen, "\"id\":7") != NULL, "apply saw the events array");
    expect(e.cursor == 7, "cursor advanced");
    expect(syncstore_cursor_load(&store, W) == 7, "cursor persisted");
    expect(e.state == SYNC_IDLE, "back to idle");

    /* apply refusing -> cursor must NOT advance */
    sync_wake(&e);
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);      /* no journal -> straight to pull */
    expect(g_req_pending && strstr(g_req_url, "after=7") != NULL, "pull from 7");
    apply_ok = SOL_FALSE;
    respond(200, "{\"cursor\":9,\"events\":[{\"id\":9}]}");
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    expect(e.cursor == 7, "cursor held when apply fails");

    /* 401 -> signed out */
    sync_wake(&e);
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    respond(401, "{\"error\":\"nope\"}");
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    expect(e.state == SYNC_SIGNED_OUT, "401 signs out");

    /* transport failure -> backoff, then retry after the delay */
    sync_init(&e, t, &store, W, "http://x", "TOK");
    syncstore_journal_append(&store, W, "{\"client_op\":\"C\"}");
    sync_wake(&e);
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    respond(0, "");
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    expect(e.state == SYNC_BACKOFF, "transport error backs off");
    {
        int before = g_req_count;
        sync_tick(&e, now + 1.0, fake_apply, NULL);
        expect(g_req_count == before, "no retry inside the backoff window");
        sync_tick(&e, now + 6.0, fake_apply, NULL);
        expect(g_req_count == before + 1, "retry after backoff");
    }

    /* deterministic 4xx (not 401) -> stop (SIGNED_OUT), no retry */
    sync_init(&e, t, &store, W, "http://x", "TOK");
    syncstore_journal_append(&store, W, "{\"client_op\":\"D\"}");
    now += 0.1; sync_tick(&e, now, fake_apply, NULL);
    respond(400, "{\"error\":\"bad request\"}");
    {
        int before = g_req_count;
        now += 0.1; sync_tick(&e, now, fake_apply, NULL);
        expect(e.state == SYNC_SIGNED_OUT, "400 stops engine (no retry)");
        /* confirm no retry: tick ahead past any backoff window */
        now += 400.0; sync_tick(&e, now, fake_apply, NULL);
        expect(g_req_count == before, "no retry after 400");
    }

    system("rm -rf " BASE);
    printf(g_fail ? "sync_test: FAIL\n" : "sync_test: all ok\n");
    return g_fail;
}
